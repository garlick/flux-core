/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* debug_session.c - a set of mi_drivers indexed by task rank
 *
 * Each operation (attach, command, detach) gets a struct debug_op that
 * counts the targets it is waiting on and accumulates one result entry
 * per target.  The callback runs when the count reaches zero.
 *
 * A target is waiting on at most one attach or detach op at a time.
 * Commands are tracked per mi_driver_command() call.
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

struct debug_cmd {
    struct debug_op *op;
    int rank;
    struct debug_cmd *next;
};

struct debug_op {
    struct debug_session *session;
    int count;
    json_t *results;
    struct debug_cmd *cmds;
    debug_session_f cb;
    void *arg;
    struct debug_op *prev;
    struct debug_op *next;
};

struct debug_target {
    int rank;
    struct mi_driver *driver;
    struct debug_op *op;        // attach or detach op waiting on this target
    struct debug_session *session;
    struct debug_target *next;
};

struct debug_session {
    flux_reactor_t *r;
    struct debug_target *targets;
    struct debug_op *ops;
    debug_session_f watch_cb;
    void *watch_arg;
};

static struct debug_op *op_create (struct debug_session *s,
                                   debug_session_f cb,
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
    op->count = 1; // dropped when the op has been started on all targets
    op->next = s->ops;
    if (s->ops)
        s->ops->prev = op;
    s->ops = op;
    return op;
}

static void op_destroy (struct debug_op *op)
{
    if (op) {
        int saved_errno = errno;
        struct debug_cmd *cmd;

        if (op->prev)
            op->prev->next = op->next;
        else
            op->session->ops = op->next;
        if (op->next)
            op->next->prev = op->prev;
        while ((cmd = op->cmds)) {
            op->cmds = cmd->next;
            free (cmd);
        }
        json_decref (op->results);
        free (op);
        errno = saved_errno;
    }
}

static void op_decref (struct debug_op *op)
{
    if (--op->count == 0) {
        if (op->cb)
            op->cb (op->session, op->results, op->arg);
        op_destroy (op);
    }
}

// json_array_append_new() steals the reference to 'o', even on failure
static void op_append (struct debug_op *op, json_t *o)
{
    if (o)
        (void)json_array_append_new (op->results, o);
}

static json_t *target_status (struct debug_target *t)
{
    enum mi_driver_state state = mi_driver_state (t->driver);
    const char *error = mi_driver_error (t->driver);
    const char *reason = mi_driver_reason (t->driver);
    json_t *o;

    if (!(o = json_pack ("{s:i s:s}",
                         "rank", t->rank,
                         "state", mi_driver_state_string (state))))
        return NULL;
    if ((error && json_object_set_new (o, "error", json_string (error)) < 0)
        || (reason
            && json_object_set_new (o, "reason", json_string (reason)) < 0)) {
        json_decref (o);
        return NULL;
    }
    return o;
}

static json_t *rank_error (int rank, const char *error)
{
    return json_pack ("{s:i s:s s:s}",
                      "rank", rank,
                      "state", "detached",
                      "error", error);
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

static void target_unlink (struct debug_session *s, struct debug_target *t)
{
    struct debug_target **pp;

    for (pp = &s->targets; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == t) {
            *pp = t->next;
            return;
        }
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

/* Report the target's state to the op waiting on it, if the target has
 * reached a state that completes that op.  A target that has been
 * detached or failed is removed so that a later attach starts over.
 */
static void target_state_cb (struct mi_driver *d, void *arg)
{
    struct debug_target *t = arg;
    struct debug_session *s = t->session;
    enum mi_driver_state state = mi_driver_state (d);
    struct debug_op *op = t->op;
    bool gone = (state == MI_DRIVER_DETACHED || state == MI_DRIVER_FAILED);

    if (state == MI_DRIVER_ATTACHING || state == MI_DRIVER_DETACHING)
        return;
    if (s->watch_cb) {
        json_t *o;
        json_t *a;
        if ((o = target_status (t)) && (a = json_array ())) {
            if (json_array_append (a, o) == 0)
                s->watch_cb (s, a, s->watch_arg);
            json_decref (a);
        }
        json_decref (o);
    }
    if (op) {
        t->op = NULL;
        op_append (op, target_status (t));
    }
    if (gone) {
        target_unlink (s, t);
        target_destroy (t);
    }
    if (op)
        op_decref (op);
}

static struct debug_target *target_create (struct debug_session *s,
                                           int rank,
                                           pid_t pid)
{
    struct debug_target *t;
    struct mi_driver_ops ops = { .on_state = target_state_cb };

    if (!(t = calloc (1, sizeof (*t))))
        return NULL;
    t->rank = rank;
    t->session = s;
    if (!(t->driver = mi_driver_create (s->r, pid, &ops, t))) {
        target_destroy (t);
        return NULL;
    }
    t->next = s->targets;
    s->targets = t;
    return t;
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
        while (s->ops)
            op_destroy (s->ops);
        free (s);
        errno = saved_errno;
    }
}

int debug_session_attach (struct debug_session *s,
                          const int *ranks,
                          const pid_t *pids,
                          size_t n,
                          debug_session_f cb,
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
            if (t->op)
                op_append (op, rank_error (ranks[i], "operation in progress"));
            else
                op_append (op, target_status (t));
            continue;
        }
        if (!(t = target_create (s, ranks[i], pids[i]))) {
            op_append (op, rank_error (ranks[i], strerror (errno)));
            continue;
        }
        t->op = op;
        op->count++;
    }
    op_decref (op);
    return 0;
}

