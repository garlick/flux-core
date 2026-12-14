/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* gdbmi.c - attach gdb to local tasks on request
 *
 * See RFC 55 for the protocol.
 *
 * A gdbmi.attach request message is the owner of the targets it attaches.
 * A session is on ctx->pending until its first response, then on
 * ctx->sessions, and on ctx->closing after its sender disconnects, until
 * its targets are detached.
 *
 * A session with combine queues its stream results and sends them
 * COMBINE_DELAY seconds after the first is queued, or before a response to
 * another request of the same sender.  The shell does not exit while
 * results are queued.
 */
#define FLUX_SHELL_PLUGIN_NAME "gdbmi"

#define COMBINE_DELAY 0.02

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <signal.h>
#include <unistd.h>
#include <sys/types.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <flux/idset.h>

#include "ccan/str/str.h"
#include "src/common/libutil/sigutil.h"
#include "builtins.h"
#include "src/common/libgdbmi/session.h"
#include "src/common/libgdbmi/backtrace.h"

struct gdbmi_ctx {
    flux_shell_t *shell;
    struct gdbmi_session *session;
    struct flux_msglist *pending;   // sessions awaiting their first response
    struct flux_msglist *sessions;  // open sessions
    struct flux_msglist *closing;   // sessions of disconnected senders
    bool allowed;   // job owner is the instance owner
    bool releasing; // holds a completion ref until all targets are gone
    flux_watcher_t *flush_w;        // sends queued stream results
    struct idset *exiting;  // exited tasks whose debugger has not said so
};

static void sessions_flush (struct gdbmi_ctx *ctx, const flux_msg_t *msg);

// a request in progress, which holds a shell completion reference
struct gdbmi_request {
    struct gdbmi_ctx *ctx;
    const flux_msg_t *msg;
    bool combine;       // combine equal results in the response
};

struct targets {
    int *ranks;
    pid_t *pids;
    size_t count;
};

static void targets_free (struct targets *t)
{
    free (t->ranks);
    free (t->pids);
}

/* Select local tasks that are members of the idset 'ranks', or all local
 * tasks if ranks is "all".  Tasks that have not started are skipped.
 */
static int targets_select (flux_shell_t *shell,
                           const char *ranks,
                           struct targets *t)
{
    struct idset *ids = NULL;
    flux_shell_task_t *task;
    size_t size = 0;

    memset (t, 0, sizeof (*t));
    if (!streq (ranks, "all") && !(ids = idset_decode (ranks))) {
        errno = EPROTO;
        return -1;
    }
    for (task = flux_shell_task_first (shell); task != NULL;
         task = flux_shell_task_next (shell))
        size++;
    // non-NULL even if empty, since gdbmi_session treats NULL as "all"
    if (!(t->ranks = calloc (size + 1, sizeof (t->ranks[0])))
        || !(t->pids = calloc (size + 1, sizeof (t->pids[0]))))
        goto error;
    task = flux_shell_task_first (shell);
    while (task && t->count < size) {
        int rank;
        json_int_t pid = 0;

        if (flux_shell_task_info_unpack (task,
                                         "{s:i s?I}",
                                         "rank", &rank,
                                         "pid", &pid) == 0
            && pid > 0
            && (!ids || idset_test (ids, rank))) {
            t->ranks[t->count] = rank;
            t->pids[t->count] = pid;
            t->count++;
        }
        task = flux_shell_task_next (shell);
    }
    idset_destroy (ids);
    return 0;
error:
    idset_destroy (ids);
    targets_free (t);
    return -1;
}

static void respond_cb (struct gdbmi_session *s, json_t *result, void *arg)
{
    struct gdbmi_request *req = arg;
    flux_t *h = flux_shell_get_flux (req->ctx->shell);
    json_t *combined = NULL;

    sessions_flush (req->ctx, req->msg);
    if (req->combine && !(combined = gdbmi_session_combine (result))) {
        if (flux_respond_error (h, req->msg, errno, NULL) < 0)
            shell_log_errno ("error responding to gdbmi request");
    }
    else if (flux_respond_pack (h,
                                req->msg,
                                "{s:O}",
                                "results", combined ? combined : result) < 0)
        shell_log_errno ("error responding to gdbmi request");
    json_decref (combined);
    flux_msg_decref (req->msg);
    flux_shell_remove_completion_ref (req->ctx->shell, "gdbmi");
    free (req);
}

