/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* debug_reduce.c - equivalence-class reduction (design §5.1)
 *
 * Collapse per-rank result entries into classes keyed by an idset.  Two
 * entries are in the same class when their canonical JSON, with the rank
 * identity ("rank"/"ranks") removed, is byte-identical.  Each output entry is
 * {"ranks": <idset>, <key fields...>}; the output is itself re-reducible, so
 * the same function runs at a tree leaf and at each internal node.  See
 * debug_reduce.h for the contract.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <jansson.h>

#include <flux/core.h>
#include <flux/idset.h>

#include "ccan/str/str.h"
#include "debug_reduce.h"

/* One accumulated equivalence class. */
struct debug_class {
    char *key;                  /* canonical JSON of fields (match key)   */
    struct idset *ids;          /* union of ranks in this class           */
    json_t *fields;             /* entry with the rank identity removed   */
};

/* The rank identity of an entry, as an idset: decode "ranks", or a singleton
 * from "rank".  Returns a new idset, or NULL with errno set (EINVAL if neither
 * field is present, ENOMEM). */
static struct idset *entry_identity (json_t *entry)
{
    json_t *ranks;
    json_t *rank;

    if ((ranks = json_object_get (entry, "ranks")) && json_is_string (ranks))
        return idset_decode (json_string_value (ranks));
    if ((rank = json_object_get (entry, "rank")) && json_is_integer (rank)) {
        struct idset *ids;
        if (!(ids = idset_create (0, IDSET_FLAG_AUTOGROW)))
            return NULL;
        if (idset_set (ids, json_integer_value (rank)) < 0) {
            idset_destroy (ids);
            return NULL;
        }
        return ids;
    }
    errno = EINVAL;
    return NULL;
}

/* A deep copy of entry with the rank identity fields stripped. */
static json_t *entry_fields (json_t *entry)
{
    json_t *fields;

    if (!(fields = json_deep_copy (entry)))
        return NULL;
    (void)json_object_del (fields, "rank");     /* ignore "not present" */
    (void)json_object_del (fields, "ranks");
    return fields;
}

static void classes_destroy (struct debug_class *classes, size_t n)
{
    size_t i;

    for (i = 0; i < n; i++) {
        free (classes[i].key);
        idset_destroy (classes[i].ids);
        json_decref (classes[i].fields);
    }
    free (classes);
}

/* qsort comparator: order classes by their lowest rank. */
static int class_cmp (const void *a, const void *b)
{
    const struct debug_class *x = a;
    const struct debug_class *y = b;
    unsigned int fx = idset_first (x->ids);
    unsigned int fy = idset_first (y->ids);

    return fx < fy ? -1 : fx > fy ? 1 : 0;
}

/* Fold one entry into the class list: merge into a matching class, or append a
 * new one (taking ownership of ids/fields/key).  Returns 0, or -1 with errno
 * set (the caller-owned ids/fields are destroyed on failure). */
static int classes_add (struct debug_class **classesp,
                        size_t *np,
                        struct idset *ids,
                        json_t *fields)
{
    struct debug_class *classes = *classesp;
    size_t n = *np;
    struct debug_class *tmp;
    char *key;
    size_t i;

    if (!(key = json_dumps (fields, JSON_COMPACT | JSON_SORT_KEYS))) {
        errno = ENOMEM;
        goto error;
    }
    for (i = 0; i < n; i++) {
        if (streq (classes[i].key, key)) {
            int rc = idset_add (classes[i].ids, ids);
            free (key);
            idset_destroy (ids);
            json_decref (fields);
            return rc;
        }
    }
    if (!(tmp = realloc (classes, (n + 1) * sizeof (*classes)))) {
        free (key);
        goto error;
    }
    classes = tmp;
    classes[n].key = key;
    classes[n].ids = ids;
    classes[n].fields = fields;
    *classesp = classes;
    *np = n + 1;
    return 0;
error:
    idset_destroy (ids);
    json_decref (fields);
    return -1;
}

json_t *debug_reduce (json_t *entries)
{
    struct debug_class *classes = NULL;
    size_t nclasses = 0;
    size_t i;
    json_t *entry;
    json_t *out = NULL;

    if (!entries || !json_is_array (entries)) {
        errno = EINVAL;
        return NULL;
    }
    json_array_foreach (entries, i, entry) {
        struct idset *ids;
        json_t *fields;

        if (!(ids = entry_identity (entry)))
            goto done;
        if (!(fields = entry_fields (entry))) {
            idset_destroy (ids);
            errno = ENOMEM;
            goto done;
        }
        if (classes_add (&classes, &nclasses, ids, fields) < 0)
            goto done;
    }
    qsort (classes, nclasses, sizeof (*classes), class_cmp);
    if (!(out = json_array ())) {
        errno = ENOMEM;
        goto done;
    }
    for (i = 0; i < nclasses; i++) {
        json_t *obj;
        char *s;

        if (!(obj = json_deep_copy (classes[i].fields))
            || !(s = idset_encode (classes[i].ids, IDSET_FLAG_RANGE))) {
            json_decref (obj);
            json_decref (out);
            out = NULL;
            errno = ENOMEM;
            goto done;
        }
        if (json_object_set_new (obj, "ranks", json_string (s)) < 0
            || json_array_append_new (out, obj) < 0) {
            free (s);
            json_decref (obj);
            json_decref (out);
            out = NULL;
            errno = ENOMEM;
            goto done;
        }
        free (s);
    }
done:
    classes_destroy (classes, nclasses);
    return out;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