static void command_result_cb (struct mi_driver *d,
                               const struct mi_record *rec,
                               void *arg)
{
    struct debug_cmd *cmd = arg;
    struct debug_op *op = cmd->op;
    const char *state = mi_driver_state_string (mi_driver_state (d));
    json_t *o;

    if (!rec)
        o = json_pack ("{s:i s:s s:s}",
                       "rank", cmd->rank,
                       "state", state,
                       "error", strerror (errno));
    else {
        const char *console = mi_driver_console (d);
        o = json_pack ("{s:i s:s s:s s:O}",
                       "rank", cmd->rank,
                       "state", state,
                       "class", mi_record_class (rec),
                       "result", mi_record_results (rec));
        if (o
            && *console
            && json_object_set_new (o, "console", json_string (console)) < 0) {
            json_decref (o);
            o = NULL;
        }
    }
    op_append (op, o);
    op_decref (op);
}

static void command_issue (struct debug_op *op,
                           struct debug_target *t,
                           const char *mi,
                           double timeout)
{
    struct debug_cmd *cmd;

    if (!(cmd = calloc (1, sizeof (*cmd)))) {
        op_append (op, rank_error (t->rank, strerror (errno)));
        return;
    }
    cmd->op = op;
    cmd->rank = t->rank;
    if (mi_driver_command (t->driver, mi, timeout, command_result_cb, cmd)
        < 0) {
        json_t *o = target_status (t);
        (void)json_object_set_new (o, "error", json_string (strerror (errno)));
        op_append (op, o);
        free (cmd);
        return;
    }
    cmd->next = op->cmds;
    op->cmds = cmd;
    op->count++;
}

int debug_session_command (struct debug_session *s,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           double timeout,
                           debug_session_f cb,
                           void *arg)
{
    struct debug_op *op;
    struct debug_target *t;
    size_t i;

    if (!s || !mi || (n > 0 && !ranks)) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    if (ranks) {
        for (i = 0; i < n; i++) {
            if ((t = target_find (s, ranks[i])))
                command_issue (op, t, mi, timeout);
            else
                op_append (op, rank_error (ranks[i], "not attached"));
        }
    }
    else {
        for (t = s->targets; t != NULL; t = t->next)
            command_issue (op, t, mi, timeout);
    }
    op_decref (op);
    return 0;
}

static void detach_target (struct debug_op *op, struct debug_target *t)
{
    if (t->op) {
        op_append (op, rank_error (t->rank, "operation in progress"));
        return;
    }
    t->op = op;
    op->count++;
    (void)mi_driver_detach (t->driver);
}

int debug_session_detach (struct debug_session *s,
                          const int *ranks,
                          size_t n,
                          debug_session_f cb,
                          void *arg)
{
    struct debug_op *op;
    struct debug_target *t;
    struct debug_target *next;
    size_t i;

    if (!s || (n > 0 && !ranks)) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    if (ranks) {
        for (i = 0; i < n; i++) {
            if ((t = target_find (s, ranks[i])))
                detach_target (op, t);
            else
                op_append (op, rank_error (ranks[i], "not attached"));
        }
    }
    else {
        for (t = s->targets; t != NULL; t = next) {
            next = t->next;
            detach_target (op, t);
        }
    }
    op_decref (op);
    return 0;
}

int debug_session_release (struct debug_session *s)
{
    struct debug_target *t;
    struct debug_target *next;
    int count = 0;

    if (s) {
        for (t = s->targets; t != NULL; t = next) {
            next = t->next;
            if (mi_driver_state (t->driver) != MI_DRIVER_DETACHING) {
                (void)mi_driver_detach (t->driver);
                count++;
            }
        }
    }
    return count;
}

void debug_session_set_watch (struct debug_session *s,
                              debug_session_f cb,
                              void *arg)
{
    if (s) {
        s->watch_cb = cb;
        s->watch_arg = arg;
    }
}

json_t *debug_session_status (struct debug_session *s,
                              const int *ranks,
                              size_t n)
{
    json_t *arr;
    struct debug_target *t;
    size_t i;

    if (!s || (n > 0 && !ranks)) {
        errno = EINVAL;
        return NULL;
    }
    if (!(arr = json_array ()))
        goto nomem;
    for (t = s->targets; t != NULL; t = t->next) {
        json_t *o;

        if (ranks) {
            for (i = 0; i < n; i++) {
                if (ranks[i] == t->rank)
                    break;
            }
            if (i == n)
                continue;
        }
        if (!(o = target_status (t)) || json_array_append_new (arr, o) < 0)
            goto nomem;
    }
    return arr;
nomem:
    json_decref (arr);
    errno = ENOMEM;
    return NULL;
}

// vi:ts=4 sw=4 expandtab