static struct gdbmi_request *request_create (struct gdbmi_ctx *ctx,
                                             const flux_msg_t *msg)
{
    struct gdbmi_request *req;

    if (!(req = calloc (1, sizeof (*req))))
        return NULL;
    req->ctx = ctx;
    req->msg = flux_msg_incref (msg);
    flux_shell_add_completion_ref (ctx->shell, "gdbmi");
    return req;
}

static void request_destroy (struct gdbmi_request *req)
{
    if (req) {
        int saved_errno = errno;
        flux_msg_decref (req->msg);
        flux_shell_remove_completion_ref (req->ctx->shell, "gdbmi");
        free (req);
        errno = saved_errno;
    }
}

/* Return true if msg is in l, leaving the cursor on it, so that
 * flux_msglist_delete() removes it.
 */
static bool msglist_find (struct flux_msglist *l, const void *msg)
{
    const flux_msg_t *item;

    item = flux_msglist_first (l);
    while (item) {
        if (item == msg)
            return true;
        item = flux_msglist_next (l);
    }
    return false;
}

/* Send the results queued on session 'owner', combined.
 */
static void session_flush (struct gdbmi_ctx *ctx, const flux_msg_t *owner)
{
    flux_t *h = flux_shell_get_flux (ctx->shell);
    struct gdbmi_combiner *q = flux_msg_aux_get (owner, "gdbmi::queue");
    json_t *combined;

    if (gdbmi_combiner_count (q) == 0)
        return;
    if (!(combined = gdbmi_combiner_take (q))
        || flux_respond_pack (h, owner, "{s:O}", "results", combined) < 0)
        shell_log_errno ("error responding to gdbmi.attach request");
    json_decref (combined);
}

/* Send the queued results of the open sessions of the sender of 'msg',
 * or of all open sessions if msg is NULL.
 */
static void sessions_flush (struct gdbmi_ctx *ctx, const flux_msg_t *msg)
{
    const flux_msg_t *item;

    item = flux_msglist_first (ctx->sessions);
    while (item) {
        if (!msg || flux_disconnect_match (msg, item))
            session_flush (ctx, item);
        item = flux_msglist_next (ctx->sessions);
    }
}

static void flush_cb (flux_reactor_t *r,
                      flux_watcher_t *w,
                      int revents,
                      void *arg)
{
    struct gdbmi_ctx *ctx = arg;

    sessions_flush (ctx, NULL);
    flux_shell_remove_completion_ref (ctx->shell, "gdbmi.flush");
}

/* Queue 'result', a one-element array, on session 'owner'.  If it cannot
 * be combined in order with the queued results, send them first.
 */
static int session_queue (struct gdbmi_ctx *ctx,
                          const flux_msg_t *owner,
                          struct gdbmi_combiner *q,
                          json_t *result)
{
    json_t *o = json_array_get (result, 0);

    if (gdbmi_combiner_add (q, o) < 0) {
        if (errno != EAGAIN)
            return -1;
        session_flush (ctx, owner);
        if (gdbmi_combiner_add (q, o) < 0)
            return -1;
    }
    if (!flux_watcher_is_active (ctx->flush_w)) {
        flux_timer_watcher_reset (ctx->flush_w, COMBINE_DELAY, 0.);
        flux_watcher_start (ctx->flush_w);
        flux_shell_add_completion_ref (ctx->shell, "gdbmi.flush");
    }
    return 0;
}

/* End the session 'owner' if it owns no targets.  An open session's stream
 * ends with ENODATA.  A closing session is dropped without a response.
 * Once no targets remain after a release, let the shell exit.
 */
