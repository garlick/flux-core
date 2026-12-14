/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* backtrace.c - get and merge the stacks of the threads of session targets
 *
 * See RFC 55 gdbmi.backtrace.  Each target is sent -thread-info, then
 * -stack-list-frames for each selected thread.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <fnmatch.h>
#include <jansson.h>
#include <flux/idset.h>

#include "ccan/str/str.h"

#include "session.h"
#include "stack.h"
#include "backtrace.h"

struct thread_select {
    struct idset *ids;
    json_t *patterns;
};

static void thread_select_destroy (struct thread_select *ts)
{
    if (ts) {
        idset_destroy (ts->ids);
        json_decref (ts->patterns);
        free (ts);
    }
}

/* Parse a comma-separated list of thread ids, id ranges, and name patterns.
 * An item that is an idset selects ids, and any other item is a pattern.
 */
static struct thread_select *thread_select_create (const char *s)
{
    struct thread_select *ts;
    char *cpy;
    char *item;
    char *saveptr = NULL;

    if (!(ts = calloc (1, sizeof (*ts)))
        || !(ts->ids = idset_create (0, IDSET_FLAG_AUTOGROW))
        || !(ts->patterns = json_array ())
        || !(cpy = strdup (s))) {
        thread_select_destroy (ts);
        return NULL;
    }
    item = strtok_r (cpy, ",", &saveptr);
    while (item) {
        struct idset *ids;
        if ((ids = idset_decode (item))) {
            unsigned int id = idset_first (ids);
            while (id != IDSET_INVALID_ID) {
                if (idset_set (ts->ids, id) < 0)
                    break;
                id = idset_next (ids, id);
            }
            idset_destroy (ids);
            if (id != IDSET_INVALID_ID)
                break;
        }
        else if (json_array_append_new (ts->patterns, json_string (item)) < 0)
            break;
        item = strtok_r (NULL, ",", &saveptr);
    }
    free (cpy);
    if (item) {
        thread_select_destroy (ts);
        return NULL;
    }
    return ts;
}

static bool thread_selected (struct thread_select *ts,
                             unsigned int id,
                             const char *name)
{
    size_t index;
    json_t *pattern;

    if (!ts || idset_test (ts->ids, id))
        return true;
    json_array_foreach (ts->patterns, index, pattern) {
        if (name && fnmatch (json_string_value (pattern), name, 0) == 0)
            return true;
    }
    return false;
}

struct backtrace {
    struct gdbmi_session *s;
    gdbmi_session_match_f match;
    void *match_arg;
    struct thread_select *ts;
    int count;
    json_t *entries;
    int errnum;
    gdbmi_backtrace_f cb;
    void *arg;
};

struct bt_task {
    struct backtrace *bt;
    int rank;
};

struct backtrace_stack {
    struct backtrace *bt;
    unsigned int id;
    char *name;
};

static void bt_destroy (struct backtrace *bt)
{
    if (bt) {
        int saved_errno = errno;
        json_decref (bt->entries);
        thread_select_destroy (bt->ts);
        free (bt);
        errno = saved_errno;
    }
}

static json_t *result_create (json_t *entries)
{
    json_t *o;

    if (!(o = json_pack ("{s:O}", "stacks", entries)))
        errno = ENOMEM;
    return o;
}

static void bt_decref (struct backtrace *bt)
{
    json_t *entries = NULL;
    json_t *o = NULL;

    if (--bt->count > 0)
        return;
    if (bt->errnum == 0
        && (entries = gdbmi_stack_combine (bt->entries)))
        o = result_create (entries);
    if (!o && bt->errnum)
        errno = bt->errnum;
    bt->cb (o, bt->arg);
    json_decref (o);
    json_decref (entries);
    bt_destroy (bt);
}

static void bt_append (struct backtrace *bt, json_t *o)
{
    if (!o || json_array_append_new (bt->entries, o) < 0)
        bt->errnum = ENOMEM;
}

