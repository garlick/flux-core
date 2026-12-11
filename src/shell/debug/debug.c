/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* debug.c - attach gdb to local tasks on request
 *
 * See doc/guide/pdb.rst for the protocol.
 */
#define FLUX_SHELL_PLUGIN_NAME "debug"

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <signal.h>
#include <sys/types.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/shell.h>
#include <flux/idset.h>

#include "ccan/str/str.h"
#include "src/common/libutil/sigutil.h"
#include "builtins.h"
#include "debug/debug_session.h"

struct debug_ctx {
    flux_shell_t *shell;
    struct debug_session *session;
    struct flux_msglist *watchers;
};

struct debug_request {
    struct debug_ctx *ctx;
    const flux_msg_t *msg;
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
    if (!streq (ranks, "all") && !(ids = idset_decode (ranks)))
        return -1;
    for (task = flux_shell_task_first (shell); task != NULL;
         task = flux_shell_task_next (shell))
        size++;
    // non-NULL even if empty, since debug_session treats NULL as "all"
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

static void respond_cb (struct debug_session *s, json_t *result, void *arg)
{
    struct debug_request *req = arg;
    flux_t *h = flux_shell_get_flux (req->ctx->shell);

    if (flux_respond_pack (h, req->msg, "{s:O}", "results", result) < 0)
        shell_log_errno ("error responding to debug request");
    flux_msg_decref (req->msg);
    flux_shell_remove_completion_ref (req->ctx->shell, "debug");
    free (req);
}

static struct debug_request *request_create (struct debug_ctx *ctx,
                                             const flux_msg_t *msg)
{
    struct debug_request *req;

    if (!(req = calloc (1, sizeof (*req))))
        return NULL;
    req->ctx = ctx;
    req->msg = flux_msg_incref (msg);
    flux_shell_add_completion_ref (ctx->shell, "debug");
    return req;
}

static void request_destroy (struct debug_request *req)
{
    if (req) {
        int saved_errno = errno;
        flux_msg_decref (req->msg);
        flux_shell_remove_completion_ref (req->ctx->shell, "debug");
        free (req);
        errno = saved_errno;
    }
}

static int op_attach (struct debug_ctx *ctx,
                      struct targets *t,
                      json_t *args,
                      struct debug_request *req)
{
    return debug_session_attach (ctx->session,
                                 t->ranks,
                                 t->pids,
                                 t->count,
                                 respond_cb,
                                 req);
}

static int op_command (struct debug_ctx *ctx,
                       struct targets *t,
                       json_t *args,
                       struct debug_request *req)
{
    const char *mi;
    double timeout = 0.;

    if (json_unpack (args, "{s:s s?F}", "mi", &mi, "timeout", &timeout) < 0) {
        errno = EPROTO;
        return -1;
    }
    return debug_session_command (ctx->session,
                                  t->ranks,
                                  t->count,
                                  mi,
                                  timeout,
                                  respond_cb,
                                  req);
}

static int op_detach (struct debug_ctx *ctx,
                      struct targets *t,
                      json_t *args,
                      struct debug_request *req)
{
    return debug_session_detach (ctx->session,
                                 t->ranks,
                                 t->count,
                                 respond_cb,
                                 req);
}

static int op_status (struct debug_ctx *ctx,
                      struct targets *t,
                      json_t *args,
                      struct debug_request *req)
{
    json_t *result;