static void session_check (struct gdbmi_ctx *ctx, const void *owner)
{
    flux_t *h = flux_shell_get_flux (ctx->shell);

    if (ctx->releasing && gdbmi_session_count (ctx->session, NULL) == 0) {
        ctx->releasing = false;
        flux_shell_remove_completion_ref (ctx->shell, "gdbmi.release");
    }
    if (gdbmi_session_count (ctx->session, owner) > 0)
        return;
    if (msglist_find (ctx->sessions, owner)) {
        session_flush (ctx, owner);
        if (flux_respond_error (h, owner, ENODATA, NULL) < 0)
            shell_log_errno ("error responding to gdbmi.attach request");
        flux_msglist_delete (ctx->sessions);
    }
    else if (msglist_find (ctx->closing, owner))
        flux_msglist_delete (ctx->closing);
}

/* A target owned by a session changed state.  Report it on the session's
 * stream if the session is open.  A pending session reports the target's
 * state in its first response.
 */
static void notify_cb (struct gdbmi_session *s,
                       const void *owner,
                       json_t *result,
                       void *arg)
{
    struct gdbmi_ctx *ctx = arg;
    flux_t *h = flux_shell_get_flux (ctx->shell);
    struct gdbmi_combiner *q;
    int rank;
    const char *state;

    if (json_unpack (json_array_get (result, 0),
                     "{s:i s:s}",
                     "rank", &rank,
                     "state", &state) == 0
        && !streq (state, "stopped")
        && !streq (state, "running")
        && idset_test (ctx->exiting, rank)) {
        (void)idset_clear (ctx->exiting, rank);
        flux_shell_remove_completion_ref (ctx->shell, "gdbmi.exit");
    }

    if (msglist_find (ctx->sessions, owner)) {
        if ((q = flux_msg_aux_get (owner, "gdbmi::queue"))) {
            if (session_queue (ctx, owner, q, result) < 0)
                shell_log_errno ("error queuing gdbmi.attach response");
        }
        else if (flux_respond_pack (h,
                                    owner,
                                    "{s:O}",
                                    "results", result) < 0)
            shell_log_errno ("error responding to gdbmi.attach request");
    }
    session_check (ctx, owner);
}

static bool match_owner (const void *owner, void *arg)
{
    return owner == arg;
}

/* The first response of a session.  If the sender disconnected while the
 * attach was in progress, detach the targets it attached.
 */
static void attach_cb (struct gdbmi_session *s, json_t *result, void *arg)
{
    struct gdbmi_request *req = arg;
    struct gdbmi_ctx *ctx = req->ctx;
    flux_t *h = flux_shell_get_flux (ctx->shell);
    const flux_msg_t *msg = req->msg;

    if (msglist_find (ctx->pending, msg)) {
        json_t *combined = NULL;

        sessions_flush (ctx, msg);
        if (flux_msg_aux_get (msg, "gdbmi::queue")
            && !(combined = gdbmi_session_combine (result))) {
            if (flux_respond_error (h, msg, errno, NULL) < 0)
                shell_log_errno ("error responding to gdbmi.attach request");
        }
        else if (flux_respond_pack (h,
                                    msg,
                                    "{s:O}",
                                    "results", combined ? combined : result)
                 < 0)
            shell_log_errno ("error responding to gdbmi.attach request");
        json_decref (combined);
        if (flux_msglist_append (ctx->sessions, msg) < 0)
            shell_log_errno ("error opening gdbmi session");
        flux_msglist_delete (ctx->pending);
    }
    else if (msglist_find (ctx->closing, msg)) {
        (void)gdbmi_session_detach (s,
                                    match_owner,
                                    (void *)msg,
                                    NULL,
                                    0,
                                    NULL,
                                    NULL);
    }
    session_check (ctx, msg);
    request_destroy (req);
}

/* Return true if 'owner' is a session of the sender of 'arg'.
 */
static bool match_sender (const void *owner, void *arg)
{
    return owner && flux_disconnect_match (arg, owner);
}

static int op_attach (struct gdbmi_ctx *ctx,
                      struct targets *t,
                      json_t *args,
                      struct gdbmi_request *req)
{
    int combine = 0;
    struct gdbmi_combiner *q;

