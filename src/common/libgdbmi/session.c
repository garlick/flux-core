/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* session.c - a set of gdbmi_drivers indexed by task rank
 *
 * A struct gdbmi_op is one attach, command, or detach operation.  It
 * counts the targets it waits on and collects one result per target.
 * A target waits on at most one attach or detach op at a time.
 *
 * Ownership and concurrency follow RFC 55 Ownership and Concurrency.
 * An attach of a detaching target waits on s->waiters.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/idset.h>

#include "ccan/str/str.h"
#include "driver.h"
#include "session.h"

struct gdbmi_command {
    struct gdbmi_op *op;
    int rank;
    struct gdbmi_command *next;
};

struct gdbmi_op {
    struct gdbmi_session *session;
    bool detach;                // targets are also reported to their owner
    int count;
    json_t *results;
    struct gdbmi_command *cmds;
    gdbmi_session_f cb;
    void *arg;
    struct gdbmi_op *prev;
    struct gdbmi_op *next;
};

struct gdbmi_target {
    int rank;
    const void *owner;
    struct gdbmi_driver *driver;
    struct gdbmi_op *op;        // attach or detach op waiting on this target
    bool detach;                // detach when the attach completes
    char *release_reason;       // why gdbmi_session_release() detached it
    struct gdbmi_session *session;
    struct gdbmi_target *next;
};

// an attach of a rank whose target is detaching
struct gdbmi_waiter {
    struct gdbmi_op *op;
    const void *owner;
    int rank;
    pid_t pid;
    bool detach;                // detach when the attach completes
    struct gdbmi_waiter *next;
};

struct gdbmi_session {
    flux_reactor_t *r;
    struct gdbmi_target *targets;
    struct gdbmi_waiter *waiters; // in order of arrival
    struct gdbmi_op *ops;
    gdbmi_session_notify_f notify_cb;
    void *notify_arg;
};

