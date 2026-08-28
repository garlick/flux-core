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
#include <jansson.h>

#include <flux/core.h>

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

/*
 * vi:ts=4 sw=4 expandtab
 */