    if (!flux_msg_is_streaming (req->msg)
        || json_unpack (args, "{s?b}", "combine", &combine) < 0) {
        errno = EPROTO;
        return -1;
    }
    if (t->count == 0) {
        errno = ENOENT;
        return -1;
    }
    if (combine) {
        if (!(q = gdbmi_combiner_create ()))
            return -1;
        if (flux_msg_aux_set (req->msg,
                              "gdbmi::queue",
                              q,
                              (flux_free_f)gdbmi_combiner_destroy) < 0) {
            gdbmi_combiner_destroy (q);
            return -1;
        }
    }
    if (flux_msglist_append (ctx->pending, req->msg) < 0)
        return -1;
    if (gdbmi_session_attach (ctx->session,
                              req->msg,
                              t->ranks,
                              t->pids,
                              t->count,
                              attach_cb,
                              req) < 0) {
        int saved_errno = errno;
        if (msglist_find (ctx->pending, req->msg))
            flux_msglist_delete (ctx->pending);
        errno = saved_errno;
        return -1;
    }
    return 0;
}

static int op_command (struct gdbmi_ctx *ctx,
                       struct targets *t,
                       json_t *args,
                       struct gdbmi_request *req)
{
    const char *mi;
    int combine = 0;

    if (json_unpack (args, "{s:s s?b}", "mi", &mi, "combine", &combine) < 0
        || strchr (mi, '\n')
        || isdigit ((unsigned char)mi[0])) {
        errno = EPROTO;
        return -1;
    }
    req->combine = combine;
    return gdbmi_session_command (ctx->session,
                                  match_sender,
                                  (void *)req->msg,
                                  t->ranks,
                                  t->count,
                                  mi,
                                  respond_cb,
                                  req);
}

static void backtrace_cb (json_t *result, void *arg)
{
    struct gdbmi_request *req = arg;
    flux_t *h = flux_shell_get_flux (req->ctx->shell);
    int rc;

    sessions_flush (req->ctx, req->msg);
    if (result)
        rc = flux_respond_pack (h, req->msg, "O", result);
    else
        rc = flux_respond_error (h, req->msg, errno, NULL);
    if (rc < 0)
        shell_log_errno ("error responding to gdbmi.backtrace request");
    request_destroy (req);
}

static int op_backtrace (struct gdbmi_ctx *ctx,
                         struct targets *t,
                         json_t *args,
                         struct gdbmi_request *req)
{
    const char *threads = NULL;

    if (json_unpack (args, "{s?s}", "threads", &threads) < 0) {
        errno = EPROTO;
        return -1;
    }
    return gdbmi_backtrace (ctx->session,
                            match_sender,
                            (void *)req->msg,
                            t->ranks,
                            t->count,
                            threads,
                            backtrace_cb,
                            req);
}

/* gdbmi.detach has no response.  The stream of each session reports its
 * targets as they detach.
 */
static void detach_cb (struct gdbmi_session *s, json_t *result, void *arg)
{
    request_destroy (arg);
}

static int op_detach (struct gdbmi_ctx *ctx,
                      struct targets *t,
                      json_t *args,
                      struct gdbmi_request *req)
{
    if (!flux_msg_is_noresponse (req->msg)) {
        errno = EPROTO;
        return -1;
    }
    return gdbmi_session_detach (ctx->session,
                                 match_sender,
                                 (void *)req->msg,
                                 t->ranks,
                                 t->count,
                                 detach_cb,
                                 req);
}

/* Move the sessions of the sender of 'msg' from l to the closing list,
 * and to 'moved'.
 */
static void session_close (struct gdbmi_ctx *ctx,
                           struct flux_msglist *l,
                           const flux_msg_t *msg,
                           struct flux_msglist *moved)
{
    const flux_msg_t *item;

    item = flux_msglist_first (l);
    while (item) {
        if (flux_disconnect_match (msg, item)) {
            if (flux_msglist_append (ctx->closing, item) < 0
                || flux_msglist_append (moved, item) < 0)
                shell_log_errno ("error closing gdbmi session");
            flux_msglist_delete (l);
        }
        item = flux_msglist_next (l);
    }
}

/* End the sender's sessions without responding, and detach their targets.
 * Targets with an attach in progress are detached by attach_cb().
 */