static struct gdbmi_op *op_create (struct gdbmi_session *s,
                                   gdbmi_session_f cb,
                                   void *arg)
{
    struct gdbmi_op *op;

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

static void op_destroy (struct gdbmi_op *op)
{
    if (op) {
        int saved_errno = errno;
        struct gdbmi_command *cmd;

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

/* The callback must not destroy the session.
 */
static void op_decref (struct gdbmi_op *op)
{
    if (--op->count == 0) {
        if (op->cb)
            op->cb (op->session, op->results, op->arg);
        op_destroy (op);
    }
}

// json_array_append_new() steals the reference to 'o', even on failure
static void op_append (struct gdbmi_op *op, json_t *o)
{
    if (o)
        (void)json_array_append_new (op->results, o);
}

static json_t *target_status (struct gdbmi_target *t)
{
    enum gdbmi_driver_state state = gdbmi_driver_state (t->driver);
    const char *error = gdbmi_driver_error (t->driver);
    const char *reason = gdbmi_driver_reason (t->driver);
    json_t *o;

    if (state == GDBMI_DRIVER_DETACHED && t->release_reason)
        reason = t->release_reason;
    if (!(o = json_pack ("{s:i s:s}",
                         "rank", t->rank,
                         "state", gdbmi_driver_state_string (state))))
        return NULL;
    if ((error && json_object_set_new (o, "error", json_string (error)) < 0)
        || (reason
            && json_object_set_new (o, "reason", json_string (reason)) < 0)) {
        json_decref (o);
        return NULL;
    }
    return o;
}

static bool detaching (struct gdbmi_target *t)
{
    return gdbmi_driver_state (t->driver) == GDBMI_DRIVER_DETACHING;
}

/* Return true if the target has an attach or detach in progress.
 */
static bool busy (struct gdbmi_target *t)
{
    return t->op != NULL
           || gdbmi_driver_state (t->driver) == GDBMI_DRIVER_ATTACHING
           || detaching (t);
}

static json_t *rank_error (int rank, const char *error)
{
    return json_pack ("{s:i s:s s:s}",
                      "rank", rank,
                      "state", "detached",
                      "error", error);
}

static struct gdbmi_target *target_find (struct gdbmi_session *s, int rank)
{
    struct gdbmi_target *t;

    for (t = s->targets; t != NULL; t = t->next) {
        if (t->rank == rank)
            return t;
    }
    return NULL;
}

static void target_unlink (struct gdbmi_session *s, struct gdbmi_target *t)
{
    struct gdbmi_target **pp;

    for (pp = &s->targets; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == t) {
            *pp = t->next;
            return;
        }
    }
}

static void target_destroy (struct gdbmi_target *t)
{
    if (t) {
        int saved_errno = errno;
        gdbmi_driver_destroy (t->driver);
        free (t->release_reason);
        free (t);
        errno = saved_errno;
    }
}

static void notify (struct gdbmi_session *s, const void *owner, json_t *o)
{
    json_t *a;

    if (s->notify_cb && o && (a = json_array ())) {
        if (json_array_append (a, o) == 0)
            s->notify_cb (s, owner, a, s->notify_arg);
        json_decref (a);
    }
}

static void waiters_start (struct gdbmi_session *s, int rank);

/* Report the target's state to the op waiting on it, if the target has
 * reached a state that completes that op, or else to the owner.  A
 * detached or failed target is removed before the owner is notified.
 */
static void target_state_cb (struct gdbmi_driver *d, void *arg)
{
    struct gdbmi_target *t = arg;
    struct gdbmi_session *s = t->session;
    enum gdbmi_driver_state state = gdbmi_driver_state (d);
    struct gdbmi_op *op = t->op;
    const void *owner = t->owner;
    bool gone = (state == GDBMI_DRIVER_DETACHED
                 || state == GDBMI_DRIVER_FAILED);
    json_t *o;

    if (state == GDBMI_DRIVER_ATTACHING || state == GDBMI_DRIVER_DETACHING)
        return;
    o = target_status (t);
    t->op = NULL;
    if (gone) {
        int rank = t->rank;
        target_unlink (s, t);
        target_destroy (t);
        waiters_start (s, rank);
    }
    else if (t->detach) {
        t->detach = false;
        (void)gdbmi_driver_detach (t->driver);
    }
    if (!op || op->detach)
        notify (s, owner, o);
    if (op) {
        op_append (op, o);
        op_decref (op);
    }
    else
        json_decref (o);
}

static int set_string (json_t *o, const char *key, const char *s)
{
    return json_object_set_new (o, key, json_string (s));
}

/* Add the console and log output being reported by the driver to o.
 */
static int set_output (json_t *o, struct gdbmi_driver *d)
{
    const char *output = gdbmi_driver_output (d);

    if (*output && set_string (o, "output", output) < 0)
        return -1;
    return 0;
}

/* Report output that gdb wrote while no command was pending to the owner.
 */
static void target_output_cb (struct gdbmi_driver *d, void *arg)
{
    struct gdbmi_target *t = arg;
    json_t *o;

    if ((o = target_status (t)) && set_output (o, d) == 0)
        notify (t->session, t->owner, o);
    json_decref (o);
}

static struct gdbmi_target *target_create (struct gdbmi_session *s,
                                           const void *owner,
                                           int rank,
                                           pid_t pid)
{
    struct gdbmi_target *t;
    struct gdbmi_driver_ops ops = {
        .on_state = target_state_cb,
        .on_output = target_output_cb,
    };

    if (!(t = calloc (1, sizeof (*t))))
        return NULL;
    t->rank = rank;
    t->owner = owner;
    t->session = s;
    if (!(t->driver = gdbmi_driver_create (s->r, pid, &ops, t))) {
        target_destroy (t);
        return NULL;
    }
    t->next = s->targets;
    s->targets = t;
    return t;
}

struct gdbmi_session *gdbmi_session_create (flux_reactor_t *r)
{
    struct gdbmi_session *s;

    if (!r) {
        errno = EINVAL;
        return NULL;
    }
    if (!(s = calloc (1, sizeof (*s))))
        return NULL;
    s->r = r;
    return s;
}

void gdbmi_session_destroy (struct gdbmi_session *s)
{
    if (s) {
        int saved_errno = errno;
        struct gdbmi_target *t;

        struct gdbmi_waiter *w;

        while ((t = s->targets)) {
            s->targets = t->next;
            target_destroy (t);
        }
        while ((w = s->waiters)) {
            s->waiters = w->next;
            free (w);
        }
        while (s->ops)
            op_destroy (s->ops);
        free (s);
        errno = saved_errno;
    }
}

/* Attach 'rank' for 'op', which holds a reference for it.  If its target
 * is detaching, wait for the target to be gone.  If 'detach' is true,
 * detach the target once it is attached.
 */
static void attach_rank (struct gdbmi_session *s,
                         struct gdbmi_op *op,
                         const void *owner,
                         int rank,
                         pid_t pid,
                         bool detach)
{
    struct gdbmi_target *t;
    struct gdbmi_waiter *w;
    struct gdbmi_waiter **wp;

    if ((t = target_find (s, rank))) {
        if (detaching (t)) {
            if (!(w = calloc (1, sizeof (*w)))) {
                op_append (op, rank_error (rank, strerror (errno)));
                op_decref (op);
                return;
            }
            w->op = op;
            w->owner = owner;
            w->rank = rank;
            w->pid = pid;
            w->detach = detach;
            for (wp = &s->waiters; *wp != NULL; wp = &(*wp)->next)
                ;
            *wp = w;
            return;
        }
        if (busy (t))
            op_append (op, rank_error (rank, "operation in progress"));
        else if (t->owner != owner)
            op_append (op, rank_error (rank, "owned by another"));
        else
            op_append (op, target_status (t));
        op_decref (op);
        return;
    }
    if (!(t = target_create (s, owner, rank, pid))) {
        op_append (op, rank_error (rank, strerror (errno)));
        op_decref (op);
        return;
    }
    t->op = op;
    t->detach = detach;
}

/* The target of 'rank' is gone.  Start the attaches that waited on it.
 */
static void waiters_start (struct gdbmi_session *s, int rank)
{
    struct gdbmi_waiter **wp = &s->waiters;
    struct gdbmi_waiter *w;
    struct gdbmi_waiter *ready = NULL;
    struct gdbmi_waiter **rp = &ready;

    while ((w = *wp)) {
        if (w->rank == rank) {
            *wp = w->next;
            w->next = NULL;
            *rp = w;
            rp = &w->next;
        }
        else
            wp = &w->next;
    }
    while ((w = ready)) {
        ready = w->next;
        attach_rank (s, w->op, w->owner, w->rank, w->pid, w->detach);
        free (w);
    }
}

int gdbmi_session_attach (struct gdbmi_session *s,
                          const void *owner,
                          const int *ranks,
                          const pid_t *pids,
                          size_t n,
                          gdbmi_session_f cb,
                          void *arg)
{
    struct gdbmi_op *op;
    size_t i;

    if (!s || !owner || (n > 0 && (!ranks || !pids))) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    for (i = 0; i < n; i++) {
        op->count++;
        attach_rank (s, op, owner, ranks[i], pids[i], false);
    }
    op_decref (op);
    return 0;
}

static void command_result_cb (struct gdbmi_driver *d,
                               const struct gdbmi_record *rec,
                               void *arg)
{
    struct gdbmi_command *cmd = arg;
    struct gdbmi_op *op = cmd->op;
    const char *state = gdbmi_driver_state_string (gdbmi_driver_state (d));
    json_t *o;

    if (!rec)
        o = json_pack ("{s:i s:s s:s}",
                       "rank", cmd->rank,
                       "state", state,
                       "error", strerror (errno));
    else {
        o = json_pack ("{s:i s:s s:s s:O}",
                       "rank", cmd->rank,
                       "state", state,
                       "class", gdbmi_record_class (rec),
                       "result", gdbmi_record_results (rec));
        if (o && set_output (o, d) < 0) {
            json_decref (o);
            o = NULL;
        }
    }
    op_append (op, o);
    op_decref (op);
}

static void command_issue (struct gdbmi_op *op,
                           struct gdbmi_target *t,
                           const char *mi)
{
    struct gdbmi_command *cmd;

    if (busy (t)) {
        op_append (op, rank_error (t->rank, "operation in progress"));
        return;
    }
    if (!(cmd = calloc (1, sizeof (*cmd)))) {
        op_append (op, rank_error (t->rank, strerror (errno)));
        return;
    }
    cmd->op = op;
    cmd->rank = t->rank;
    if (gdbmi_driver_command (t->driver, mi, 0., command_result_cb, cmd)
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

int gdbmi_session_command (struct gdbmi_session *s,
                           gdbmi_session_match_f match,
                           void *match_arg,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           gdbmi_session_f cb,
                           void *arg)
{
    struct gdbmi_op *op;
    struct gdbmi_target *t;
    size_t i;

    if (!s || !match || !mi || (n > 0 && !ranks)) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    if (ranks) {
        for (i = 0; i < n; i++) {
            if ((t = target_find (s, ranks[i]))
                && match (t->owner, match_arg))
                command_issue (op, t, mi);
            else
                op_append (op, rank_error (ranks[i], "not attached"));
        }
    }
    else {
        for (t = s->targets; t != NULL; t = t->next) {
            if (match (t->owner, match_arg))
                command_issue (op, t, mi);
        }
    }
    op_decref (op);
    return 0;
}

/* A target that is detaching is ignored.  A target with an attach in
 * progress is detached when the attach completes, without the op.
 * See RFC 55 Concurrency.
 */
static void detach_target (struct gdbmi_op *op, struct gdbmi_target *t)
{
    if (detaching (t) || (t->op && t->op->detach))
        return;
    if (t->op) {
        t->detach = true;
        return;
    }
    t->op = op;
    op->count++;
    (void)gdbmi_driver_detach (t->driver);
}

/* Detach the attaches of matching owners that wait on 'rank', or on any
 * rank if rank < 0, when they complete.
 */
static void detach_waiters (struct gdbmi_session *s,
                            gdbmi_session_match_f match,
                            void *match_arg,
                            int rank)
{
    struct gdbmi_waiter *w;

    for (w = s->waiters; w != NULL; w = w->next) {
        if ((rank < 0 || w->rank == rank) && match (w->owner, match_arg))
            w->detach = true;
    }
}

int gdbmi_session_detach (struct gdbmi_session *s,
                          gdbmi_session_match_f match,
                          void *match_arg,
                          const int *ranks,
                          size_t n,
                          gdbmi_session_f cb,
                          void *arg)
{
    struct gdbmi_op *op;
    struct gdbmi_target *t;
    struct gdbmi_target *next;
    size_t i;

    if (!s || !match || (n > 0 && !ranks)) {
        errno = EINVAL;
        return -1;
    }
    if (!(op = op_create (s, cb, arg)))
        return -1;
    op->detach = true;
    if (ranks) {
        for (i = 0; i < n; i++) {
            if ((t = target_find (s, ranks[i])) && match (t->owner, match_arg))
                detach_target (op, t);
            detach_waiters (s, match, match_arg, ranks[i]);
        }
    }
    else {
        for (t = s->targets; t != NULL; t = next) {
            next = t->next;
            if (match (t->owner, match_arg))
                detach_target (op, t);
        }
        detach_waiters (s, match, match_arg, -1);
    }
    op_decref (op);
    return 0;
}

/* See RFC 55 Job Termination and gdbmi.disconnect.
 */
int gdbmi_session_release (struct gdbmi_session *s, const char *reason)
{
    struct gdbmi_target *t;
    struct gdbmi_target *next;
    struct gdbmi_waiter *w;
    int count = 0;

    if (s) {
        // a waiting attach fails with the reason
        while ((w = s->waiters)) {
            s->waiters = w->next;
            op_append (w->op, rank_error (w->rank, reason ? reason
                                                          : "released"));
            op_decref (w->op);
            free (w);
        }
        for (t = s->targets; t != NULL; t = next) {
            next = t->next;
            if (gdbmi_driver_state (t->driver) != GDBMI_DRIVER_DETACHING) {
                if (reason && !t->release_reason)
                    t->release_reason = strdup (reason);
                (void)gdbmi_driver_detach (t->driver);
                count++;
            }
        }
    }
    return count;
}

void gdbmi_session_set_notify (struct gdbmi_session *s,
                               gdbmi_session_notify_f cb,
                               void *arg)
{
    if (s) {
        s->notify_cb = cb;
        s->notify_arg = arg;
    }
}

const char *gdbmi_session_state (struct gdbmi_session *s, int rank)
{
    struct gdbmi_target *t;

    if (!s || !(t = target_find (s, rank)))
        return NULL;
    return gdbmi_driver_state_string (gdbmi_driver_state (t->driver));
}

int gdbmi_session_count (struct gdbmi_session *s, const void *owner)
{
    struct gdbmi_target *t;
    int count = 0;

    if (s) {
        for (t = s->targets; t != NULL; t = t->next) {
            if (!owner || t->owner == owner)
                count++;
        }
    }
    return count;
}

/* Return the ranks of result 'o', from "rank" or "ranks", as an idset.
 */
static struct idset *result_ranks (json_t *o)
{
    json_t *rank = json_object_get (o, "rank");
    const char *ranks = json_string_value (json_object_get (o, "ranks"));
    struct idset *ids;

    if (json_is_integer (rank)) {
        if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW))
            || idset_set (ids, json_integer_value (rank)) < 0) {
            idset_destroy (ids);
            return NULL;
        }
        return ids;
    }
    if (ranks)
        return idset_decode (ranks);
    errno = EPROTO;
    return NULL;
}

/* Return 'o' without its rank keys, encoded with sorted keys, as the key
 * that equal results share.
 */
static char *result_key (json_t *o)
{
    json_t *copy;
    char *key;

    if (!(copy = json_copy (o)))
        return NULL;
    (void)json_object_del (copy, "rank");
    (void)json_object_del (copy, "ranks");
    key = json_dumps (copy, JSON_COMPACT | JSON_SORT_KEYS);
    json_decref (copy);
    return key;
}

/* See RFC 55 gdbmi.command for combine.
 */
json_t *gdbmi_session_combine (json_t *results)
{
    json_t *out = NULL;
    json_t *index = NULL;
    struct idset **ids = NULL;
    size_t count = 0;
    size_t n;
    json_t *o;

    if (!json_is_array (results)) {
        errno = EINVAL;
        return NULL;
    }
    if (!(out = json_array ())
        || !(index = json_object ())
        || !(ids = calloc (json_array_size (results) + 1, sizeof (ids[0]))))
        goto nomem;
    json_array_foreach (results, n, o) {
        struct idset *r;
        char *key;
        json_t *i;

        if (!(r = result_ranks (o)))
            goto error;
        if (!(key = result_key (o))) {
            idset_destroy (r);
            goto nomem;
        }
        if ((i = json_object_get (index, key))) {
            int rc = idset_add (ids[json_integer_value (i)], r);
            idset_destroy (r);
            free (key);
            if (rc < 0)
                goto nomem;
        }
        else {
            json_t *copy = json_copy (o);
            int rc = json_object_set_new (index, key, json_integer (count));
            free (key);
            ids[count++] = r;
            if (!copy || rc < 0) {
                json_decref (copy);
                goto nomem;
            }
            if (json_array_append_new (out, copy) < 0)
                goto nomem;
            (void)json_object_del (copy, "rank");
        }
    }
    for (size_t j = 0; j < count; j++) {
        char *s;
        json_t *entry = json_array_get (out, j);

        if (!(s = idset_encode (ids[j], IDSET_FLAG_RANGE))
            || json_object_set_new (entry, "ranks", json_string (s)) < 0) {
            free (s);
            goto nomem;
        }
        free (s);
    }
    for (size_t j = 0; j < count; j++)
        idset_destroy (ids[j]);
    free (ids);
    json_decref (index);
    return out;
nomem:
    errno = ENOMEM;
error:
    if (ids) {
        for (size_t j = 0; j < count; j++)
            idset_destroy (ids[j]);
        free (ids);
    }
    json_decref (index);
    json_decref (out);
    return NULL;
}

struct gdbmi_combiner {
    json_t *entries;        // combined results, without rank keys
    json_t *index;          // result_key() -> index in entries
    struct idset **ids;     // ranks of each entry
    size_t count;
    size_t size;
};

struct gdbmi_combiner *gdbmi_combiner_create (void)
{
    struct gdbmi_combiner *c;

    if (!(c = calloc (1, sizeof (*c)))
        || !(c->entries = json_array ())
        || !(c->index = json_object ())) {
        gdbmi_combiner_destroy (c);
        errno = ENOMEM;
        return NULL;
    }
    return c;
}

static void combiner_clear (struct gdbmi_combiner *c)
{
    for (size_t i = 0; i < c->count; i++)
        idset_destroy (c->ids[i]);
    c->count = 0;
    json_array_clear (c->entries);
    json_object_clear (c->index);
}

void gdbmi_combiner_destroy (struct gdbmi_combiner *c)
{
    if (c) {
        int saved_errno = errno;
        if (c->entries)
            combiner_clear (c);
        free (c->ids);
        json_decref (c->entries);
        json_decref (c->index);
        free (c);
        errno = saved_errno;
    }
}

/* An entry may join an existing entry only if that entry follows every
 * entry that already has its rank.
 */
int gdbmi_combiner_add (struct gdbmi_combiner *c, json_t *o)
{
    json_int_t rank;
    char *key = NULL;
    json_t *i;
    size_t target;
    size_t last;

    if (!c || !o || json_unpack (o, "{s:I}", "rank", &rank) < 0 || rank < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!(key = result_key (o)))
        goto nomem;
    i = json_object_get (c->index, key);
    target = i ? json_integer_value (i) : c->count;
    for (last = c->count; last > 0; last--) {
        if (idset_test (c->ids[last - 1], rank))
            break;
    }
    if (last > 0 && target < last) {
        free (key);
        errno = EAGAIN;
        return -1;
    }
    if (!i) {
        json_t *copy;

        if (c->count == c->size) {
            size_t size = c->size ? c->size * 2 : 8;
            struct idset **ids;

            if (!(ids = realloc (c->ids, size * sizeof (ids[0]))))
                goto nomem;
            c->ids = ids;
            c->size = size;
        }
        if (!(c->ids[c->count] = idset_create (0, IDSET_FLAG_AUTOGROW)))
            goto nomem;
        if (!(copy = json_copy (o))
            || json_object_set_new (c->index,
                                    key,
                                    json_integer (c->count)) < 0) {
            json_decref (copy);
            idset_destroy (c->ids[c->count]);
            goto nomem;
        }
        if (json_array_append_new (c->entries, copy) < 0) {
            (void)json_object_del (c->index, key);
            idset_destroy (c->ids[c->count]);
            goto nomem;
        }
        (void)json_object_del (copy, "rank");
        c->count++;
    }
    free (key);
    if (idset_set (c->ids[target], rank) < 0) {
        errno = ENOMEM;
        return -1;
    }
    return 0;
nomem:
    free (key);
    errno = ENOMEM;
    return -1;
}

json_t *gdbmi_combiner_take (struct gdbmi_combiner *c)
{
    json_t *out;

    if (!c) {
        errno = EINVAL;
        return NULL;
    }
    for (size_t i = 0; i < c->count; i++) {
        json_t *entry = json_array_get (c->entries, i);
        char *s;

        if (!(s = idset_encode (c->ids[i], IDSET_FLAG_RANGE))
            || json_object_set_new (entry, "ranks", json_string (s)) < 0) {
            free (s);
            errno = ENOMEM;
            return NULL;
        }
        free (s);
    }
    if (!(out = json_copy (c->entries))) {
        errno = ENOMEM;
        return NULL;
    }
    combiner_clear (c);
    return out;
}

size_t gdbmi_combiner_count (struct gdbmi_combiner *c)
{
    return c ? c->count : 0;
}

// vi:ts=4 sw=4 expandtab