static bool result_ok (json_t *result)
{
    json_t *entry = json_array_get (result, 0);
    const char *class = NULL;

    (void)json_unpack (entry, "{s?s}", "class", &class);
    return !json_object_get (entry, "error") && class && streq (class, "done");
}

/* Append the error entry of a failed result.
 */
static void bt_append_error (struct backtrace *bt, json_t *result)
{
    json_t *e;

    if (!(e = gdbmi_stack_from_results (result))
        || json_array_extend (bt->entries, e) < 0)
        bt->errnum = ENOMEM;
    json_decref (e);
}

static void stack_cb (struct gdbmi_session *s, json_t *result, void *arg)
{
    struct backtrace_stack *st = arg;
    struct backtrace *bt = st->bt;
    json_t *e;
    json_t *entry;
    char id[32];

    snprintf (id, sizeof (id), "%u", st->id);
    if (!(e = gdbmi_stack_from_results (result))
        || !(entry = json_array_get (e, 0))
        || json_object_set_new (entry, "threads", json_string (id)) < 0
        || (st->name && json_object_get (entry, "stack")
            && json_object_set_new (entry, "name", json_string (st->name)) < 0))
        bt->errnum = ENOMEM;
    else
        bt_append (bt, json_incref (entry));
    json_decref (e);
    free (st->name);
    free (st);
    bt_decref (bt);
}

static int stack_issue (struct bt_task *task, unsigned int id, const char *name)
{
    struct backtrace *bt = task->bt;
    struct backtrace_stack *st;
    char mi[64];

    if (!(st = calloc (1, sizeof (*st)))
        || (name && !(st->name = strdup (name)))) {
        free (st);
        return -1;
    }
    st->bt = bt;
    st->id = id;
    snprintf (mi, sizeof (mi), "-stack-list-frames --thread %u", id);
    bt->count++;
    if (gdbmi_session_command (bt->s,
                               bt->match,
                               bt->match_arg,
                               &task->rank,
                               1,
                               mi,
                               stack_cb,
                               st) < 0) {
        bt->count--;
        free (st->name);
        free (st);
        return -1;
    }
    return 0;
}

/* Return true if 'name' is the name of exactly one thread.
 */
static bool name_unique (json_t *threads, const char *name)
{
    size_t index;
    json_t *thread;
    int count = 0;

    json_array_foreach (threads, index, thread) {
        const char *n = NULL;
        (void)json_unpack (thread, "{s?s}", "name", &n);
        if (n && streq (n, name))
            count++;
    }
    return count == 1;
}

static void thread_info_cb (struct gdbmi_session *s,
                            json_t *result,
                            void *arg)
{
    struct bt_task *task = arg;
    struct backtrace *bt = task->bt;
    json_t *threads;
    size_t index;
    json_t *thread;

    if (!result_ok (result)
        || json_unpack (json_array_get (result, 0),
                        "{s:{s:o}}",
                        "result", "threads", &threads) < 0
        || !json_is_array (threads)) {
        bt_append_error (bt, result);
        goto done;
    }
    json_array_foreach (threads, index, thread) {
        const char *s;
        const char *name = NULL;
        char *endptr;
        unsigned long id;

        if (json_unpack (thread, "{s:s s?s}", "id", &s, "name", &name) < 0)
            continue;
        errno = 0;
        id = strtoul (s, &endptr, 10);
        if (errno != 0 || *endptr != '\0' || id >= IDSET_INVALID_ID)
            continue;
        if (!thread_selected (bt->ts, id, name))
            continue;
        if (stack_issue (task,
                         id,
                         name && name_unique (threads, name) ? name : NULL)
            < 0)
            bt->errnum = errno;
    }
done:
    free (task);
    bt_decref (bt);
}