static void disconnect_cb (flux_t *h,
                           flux_msg_handler_t *mh,
                           const flux_msg_t *msg,
                           void *arg)
{
    struct gdbmi_ctx *ctx = arg;
    const flux_msg_t *item;
    struct flux_msglist *moved;

    if (!ctx->allowed || !(moved = flux_msglist_create ()))
        return;
    session_close (ctx, ctx->pending, msg, moved);
    session_close (ctx, ctx->sessions, msg, moved);
    (void)gdbmi_session_detach (ctx->session,
                                match_sender,
                                (void *)msg,
                                NULL,
                                0,
                                NULL,
                                NULL);
    while ((item = flux_msglist_pop (moved))) {
        session_check (ctx, item);
        flux_msg_decref (item);
    }
    flux_msglist_destroy (moved);
}

typedef int (*gdbmi_op_f)(struct gdbmi_ctx *ctx,
                          struct targets *t,
                          json_t *args,
                          struct gdbmi_request *req);

static const struct {
    const char *method;
    gdbmi_op_f op;
} methods[] = {
    { "gdbmi.attach", op_attach },
    { "gdbmi.command", op_command },
    { "gdbmi.backtrace", op_backtrace },
    { "gdbmi.detach", op_detach },
};

static void gdbmi_cb (flux_t *h,
                      flux_msg_handler_t *mh,
                      const flux_msg_t *msg,
                      void *arg)
{
    struct gdbmi_ctx *ctx = arg;
    const char *topic;
    const char *ranks;
    json_t *args;
    struct targets t = { 0 };
    struct gdbmi_request *req = NULL;
    gdbmi_op_f op = NULL;
    size_t i;

    if (!ctx->allowed) {
        errno = EPERM;
        goto error;
    }
    if (flux_msg_get_topic (msg, &topic) < 0)
        goto error;
    for (i = 0; i < sizeof (methods) / sizeof (methods[0]); i++) {
        if (strends (topic, methods[i].method))
            op = methods[i].op;
    }
    if (!op) {
        errno = ENOSYS;
        goto error;
    }
    if (flux_request_unpack (msg, NULL, "{s:s}", "ranks", &ranks) < 0
        || flux_request_unpack (msg, NULL, "o", &args) < 0) {
        errno = EPROTO;
        goto error;
    }
    if (targets_select (ctx->shell, ranks, &t) < 0
        || !(req = request_create (ctx, msg)))
        goto error;
    if (op (ctx, &t, args, req) < 0)
        goto error;
    targets_free (&t);
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("error responding to debug request");
    request_destroy (req);
    targets_free (&t);
}

/* Hold the shell until the debugger reports the exit of a traced task.
 */
static int gdbmi_task_exit (flux_plugin_t *p,
                            const char *topic,
                            flux_plugin_arg_t *args,
                            void *data)
{
    struct gdbmi_ctx *ctx = data;
    flux_shell_task_t *task;
    const char *state;
    int rank;

    if (!(task = flux_shell_current_task (ctx->shell))
        || flux_shell_task_info_unpack (task, "{s:i}", "rank", &rank) < 0
        || !(state = gdbmi_session_state (ctx->session, rank))
        || (!streq (state, "stopped") && !streq (state, "running"))
        || idset_test (ctx->exiting, rank))
        return 0;
    if (idset_set (ctx->exiting, rank) < 0
        || flux_shell_add_completion_ref (ctx->shell, "gdbmi.exit") < 0)
        shell_log_errno ("error waiting for the debugger of task %d", rank);
    return 0;
}

static bool signal_terminates (int signum)
{
    switch (signum) {
        case SIGSTOP:
        case SIGTSTP:
        case SIGTTIN:
        case SIGTTOU:
        case SIGCONT:
        case SIGCHLD:
        case SIGURG:
        case SIGWINCH:
            return false;
    }
    return true;
}

/* Release all targets before the tasks are sent a terminating signal,
 * as in RFC 55 Job Termination.  Hold the shell until the detached
 * results are sent.
 */
