/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* debug_session.c - a group of gdb/MI drivers driven as one (design §6.5)
 *
 * The session owns a rank -> mi_driver map (a linked list of debug_target,
 * since a node's task count is small) and performs async fan-out/gather over a
 * set of targets.  Each group op (attach/command/interrupt/detach) allocates
 * its own gather context (struct debug_op): an outstanding-target counter plus
 * an accumulating JSON result array plus the caller's group callback.  Because
 * each op carries its own context, concurrent ops need no session-wide lock
 * (mirroring mpir's per-request proctable_gather).
 *
 * A group callback fires exactly once, when the op's outstanding counter
 * reaches zero.  mi_driver_create() never fires a callback synchronously (its
 * on_ready waits on gdb I/O from the reactor), so incrementing the counter as
 * targets are added within a submit loop is race-free; the trailing
 * op_check_done() handles the all-immediate case (e.g. every rank already
 * attached, so the op waits on nothing).
 *
 * stopped/running state is read from mi_driver_is_stopped(): the mi_driver
 * updates that flag from *exec async records independent of its on_async hook,
 * so the session need not register on_async.  A per-target "unresponsive" flag
 * latches when one of the target's commands times out (§7.1).
 *
 * See debug_session.h for the API and the pinned result JSON shapes.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <jansson.h>

#include <flux/core.h>

#include "ccan/str/str.h"
#include "mi_driver.h"
#include "debug_session.h"

/* Lifecycle of one target's driver within the map. */
enum debug_target_state {
    DEBUG_TARGET_ATTACHING,     /* mi_driver spawned; awaiting on_ready       */
    DEBUG_TARGET_READY,         /* attached; commands may be issued           */
    DEBUG_TARGET_FAILED,        /* startup/attach failed; driver inert        */
};

/* One rank's gdb/MI driver in the session map. */
struct debug_target {
    int rank;
    pid_t pid;
    struct mi_driver *driver;
    enum debug_target_state state;
    bool unresponsive;              /* a command against this rank timed out  */
    struct debug_session *session;
    struct debug_op *pending_op;    /* attach op awaiting this rank's on_ready */
    struct debug_target *next;
};

/* Per-op gather context: fires cb once `outstanding` reaches zero. */
struct debug_op {
    struct debug_session *session;
    int outstanding;                /* targets not yet settled in this op     */
    json_t *results;                /* accumulating per-rank result array     */
    debug_session_cb cb;
    void *arg;
};

/* Per-command correlation: which op and target an mi_driver_command belongs
 * to.  One is allocated per issued command and freed in its result callback. */
struct debug_cmd {
    struct debug_op *op;
    struct debug_target *target;
};

struct debug_session {
    flux_reactor_t *r;
    struct debug_target *targets;   /* rank -> mi_driver map (linked list)    */
};

/* Map the target's observable run state to a protocol state string. */
static const char *target_state_str (struct debug_target *t)
{
    if (t->unresponsive || t->state == DEBUG_TARGET_FAILED)
        return "unresponsive";
    if (t->state == DEBUG_TARGET_READY)
        return mi_driver_is_stopped (t->driver) ? "stopped" : "running";
    return "unresponsive";          /* still attaching: not yet observable    */
}

static struct debug_target *target_find (struct debug_session *s, int rank)
{
    struct debug_target *t;

    for (t = s->targets; t != NULL; t = t->next) {
        if (t->rank == rank)
            return t;
    }
    return NULL;
}

/* Unlink t from the session map (no-op if not present). */
static void target_unlink (struct debug_session *s, struct debug_target *t)
{
    struct debug_target **pp = &s->targets;

    while (*pp) {
        if (*pp == t) {
            *pp = t->next;
            t->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void target_destroy (struct debug_target *t)
{
    if (t) {
        int saved_errno = errno;
        mi_driver_destroy (t->driver);
        free (t);
        errno = saved_errno;
    }
}

static void target_ready_cb (struct mi_driver *d, int err, void *arg);
static void target_async_cb (struct mi_driver *d,
                             const struct mi_record *rec,
                             void *arg);

/* Create a target for (rank, pid), spawn its mi_driver, and link it into the
 * map in the ATTACHING state.  Returns the target, or NULL with errno set. */
static struct debug_target *target_create (struct debug_session *s,
                                           int rank,
                                           pid_t pid)
{
    struct debug_target *t;
    mi_driver_ops_t ops = {
        .on_ready = target_ready_cb,
        .on_async = target_async_cb,
    };

    if (!(t = calloc (1, sizeof (*t))))
        return NULL;
    t->rank = rank;
    t->pid = pid;
    t->session = s;
    t->state = DEBUG_TARGET_ATTACHING;
    if (!(t->driver = mi_driver_create (s->r, pid, &ops, t))) {
        target_destroy (t);
        return NULL;
    }
    t->next = s->targets;
    s->targets = t;
    return t;
}

static struct debug_op *op_create (struct debug_session *s,
                                   debug_session_cb cb,
                                   void *arg)
{
    struct debug_op *op;

    if (!(op = calloc (1, sizeof (*op))))
        return NULL;
    if (!(op->results = json_array ())) {
        free (op);
        errno = ENOMEM;
        return NULL;
    }
    op->session = s;
    op->cb = cb;
    op->arg = arg;
    return op;
}

static void op_destroy (struct debug_op *op)
{
    if (op) {
        int saved_errno = errno;
        json_decref (op->results);
        free (op);
        errno = saved_errno;
    }
}

/* Append one {rank, state, err} entry to an attach/detach result array.  Best
 * effort: on an (unlikely) allocation failure the entry is dropped rather than
 * failing the whole op. */
static void op_add_status (struct debug_op *op,
                           int rank,
                           const char *state,
                           int err)
{
    json_t *o;

    if (!(o = json_pack ("{s:i s:s s:i}",
                         "rank", rank,
                         "state", state,
                         "err", err)))
        return;
    if (json_array_append_new (op->results, o) < 0)
        json_decref (o);
}

/* Append one command/interrupt result entry: {rank, state, class} plus, when
 * present, "result" (the ^done results object, on success) or "msg" (the
 * ^error message).  Best effort, like op_add_status. */
static void op_add_command (struct debug_op *op,
                            int rank,
                            const char *state,
                            const char *cls,
                            json_t *result,
                            const char *msg)
{
    json_t *o;

    if (result)
        o = json_pack ("{s:i s:s s:s s:O}",
                       "rank", rank,
                       "state", state,
                       "class", cls,
                       "result", result);
    else if (msg)
        o = json_pack ("{s:i s:s s:s s:s}",
                       "rank", rank,
                       "state", state,
                       "class", cls,
                       "msg", msg);
    else
        o = json_pack ("{s:i s:s s:s}",
                       "rank", rank,
                       "state", state,
                       "class", cls);
    if (!o)
        return;
    if (json_array_append_new (op->results, o) < 0)
        json_decref (o);
}

/* Fire the group callback and free the op once all its targets have settled. */
static void op_check_done (struct debug_op *op)
{
    if (op->outstanding == 0) {
        if (op->cb)
            op->cb (op->session, op->results, op->arg);
        op_destroy (op);
    }
}

/* Settle a target's pending attach op: record its state, drop it from the op's
 * outstanding count, and fire the group callback if it was the last. */
static void target_attach_settle (struct debug_target *t, int err)
{
    struct debug_op *op = t->pending_op;

    t->pending_op = NULL;
    if (op) {
        op_add_status (op, t->rank, target_state_str (t), err);
        op->outstanding--;
        op_check_done (op);
    }
}

/* mi_driver on_ready for a target during its attach op.  A successful attach is
 * not settled until the target is actually stopped (the *stopped async can
 * arrive after the -target-attach ^result, §3.3): if it is not stopped yet,
 * hold the op open and let target_async_cb settle it on the *stopped. */
static void target_ready_cb (struct mi_driver *d, int err, void *arg)
{
    struct debug_target *t = arg;

    if (err) {
        t->state = DEBUG_TARGET_FAILED;
        target_attach_settle (t, err);
        return;
    }
    t->state = DEBUG_TARGET_READY;
    if (mi_driver_is_stopped (d))
        target_attach_settle (t, 0);
}

/* mi_driver on_async for a target.  Only of interest while an attach op is
 * still pending on this target: settle it once the attach *stopped arrives. */
static void target_async_cb (struct mi_driver *d,
                             const struct mi_record *rec,
                             void *arg)
{
    struct debug_target *t = arg;

    if (t->pending_op
        && t->state == DEBUG_TARGET_READY
        && mi_driver_is_stopped (d))
        target_attach_settle (t, 0);
}

struct debug_session *debug_session_create (flux_reactor_t *r)
{
    struct debug_session *s;

    if (!r) {
        errno = EINVAL;
        return NULL;
    }
    if (!(s = calloc (1, sizeof (*s))))
        return NULL;
    s->r = r;
    return s;
}

void debug_session_destroy (struct debug_session *s)
{
    if (s) {
        int saved_errno = errno;
        struct debug_target *t;

        while ((t = s->targets)) {
            s->targets = t->next;
            target_destroy (t);
        }
        free (s);
        errno = saved_errno;
    }
}

int debug_session_attach (struct debug_session *s,
                          const int *ranks,
                          const pid_t *pids,
                          size_t n,
                          debug_session_cb cb,
                          void *arg)
{
    struct debug_op *op;
    size_t i;

    if (!s || (n > 0 && (!ranks || !pids))) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    for (i = 0; i < n; i++) {
        struct debug_target *t;

        if ((t = target_find (s, ranks[i]))) {
            /* Idempotent per rank (§6.4): no second driver, report state. */
            op_add_status (op, t->rank, target_state_str (t), 0);
            continue;
        }
        if (!(t = target_create (s, ranks[i], pids[i]))) {
            op_add_status (op, ranks[i], "unresponsive", errno);
            continue;
        }
        t->pending_op = op;
        op->outstanding++;
    }
    op_check_done (op);
    return 0;
}

/* mi_driver result callback for one command in a command/interrupt op.  Records
 * the per-rank {rank, state, class, result|msg} entry (a NULL rec means the
 * per-command timeout fired: mark the rank unresponsive, §7.1). */
static void cmd_result_cb (struct mi_driver *d,
                           long token,
                           const struct mi_record *rec,
                           void *arg)
{
    struct debug_cmd *cc = arg;
    struct debug_op *op = cc->op;
    struct debug_target *t = cc->target;

    if (!rec) {
        t->unresponsive = true;
        op_add_command (op, t->rank, "unresponsive", "error", NULL,
                        "command timed out");
    }
    else {
        const char *cls = mi_record_class (rec);
        json_t *results = mi_record_results (rec);
        const char *msg = NULL;

        if (!cls)
            cls = "error";
        if (streq (cls, "error")) {
            if (results)
                (void)json_unpack (results, "{s:s}", "msg", &msg);
            op_add_command (op, t->rank, target_state_str (t), cls, NULL,
                            msg ? msg : "command failed");
        }
        else if (streq (cls, "done") && results) {
            op_add_command (op, t->rank, target_state_str (t), cls, results,
                            NULL);
        }
        else {                          /* ^running and other classes */
            op_add_command (op, t->rank, target_state_str (t), cls, NULL, NULL);
        }
    }
    op->outstanding--;
    op_check_done (op);
    free (cc);
}

/* Issue `mi` to one target within op `op`, correlating its ^result back to the
 * op's gather.  A rank that is not attached, or whose driver rejects the
 * command, records an immediate error entry and is not counted as outstanding.
 */
static void command_issue (struct debug_op *op,
                           struct debug_target *t,
                           int rank,
                           const char *mi,
                           double timeout)
{
    struct debug_cmd *cc;

    if (!t || t->state != DEBUG_TARGET_READY) {
        op_add_command (op, rank, "unresponsive", "error", NULL,
                        "rank not attached");
        return;
    }
    if (!(cc = calloc (1, sizeof (*cc)))) {
        op_add_command (op, rank, target_state_str (t), "error", NULL,
                        "out of memory");
        return;
    }
    cc->op = op;
    cc->target = t;
    if (mi_driver_command (t->driver, mi, timeout, cmd_result_cb, cc) < 0) {
        int saved_errno = errno;
        if (saved_errno == ETIMEDOUT)
            t->unresponsive = true;     /* already marked unresponsive (§7.1) */
        op_add_command (op, rank, target_state_str (t), "error", NULL,
                        strerror (saved_errno));
        free (cc);
        return;
    }
    op->outstanding++;
}

/* Common fan-out for command and interrupt: issue `mi` to the targeted attached
 * ranks (ranks == NULL => all attached) and gather the ^results. */
static int session_fanout (struct debug_session *s,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           double timeout,
                           debug_session_cb cb,
                           void *arg)
{
    struct debug_op *op;
    size_t i;

    if (!s || !mi || (n > 0 && !ranks)) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    if (ranks) {
        for (i = 0; i < n; i++)
            command_issue (op, target_find (s, ranks[i]), ranks[i], mi,
                           timeout);
    }
    else {
        struct debug_target *t;
        for (t = s->targets; t != NULL; t = t->next)
            command_issue (op, t, t->rank, mi, timeout);
    }
    op_check_done (op);
    return 0;
}

int debug_session_command (struct debug_session *s,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           double timeout,
                           debug_session_cb cb,
                           void *arg)
{
    return session_fanout (s, ranks, n, mi, timeout, cb, arg);
}

int debug_session_interrupt (struct debug_session *s,
                             const int *ranks,
                             size_t n,
                             debug_session_cb cb,
                             void *arg)
{
    /* -exec-interrupt returns ^done immediately (the *stopped follows async);
     * gather the ^results like a command.  No per-command timeout. */
    return session_fanout (s, ranks, n, "-exec-interrupt", 0., cb, arg);
}

/* Detach one rank: report its last observed state, then unlink and destroy its
 * driver (SIGKILLs gdb; the kernel auto-detaches the target, §7.3).  A rank not
 * in the map is an idempotent no-op reporting "unresponsive". */
static void detach_one (struct debug_session *s,
                        struct debug_op *op,
                        struct debug_target *t,
                        int rank)
{
    if (!t) {
        op_add_status (op, rank, "unresponsive", 0);
        return;
    }
    op_add_status (op, t->rank, target_state_str (t), 0);
    target_unlink (s, t);
    target_destroy (t);
}

int debug_session_detach (struct debug_session *s,
                          const int *ranks,
                          size_t n,
                          debug_session_cb cb,
                          void *arg)
{
    struct debug_op *op;
    size_t i;

    if (!s || (n > 0 && !ranks)) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    /* Detach is synchronous (no reactor round-trip): the op stays at zero
     * outstanding and op_check_done() fires the group callback once below. */
    if (ranks) {
        for (i = 0; i < n; i++)
            detach_one (s, op, target_find (s, ranks[i]), ranks[i]);
    }
    else {
        struct debug_target *t;
        /* detach_one unlinks the head each pass, so the list drains. */
        while ((t = s->targets))
            detach_one (s, op, t, t->rank);
    }
    op_check_done (op);
    return 0;
}

/* True if `rank` is present in the ranks[0..n) selection. */
static bool rank_selected (const int *ranks, size_t n, int rank)
{
    size_t i;

    for (i = 0; i < n; i++) {
        if (ranks[i] == rank)
            return true;
    }
    return false;
}

json_t *debug_session_status (struct debug_session *s,
                              const int *ranks,
                              size_t n)
{
    json_t *arr;
    struct debug_target *t;

    if (!s || (n > 0 && !ranks)) {
        errno = EINVAL;
        return NULL;
    }
    if (!(arr = json_array ())) {
        errno = ENOMEM;
        return NULL;
    }
    for (t = s->targets; t != NULL; t = t->next) {
        json_t *o;

        if (ranks && !rank_selected (ranks, n, t->rank))
            continue;
        if (!(o = json_pack ("{s:i s:b s:s}",
                             "rank", t->rank,
                             "attached", t->state == DEBUG_TARGET_READY,
                             "state", target_state_str (t)))
            || json_array_append_new (arr, o) < 0) {
            json_decref (o);
            json_decref (arr);
            errno = ENOMEM;
            return NULL;
        }
    }
    return arr;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