int gdbmi_backtrace (struct gdbmi_session *s,
                     gdbmi_session_match_f match,
                     void *match_arg,
                     const int *ranks,
                     size_t n,
                     const char *threads,
                     gdbmi_backtrace_f cb,
                     void *arg)
{
    struct backtrace *bt;

    if (!s || !match || (n > 0 && !ranks) || !cb) {
        errno = EINVAL;
        return -1;
    }
    if (!(bt = calloc (1, sizeof (*bt))))
        return -1;
    bt->s = s;
    bt->match = match;
    bt->match_arg = match_arg;
    bt->cb = cb;
    bt->arg = arg;
    bt->count = 1;
    if ((threads && !(bt->ts = thread_select_create (threads)))
        || !(bt->entries = json_array ())) {
        bt_destroy (bt);
        errno = ENOMEM;
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        struct bt_task *task;

        if (!(task = calloc (1, sizeof (*task)))) {
            bt->errnum = ENOMEM;
            break;
        }
        task->bt = bt;
        task->rank = ranks[i];
        bt->count++;
        if (gdbmi_session_command (s,
                                   match,
                                   match_arg,
                                   &task->rank,
                                   1,
                                   "-thread-info",
                                   thread_info_cb,
                                   task) < 0) {
            bt->count--;
            free (task);
            bt->errnum = errno;
            break;
        }
    }
    bt_decref (bt);
    return 0;
}

json_t *gdbmi_backtrace_result_create (void)
{
    json_t *entries;
    json_t *o = NULL;

    if ((entries = json_array ())) {
        o = result_create (entries);
        json_decref (entries);
    }
    if (!o)
        errno = ENOMEM;
    return o;
}

int gdbmi_backtrace_merge (json_t *dst, json_t *src)
{
    json_t *a = json_object_get (dst, "stacks");
    json_t *b = json_object_get (src, "stacks");
    json_t *all;
    json_t *combined = NULL;
    int rc = -1;

    if (!json_is_array (a) || !json_is_array (b)) {
        errno = EPROTO;
        return -1;
    }
    if (!(all = json_copy (a))
        || json_array_extend (all, b) < 0
        || !(combined = gdbmi_stack_combine (all))
        || json_object_set (dst, "stacks", combined) < 0)
        goto out;
    rc = 0;
out:
    json_decref (combined);
    json_decref (all);
    return rc;
}

/* Return true if every entry with a stack has a thread name.
 */
static bool all_named (json_t *stacks)
{
    size_t index;
    json_t *entry;

    json_array_foreach (stacks, index, entry) {
        if (json_object_get (entry, "stack")
            && !json_object_get (entry, "name"))
            return false;
    }
    return true;
}

json_t *gdbmi_backtrace_stacks (json_t *result)
{
    json_t *stacks = json_object_get (result, "stacks");
    bool by_name;
    json_t *out;
    size_t index;
    json_t *entry;

    if (!json_is_array (stacks)) {
        errno = EPROTO;
        return NULL;
    }
    by_name = all_named (stacks);
    if (!(out = json_deep_copy (stacks))) {
        errno = ENOMEM;
        return NULL;
    }
    json_array_foreach (out, index, entry) {
        json_t *name = json_object_get (entry, "name");

        if (name && by_name) {
            if (json_object_set_new (entry, "names", json_pack ("[O]", name))
                < 0) {
                json_decref (out);
                errno = ENOMEM;
                return NULL;
            }
            (void)json_object_del (entry, "name");
        }
    }
    return out;
}

bool gdbmi_backtrace_selected (json_t *result)
{
    size_t index;
    json_t *entry;

    json_array_foreach (json_object_get (result, "stacks"), index, entry) {
        if (json_object_get (entry, "stack"))
            return true;
    }
    return false;
}

bool gdbmi_backtrace_has_error (json_t *result)
{
    size_t index;
    json_t *entry;

    json_array_foreach (json_object_get (result, "stacks"), index, entry) {
        if (json_object_get (entry, "error"))
            return true;
    }
    return false;
}

// vi:ts=4 sw=4 expandtab