static int gdbmi_kill (flux_plugin_t *p,
                       const char *topic,
                       flux_plugin_arg_t *args,
                       void *data)
{
    struct gdbmi_ctx *ctx = data;
    int signum = 0;
    const char *name;
    char reason[64];

    (void)flux_plugin_arg_unpack (args,
                                  FLUX_PLUGIN_ARG_IN,
                                  "{s:i}",
                                  "signum", &signum);
    if (!signal_terminates (signum))
        return 0;
    if ((name = sigutil_signame (signum)))
        snprintf (reason, sizeof (reason), "tasks are being sent %s", name);
    else
        snprintf (reason, sizeof (reason), "tasks are being sent %d", signum);
    if (gdbmi_session_release (ctx->session, reason) > 0) {
        shell_warn ("detaching debugger: %s", reason);
        if (!ctx->releasing
            && gdbmi_session_count (ctx->session, NULL) > 0
            && flux_shell_add_completion_ref (ctx->shell,
                                              "gdbmi.release") >= 0)
            ctx->releasing = true;
    }
    return 0;
}

static void session_list_end (struct gdbmi_ctx *ctx, struct flux_msglist *l)
{
    flux_t *h = flux_shell_get_flux (ctx->shell);
    const flux_msg_t *msg;

    if (l) {
        while ((msg = flux_msglist_pop (l))) {
            (void)flux_respond_error (h, msg, ENODATA, NULL);
            flux_msg_decref (msg);
        }
        flux_msglist_destroy (l);
    }
}

static void gdbmi_ctx_destroy (struct gdbmi_ctx *ctx)
{
    if (ctx) {
        int saved_errno = errno;
        gdbmi_session_destroy (ctx->session);
        flux_watcher_destroy (ctx->flush_w);
        idset_destroy (ctx->exiting);
        session_list_end (ctx, ctx->pending);
        session_list_end (ctx, ctx->sessions);
        flux_msglist_destroy (ctx->closing);
        free (ctx);
        errno = saved_errno;
    }
}

static int gdbmi_init (flux_plugin_t *p,
                       const char *topic,
                       flux_plugin_arg_t *args,
                       void *data)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    flux_reactor_t *r = flux_get_reactor (flux_shell_get_flux (shell));
    struct gdbmi_ctx *ctx;
    int owner;
    size_t i;

    // Serve only jobs that run as the instance owner (RFC 55 Authorization).
    if (flux_shell_info_unpack (shell, "{s:i}", "instance_owner", &owner) < 0)
        return -1;
    if (!(ctx = calloc (1, sizeof (*ctx))))
        return -1;
    ctx->shell = shell;
    ctx->allowed = ((uid_t)owner == getuid ());
    if (!(ctx->session = gdbmi_session_create (r))
        || !(ctx->pending = flux_msglist_create ())
        || !(ctx->sessions = flux_msglist_create ())
        || !(ctx->closing = flux_msglist_create ())
        || !(ctx->exiting = idset_create (0, IDSET_FLAG_AUTOGROW))
        || !(ctx->flush_w = flux_timer_watcher_create (r,
                                                       COMBINE_DELAY,
                                                       0.,
                                                       flush_cb,
                                                       ctx))
        || flux_plugin_aux_set (p,
                                NULL,
                                ctx,
                                (flux_free_f)gdbmi_ctx_destroy) < 0) {
        gdbmi_ctx_destroy (ctx);
        return -1;
    }
    gdbmi_session_set_notify (ctx->session, notify_cb, ctx);
    if (flux_plugin_add_handler (p, "shell.kill", gdbmi_kill, ctx) < 0
        || flux_plugin_add_handler (p, "task.exit", gdbmi_task_exit, ctx) < 0
        || flux_shell_service_register (shell,
                                        "gdbmi.disconnect",
                                        disconnect_cb,
                                        ctx) < 0)
        return -1;
    for (i = 0; i < sizeof (methods) / sizeof (methods[0]); i++) {
        if (flux_shell_service_register (shell,
                                         methods[i].method,
                                         gdbmi_cb,
                                         ctx) < 0)
            return -1;
    }
    return 0;
}

struct shell_builtin builtin_gdbmi = {
    .name = FLUX_SHELL_PLUGIN_NAME,
    .init = gdbmi_init,
};

// vi:ts=4 sw=4 expandtab