    if (!(result = debug_session_status (ctx->session, t->ranks, t->count)))
        return -1;
    respond_cb (ctx->session, result, req);
    json_decref (result);
    return 0;
}

static void watch_cb (struct debug_session *s, json_t *result, void *arg)
{
    struct debug_ctx *ctx = arg;
    flux_t *h = flux_shell_get_flux (ctx->shell);
    const flux_msg_t *msg;

    msg = flux_msglist_first (ctx->watchers);
    while (msg) {
        if (flux_respond_pack (h, msg, "{s:O}", "results", result) < 0)
            shell_log_errno ("error responding to debug.watch request");
        msg = flux_msglist_next (ctx->watchers);
    }
}

/* Watch requests do not hold a completion reference, and are ended with
 * ENODATA when the shell exits.
 */
static void watch_request_cb (flux_t *h,
                              flux_msg_handler_t *mh,
                              const flux_msg_t *msg,
                              void *arg)
{
    struct debug_ctx *ctx = arg;
    json_t *result;

    if (flux_request_decode (msg, NULL, NULL) < 0)
        goto error;
    if (!flux_msg_is_streaming (msg)) {
        errno = EPROTO;
        goto error;
    }
    if (flux_msglist_append (ctx->watchers, msg) < 0)
        goto error;
    if ((result = debug_session_status (ctx->session, NULL, 0))) {
        if (flux_respond_pack (h, msg, "{s:O}", "results", result) < 0)
            shell_log_errno ("error responding to debug.watch request");
        json_decref (result);
    }
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("error responding to debug.watch request");
}

static void disconnect_cb (flux_t *h,
                           flux_msg_handler_t *mh,
                           const flux_msg_t *msg,
                           void *arg)
{
    struct debug_ctx *ctx = arg;

    (void)flux_msglist_disconnect (ctx->watchers, msg);
}

typedef int (*debug_op_f)(struct debug_ctx *ctx,
                          struct targets *t,
                          json_t *args,
                          struct debug_request *req);

static const struct {
    const char *method;
    debug_op_f op;
} methods[] = {
    { "debug.attach", op_attach },
    { "debug.command", op_command },
    { "debug.detach", op_detach },
    { "debug.status", op_status },
};

static void debug_cb (flux_t *h,
                      flux_msg_handler_t *mh,
                      const flux_msg_t *msg,
                      void *arg)
{
    struct debug_ctx *ctx = arg;
    const char *topic;
    const char *ranks;
    json_t *args;
    struct targets t = { 0 };
    struct debug_request *req = NULL;
    debug_op_f op = NULL;
    size_t i;

    if (flux_request_unpack (msg, &topic, "o", &args) < 0)
        goto error;
    if (json_unpack (args, "{s:s}", "ranks", &ranks) < 0) {
        errno = EPROTO;
        goto error;
    }
    for (i = 0; i < sizeof (methods) / sizeof (methods[0]); i++) {
        if (strends (topic, methods[i].method))
            op = methods[i].op;
    }
    if (!op) {
        errno = ENOSYS;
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

/* gdb would intercept the signal, and a killed task cannot be reaped
 * while it is traced, so release all targets before tasks are sent a
 * signal that would terminate them.
 */
static int debug_kill (flux_plugin_t *p,
                       const char *topic,
                       flux_plugin_arg_t *args,
                       void *data)
{
    struct debug_ctx *ctx = data;
    int signum = 0;

    (void)flux_plugin_arg_unpack (args,
                                  FLUX_PLUGIN_ARG_IN,
                                  "{s:i}",
                                  "signum", &signum);
    if (!signal_terminates (signum))
        return 0;
    if (debug_session_release (ctx->session) > 0)
        shell_warn ("detaching debugger: tasks are being sent %s",
                    sigutil_signame (signum));
    return 0;
}

static void debug_ctx_destroy (struct debug_ctx *ctx)
{
    if (ctx) {
        int saved_errno = errno;
        debug_session_destroy (ctx->session);
        if (ctx->watchers) {
            flux_t *h = flux_shell_get_flux (ctx->shell);
            const flux_msg_t *msg;
            while ((msg = flux_msglist_pop (ctx->watchers))) {
                (void)flux_respond_error (h, msg, ENODATA, NULL);
                flux_msg_decref (msg);
            }
            flux_msglist_destroy (ctx->watchers);
        }
        free (ctx);
        errno = saved_errno;
    }
}

static int debug_init (flux_plugin_t *p,
                       const char *topic,
                       flux_plugin_arg_t *args,
                       void *data)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    flux_reactor_t *r = flux_get_reactor (flux_shell_get_flux (shell));
    struct debug_ctx *ctx;
    size_t i;

    if (!(ctx = calloc (1, sizeof (*ctx))))
        return -1;
    ctx->shell = shell;
    if (!(ctx->session = debug_session_create (r))
        || !(ctx->watchers = flux_msglist_create ())
        || flux_plugin_aux_set (p,
                                NULL,
                                ctx,
                                (flux_free_f)debug_ctx_destroy) < 0) {
        debug_ctx_destroy (ctx);
        return -1;
    }
    debug_session_set_watch (ctx->session, watch_cb, ctx);
    if (flux_plugin_add_handler (p, "shell.kill", debug_kill, ctx) < 0
        || flux_shell_service_register (shell,
                                        "debug.watch",
                                        watch_request_cb,
                                        ctx) < 0
        || flux_shell_service_register (shell,
                                        "debug.disconnect",
                                        disconnect_cb,
                                        ctx) < 0)
        return -1;
    for (i = 0; i < sizeof (methods) / sizeof (methods[0]); i++) {
        if (flux_shell_service_register (shell,
                                         methods[i].method,
                                         debug_cb,
                                         ctx) < 0)
            return -1;
    }
    return 0;
}

struct shell_builtin builtin_debug = {
    .name = FLUX_SHELL_PLUGIN_NAME,
    .init = debug_init,
};

// vi:ts=4 sw=4 expandtab
