/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* stack.c - group and print task stacks from GDB/MI results
 *
 * See RFC 55 gdbmi.backtrace for the stack entry format.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <jansson.h>
#include <flux/idset.h>

#include "ccan/str/str.h"
#include "src/common/libutil/ansi_color.h"

#include "src/common/libgdbmi/stack.h"

static const char *frame_keys[] = { "level", "func", "file", "line", "from" };

static json_t *frame_copy (json_t *frame)
{
    json_t *o;

    if (!(o = json_object ()))
        return NULL;
    for (size_t i = 0; i < sizeof (frame_keys) / sizeof (frame_keys[0]); i++) {
        json_t *val = json_object_get (frame, frame_keys[i]);
        if (val && json_object_set (o, frame_keys[i], val) < 0) {
            json_decref (o);
            return NULL;
        }
    }
    return o;
}

static const char *result_error (json_t *entry)
{
    const char *error = NULL;
    const char *class = NULL;
    const char *msg = NULL;

    (void)json_unpack (entry,
                       "{s?s s?s s?{s?s}}",
                       "error", &error,
                       "class", &class,
                       "result", "msg", &msg);
    if (error)
        return error;
    if (class && !streq (class, "done"))
        return msg ? msg : class;
    return NULL;
}

/* Convert one -stack-list-frames result to a stack entry.
 * The MI list stack=[frame={...},...] becomes [{"frame":{...}},...].
 */
static json_t *stack_entry (json_t *entry)
{
    int rank;
    const char *error;
    json_t *frames;
    json_t *stack;
    json_t *o;
    size_t index;
    json_t *item;
    char ranks[32];

    if (json_unpack (entry, "{s:i}", "rank", &rank) < 0)
        return NULL;
    snprintf (ranks, sizeof (ranks), "%d", rank);
    if ((error = result_error (entry)))
        return json_pack ("{s:s s:s}", "ranks", ranks, "error", error);
    if (json_unpack (entry, "{s:{s:o}}", "result", "stack", &frames) < 0
        || !json_is_array (frames))
        return json_pack ("{s:s s:s}", "ranks", ranks, "error", "no stack");
    if (!(stack = json_array ()))
        return NULL;
    json_array_foreach (frames, index, item) {
        json_t *frame = json_object_get (item, "frame");
        json_t *copy;
        if (!frame || !(copy = frame_copy (frame))
            || json_array_append_new (stack, copy) < 0) {
            json_decref (stack);
            return NULL;
        }
    }
    if (!(o = json_pack ("{s:s s:o}", "ranks", ranks, "stack", stack)))
        return NULL;
    return o;
}

json_t *gdbmi_stack_from_results (json_t *results)
{
    json_t *entries;
    size_t index;
    json_t *entry;

    if (!(entries = json_array ()))
        return NULL;
    json_array_foreach (results, index, entry) {
        json_t *o;
        if (!(o = stack_entry (entry))
            || json_array_append_new (entries, o) < 0) {
            json_decref (entries);
            errno = ENOMEM;
            return NULL;
        }
    }
    return entries;
}

/* The key that identifies a group: the entry with line numbers and the
 * fields in 'fields' removed.  Thread ids are removed too if the entry has
 * thread names.
 */
static char *group_key (json_t *entry, const char **fields)
{
    json_t *o;
    json_t *stack;
    char *key;

    if (!(o = json_deep_copy (entry)))
        return NULL;
    for (int i = 0; fields[i]; i++)
        (void)json_object_del (o, fields[i]);
    if (json_object_get (o, "names"))
        (void)json_object_del (o, "threads");
    if ((stack = json_object_get (o, "stack"))) {
        size_t index;
        json_t *frame;
        json_array_foreach (stack, index, frame)
            (void)json_object_del (frame, "line");
    }
    key = json_dumps (o, JSON_SORT_KEYS | JSON_COMPACT);
    json_decref (o);
    return key;
}

/* Drop the line of each frame of 'dst' that differs from 'src'.
 */
static void merge_lines (json_t *dst, json_t *src)
{
    json_t *a = json_object_get (dst, "stack");
    json_t *b = json_object_get (src, "stack");
    size_t n = json_array_size (a);

    for (size_t i = 0; i < n; i++) {
        json_t *fa = json_array_get (a, i);
        json_t *la = json_object_get (fa, "line");
        json_t *lb = json_object_get (json_array_get (b, i), "line");
        if (la && !(lb && json_equal (la, lb)))
            (void)json_object_del (fa, "line");
    }
}

/* Merge src.names into dst.names.  If 'unite' is true, append the names
 * dst lacks, otherwise drop dst.names if they differ.  If either entry has
 * no names, drop dst.names.
 */
static int merge_names (json_t *dst, json_t *src, bool unite)
{
    json_t *a = json_object_get (dst, "names");
    json_t *b = json_object_get (src, "names");
    size_t i;
    json_t *name;

    if (!a)
        return 0;
    if (!b || (!unite && !json_equal (a, b))) {
        (void)json_object_del (dst, "names");
        return 0;
    }
    json_array_foreach (b, i, name) {
        size_t j;
        json_t *n;
        bool found = false;

        json_array_foreach (a, j, n) {
            if (json_equal (n, name)) {
                found = true;
                break;
            }
        }
        if (!found && json_array_append (a, name) < 0)
            return -1;
    }
    return 0;
}

/* Set dst.field to the union of the idsets dst.field and src.field.
 */
static int merge_ids (json_t *dst, json_t *src, const char *field)
{
    const char *a = json_string_value (json_object_get (dst, field));
    const char *b = json_string_value (json_object_get (src, field));
    struct idset *ia = NULL;
    struct idset *ib = NULL;
    struct idset *u = NULL;
    char *s = NULL;
    int rc = -1;

    if (!a || !b)
        return 0;
    if (!(ia = idset_decode (a))
        || !(ib = idset_decode (b))
        || !(u = idset_union (ia, ib))
        || !(s = idset_encode (u, IDSET_FLAG_RANGE))
        || json_object_set_new (dst, field, json_string (s)) < 0)
        goto out;
    rc = 0;
out:
    free (s);
    idset_destroy (u);
    idset_destroy (ib);
    idset_destroy (ia);
    return rc;
}

/* Combine entries that are equal except for line numbers and the members
 * of 'fields', which are merged.  Names are merged as described in
 * merge_names().
 */
static json_t *reduce_by (json_t *entries, const char **fields, bool unite)
{
    json_t *out;
    json_t *index_by_key;
    size_t index;
    json_t *entry;

    if (!(out = json_array ()) || !(index_by_key = json_object ())) {
        json_decref (out);
        errno = ENOMEM;
        return NULL;
    }
    json_array_foreach (entries, index, entry) {
        char *key;
        json_t *i;

        if (!(key = group_key (entry, fields)))
            goto error;
        if ((i = json_object_get (index_by_key, key))) {
            json_t *dst = json_array_get (out, json_integer_value (i));
            free (key);
            for (int j = 0; fields[j]; j++) {
                int rc = streq (fields[j], "names")
                             ? merge_names (dst, entry, unite)
                             : merge_ids (dst, entry, fields[j]);
                if (rc < 0)
                    goto error;
            }
            if (json_object_get (dst, "names")
                && merge_ids (dst, entry, "threads") < 0)
                goto error;
            merge_lines (dst, entry);
        }
        else {
            json_t *copy;
            int rc = json_object_set_new (index_by_key,
                                          key,
                                          json_integer (json_array_size (out)));
            free (key);
            if (rc < 0
                || !(copy = json_deep_copy (entry))
                || json_array_append_new (out, copy) < 0)
                goto error;
        }
    }
    json_decref (index_by_key);
    return out;
error:
    json_decref (index_by_key);
    json_decref (out);
    errno = ENOMEM;
    return NULL;
}

json_t *gdbmi_stack_combine (json_t *entries)
{
    const char *rank_fields[] = { "ranks", NULL };

    if (!json_is_array (entries)) {
        errno = EINVAL;
        return NULL;
    }
    return reduce_by (entries, rank_fields, false);
}

json_t *gdbmi_stack_expand (json_t *entries)
{
    json_t *out;
    size_t index;
    json_t *entry;

    if (!json_is_array (entries)) {
        errno = EINVAL;
        return NULL;
    }
    if (!(out = json_array ()))
        goto nomem;
    json_array_foreach (entries, index, entry) {
        const char *s = json_string_value (json_object_get (entry, "ranks"));
        struct idset *ids;
        unsigned int rank;

        if (!s || !(ids = idset_decode (s))) {
            json_decref (out);
            errno = EPROTO;
            return NULL;
        }
        rank = idset_first (ids);
        while (rank != IDSET_INVALID_ID) {
            json_t *copy;
            char r[32];

            snprintf (r, sizeof (r), "%u", rank);
            if (!(copy = json_deep_copy (entry))
                || json_object_set_new (copy, "ranks", json_string (r)) < 0
                || json_array_append_new (out, copy) < 0) {
                idset_destroy (ids);
                goto nomem;
            }
            rank = idset_next (ids, rank);
        }
        idset_destroy (ids);
    }
    gdbmi_stack_sort (out);
    return out;
nomem:
    json_decref (out);
    errno = ENOMEM;
    return NULL;
}

/* Reduce in three passes:
 * 1) group ranks with the same stack in the same thread, by name if it has
 *    names, otherwise by id
 * 2) group ranks with the same stack in the same thread id, labeled by id
 *    if the names differ
 * 3) group threads with the same stack in the same ranks
 * Each entry then stands for every pair of its ranks and threads.
 */
json_t *gdbmi_stack_reduce (json_t *entries)
{
    const char *rank_fields[] = { "ranks", NULL };
    const char *id_fields[] = { "ranks", "names", NULL };
    const char *thread_fields[] = { "threads", "names", NULL };
    json_t *a;
    json_t *b;

    if (!(a = reduce_by (entries, rank_fields, true)))
        return NULL;
    b = reduce_by (a, id_fields, false);
    json_decref (a);
    if (!b)
        return NULL;
    a = reduce_by (b, thread_fields, true);
    json_decref (b);
    if (a)
        gdbmi_stack_sort (a);
    return a;
}

static unsigned int first_id (json_t *entry, const char *field)
{
    const char *s = json_string_value (json_object_get (entry, field));
    struct idset *ids;
    unsigned int id = IDSET_INVALID_ID;

    if (s && (ids = idset_decode (s))) {
        id = idset_first (ids);
        idset_destroy (ids);
    }
    return id;
}

static int entry_cmp (const void *a, const void *b)
{
    json_t *ea = *(json_t **)a;
    json_t *eb = *(json_t **)b;
    unsigned int ra = first_id (ea, "ranks");
    unsigned int rb = first_id (eb, "ranks");

    if (ra == rb) {
        ra = first_id (ea, "threads");
        rb = first_id (eb, "threads");
    }
    return ra < rb ? -1 : ra > rb ? 1 : 0;
}

void gdbmi_stack_sort (json_t *entries)
{
    size_t n = json_array_size (entries);
    json_t **v;

    if (n < 2 || !(v = calloc (n, sizeof (v[0]))))
        return;
    for (size_t i = 0; i < n; i++)
        v[i] = json_incref (json_array_get (entries, i));
    qsort (v, n, sizeof (v[0]), entry_cmp);
    json_array_clear (entries);
    for (size_t i = 0; i < n; i++)
        (void)json_array_append_new (entries, v[i]);
    free (v);
}

/* Return 'code' if 'flags' ask for color, otherwise an empty string.
 */
static const char *color (int flags, const char *code)
{
    return (flags & GDBMI_STACK_PRINT_COLOR) ? code : "";
}

static void frame_print (FILE *fp, json_t *frame, int flags)
{
    const char *level = "?";
    const char *func = "??";
    const char *file = NULL;
    const char *line = NULL;
    const char *from = NULL;

    (void)json_unpack (frame,
                       "{s?s s?s s?s s?s s?s}",
                       "level", &level,
                       "func", &func,
                       "file", &file,
                       "line", &line,
                       "from", &from);
    fprintf (fp,
             "  #%s %s%s%s",
             level,
             color (flags, ANSI_COLOR_YELLOW),
             func,
             color (flags, ANSI_COLOR_RESET));
    if (file && line) {
        fprintf (fp,
                 " at %s%s%s:%s",
                 color (flags, ANSI_COLOR_GREEN),
                 file,
                 color (flags, ANSI_COLOR_RESET),
                 line);
    }
    else if (file || from) {
        fprintf (fp,
                 " %s %s%s%s",
                 file ? "in" : "from",
                 color (flags, ANSI_COLOR_GREEN),
                 file ? file : from,
                 color (flags, ANSI_COLOR_RESET));
    }
    fprintf (fp, "\n");
}

/* Write the thread label of 'entry' to 'fp': the names of its threads if
 * it has "names", otherwise its thread ids, followed by its "name" if any.
 * Write nothing if it has neither.
 */
static void label_print (FILE *fp, json_t *entry)
{
    const char *threads = NULL;
    const char *name = NULL;
    json_t *names = NULL;

    (void)json_unpack (entry,
                       "{s?s s?s s?o}",
                       "threads", &threads,
                       "name", &name,
                       "names", &names);
    if (names) {
        size_t i;
        json_t *n;
        json_array_foreach (names, i, n)
            fprintf (fp, "%s%s", i ? "," : "", json_string_value (n));
    }
    else if (threads) {
        fprintf (fp,
                 "%s %s",
                 strpbrk (threads, ",-") ? "threads" : "thread",
                 threads);
        if (name)
            fprintf (fp, " %s", name);
    }
}

static bool has_label (json_t *entry)
{
    return json_object_get (entry, "names")
           || json_object_get (entry, "threads");
}

void gdbmi_stack_print (FILE *fp, json_t *entries, int flags)
{
    size_t index;
    json_t *entry;

    json_array_foreach (entries, index, entry) {
        const char *ranks = "?";
        const char *error = NULL;
        json_t *stack = NULL;

        (void)json_unpack (entry,
                           "{s?s s?s s?o}",
                           "ranks", &ranks,
                           "error", &error,
                           "stack", &stack);
        fprintf (fp,
                 "%s%s%s",
                 color (flags, ANSI_COLOR_CYAN),
                 ranks,
                 color (flags, ANSI_COLOR_RESET));
        if (has_label (entry)) {
            fprintf (fp, " [%s", color (flags, ANSI_COLOR_MAGENTA));
            label_print (fp, entry);
            fprintf (fp, "%s]", color (flags, ANSI_COLOR_RESET));
        }
        fprintf (fp, ":\n");
        if (error) {
            fprintf (fp,
                     "  %s%s%s\n",
                     color (flags, ANSI_COLOR_RED),
                     error,
                     color (flags, ANSI_COLOR_RESET));
        }
        else {
            size_t i;
            json_t *frame;
            json_array_foreach (stack, i, frame)
                frame_print (fp, frame, flags);
        }
    }
}

struct stack_node {
    char *func;             // NULL for the root
    bool error;             // func is an error message
    struct idset *ranks;
    json_t *threads;        // labels of the threads whose stacks end here
    struct stack_node **children;
    size_t nchildren;
};

static void node_destroy (struct stack_node *n)
{
    if (n) {
        int saved_errno = errno;
        for (size_t i = 0; i < n->nchildren; i++)
            node_destroy (n->children[i]);
        free (n->children);
        idset_destroy (n->ranks);
        json_decref (n->threads);
        free (n->func);
        free (n);
        errno = saved_errno;
    }
}

static struct stack_node *node_create (const char *func, bool error)
{
    struct stack_node *n;

    if (!(n = calloc (1, sizeof (*n)))
        || !(n->ranks = idset_create (0, IDSET_FLAG_AUTOGROW))
        || (func && !(n->func = strdup (func)))) {
        node_destroy (n);
        return NULL;
    }
    n->error = error;
    return n;
}

/* Find the child of 'n' for 'func', creating it if needed.
 */
static struct stack_node *node_child (struct stack_node *n,
                                      const char *func,
                                      bool error)
{
    struct stack_node **children;
    struct stack_node *c;

    for (size_t i = 0; i < n->nchildren; i++) {
        c = n->children[i];
        if (c->error == error && streq (c->func, func))
            return c;
    }
    if (!(children = realloc (n->children,
                              (n->nchildren + 1) * sizeof (children[0]))))
        return NULL;
    n->children = children;
    if (!(c = node_create (func, error)))
        return NULL;
    n->children[n->nchildren++] = c;
    return c;
}

/* Return the name of a frame: its function, or if gdb does not know the
 * function, the library it is in, e.g. "?? (libzmq.so.5)".
 */
static char *frame_name (json_t *frame)
{
    const char *func = NULL;
    const char *from = NULL;
    const char *base;
    char *s;

    (void)json_unpack (frame, "{s?s s?s}", "func", &func, "from", &from);
    if (func && !streq (func, "??"))
        return strdup (func);
    if (!from)
        return strdup ("??");
    base = strrchr (from, '/');
    if (asprintf (&s, "?? (%s)", base ? base + 1 : from) < 0)
        return NULL;
    return s;
}

/* Add the label of 'entry' to the threads that end at 'n'.
 */
static int node_add_label (struct stack_node *n, json_t *entry)
{
    char *buf = NULL;
    size_t size = 0;
    FILE *fp;
    json_t *label;
    size_t index;
    json_t *val;

    if (!(fp = open_memstream (&buf, &size)))
        return -1;
    label_print (fp, entry);
    fclose (fp);
    label = json_string (buf);
    free (buf);
    if (!label)
        return -1;
    if (!n->threads && !(n->threads = json_array ())) {
        json_decref (label);
        return -1;
    }
    json_array_foreach (n->threads, index, val) {
        if (json_equal (val, label)) {
            json_decref (label);
            return 0;
        }
    }
    return json_array_append_new (n->threads, label);
}

/* Add the ranks of one entry to the path of its stack, from the outermost
 * frame, which is last.
 */
static int tree_add (struct stack_node *root, json_t *entry)
{
    const char *s = NULL;
    const char *error = NULL;
    json_t *stack = NULL;
    struct idset *ranks;
    struct stack_node *n = root;
    int rc = -1;

    if (json_unpack (entry,
                     "{s:s s?s s?o}",
                     "ranks", &s,
                     "error", &error,
                     "stack", &stack) < 0
        || !(ranks = idset_decode (s))) {
        errno = EINVAL;
        return -1;
    }
    if (idset_add (root->ranks, ranks) < 0)
        goto out;
    if (error || !stack) {
        if (!(n = node_child (root, error ? error : "no stack", true))
            || idset_add (n->ranks, ranks) < 0)
            goto out;
    }
    else {
        for (size_t i = json_array_size (stack); i > 0; i--) {
            char *func;

            if (!(func = frame_name (json_array_get (stack, i - 1))))
                goto out;
            n = node_child (n, func, false);
            free (func);
            if (!n || idset_add (n->ranks, ranks) < 0)
                goto out;
        }
        if (n != root && has_label (entry) && node_add_label (n, entry) < 0)
            goto out;
    }
    rc = 0;
out:
    idset_destroy (ranks);
    return rc;
}

static int node_cmp (const void *a, const void *b)
{
    const struct stack_node *na = *(const struct stack_node **)a;
    const struct stack_node *nb = *(const struct stack_node **)b;
    unsigned int ra = idset_first (na->ranks);
    unsigned int rb = idset_first (nb->ranks);

    if (na->error != nb->error)
        return na->error ? 1 : -1;
    if (ra != rb)
        return ra < rb ? -1 : 1;
    return strcmp (na->func, nb->func);
}

static json_t *node_json (struct stack_node *n)
{
    json_t *o;
    json_t *children = NULL;
    char *ranks;

    if (!(ranks = idset_encode (n->ranks, IDSET_FLAG_RANGE)))
        return NULL;
    o = json_pack ("{s:s}", "ranks", ranks);
    free (ranks);
    if (!o)
        goto nomem;
    if (n->func
        && json_object_set_new (o,
                                n->error ? "error" : "func",
                                json_string (n->func)) < 0)
        goto nomem;
    if (n->threads && json_object_set (o, "threads", n->threads) < 0)
        goto nomem;
    if (n->nchildren > 0) {
        qsort (n->children, n->nchildren, sizeof (n->children[0]), node_cmp);
        if (!(children = json_array ())
            || json_object_set_new (o, "children", children) < 0) {
            json_decref (children);
            goto nomem;
        }
        for (size_t i = 0; i < n->nchildren; i++) {
            json_t *c;
            if (!(c = node_json (n->children[i]))
                || json_array_append_new (children, c) < 0) {
                json_decref (c);
                goto nomem;
            }
        }
    }
    return o;
nomem:
    json_decref (o);
    errno = ENOMEM;
    return NULL;
}

json_t *gdbmi_stack_tree (json_t *entries)
{
    struct stack_node *root;
    size_t index;
    json_t *entry;
    json_t *tree = NULL;

    if (!json_is_array (entries)) {
        errno = EINVAL;
        return NULL;
    }
    if (!(root = node_create (NULL, false)))
        return NULL;
    json_array_foreach (entries, index, entry) {
        if (tree_add (root, entry) < 0)
            goto out;
    }
    tree = node_json (root);
out:
    node_destroy (root);
    return tree;
}

/* The connectors drawn to the left of a tree line, one per level.
 */
enum connector {
    CONNECTOR_PIPE = 'p',   // a branch continues below
    CONNECTOR_TEE = 't',    // a branch that is not the last starts here
    CONNECTOR_ELBOW = 'e',  // the last branch starts here
    CONNECTOR_BLANK = 'b',  // no branch continues below
};

static const char *connector_string (char c)
{
    switch (c) {
        case CONNECTOR_PIPE:
            return "│  ";
        case CONNECTOR_TEE:
            return "├─ ";
        case CONNECTOR_ELBOW:
            return "└─ ";
    }
    return "   ";
}

struct tree_ctx {
    FILE *fp;
    int flags;
    char prefix[256];   // one enum connector per level
};

static void tree_print_children (struct tree_ctx *ctx,
                                 json_t *children,
                                 const char *ranks,
                                 size_t len);

/* Print 'node' after 'len' connectors, then its children.  If the last
 * connector starts a branch, the lines below the node's own line continue
 * the branch instead.
 */
static void tree_print (struct tree_ctx *ctx,
                        json_t *node,
                        const char *parent_ranks,
                        size_t len)
{
    FILE *fp = ctx->fp;
    int flags = ctx->flags;
    const char *ranks = "?";
    const char *func = "??";
    const char *error = NULL;
    json_t *children = NULL;
    json_t *threads = NULL;

    (void)json_unpack (node,
                       "{s?s s?s s?s s?o s?o}",
                       "ranks", &ranks,
                       "func", &func,
                       "error", &error,
                       "children", &children,
                       "threads", &threads);
    for (size_t i = 0; i < len; i++)
        fprintf (fp, "%s", connector_string (ctx->prefix[i]));
    if (error) {
        fprintf (fp,
                 "%serror: %s%s",
                 color (flags, ANSI_COLOR_RED),
                 error,
                 color (flags, ANSI_COLOR_RESET));
    }
    else if (strstarts (func, "?? (")) {
        fprintf (fp,
                 "%s??%s (%s%.*s%s)",
                 color (flags, ANSI_COLOR_YELLOW),
                 color (flags, ANSI_COLOR_RESET),
                 color (flags, ANSI_COLOR_GREEN),
                 (int)strlen (func) - 5,
                 func + 4,
                 color (flags, ANSI_COLOR_RESET));
    }
    else {
        fprintf (fp,
                 "%s%s%s",
                 color (flags, ANSI_COLOR_YELLOW),
                 func,
                 color (flags, ANSI_COLOR_RESET));
    }
    if (!parent_ranks || !streq (ranks, parent_ranks)) {
        fprintf (fp,
                 " [%s%s%s]",
                 color (flags, ANSI_COLOR_CYAN),
                 ranks,
                 color (flags, ANSI_COLOR_RESET));
    }
    if (threads) {
        size_t i;
        json_t *t;
        fprintf (fp, ": %s", color (flags, ANSI_COLOR_MAGENTA));
        json_array_foreach (threads, i, t)
            fprintf (fp, "%s%s", i ? ", " : "", json_string_value (t));
        fprintf (fp, "%s", color (flags, ANSI_COLOR_RESET));
    }
    fprintf (fp, "\n");
    if (len > 0) {
        if (ctx->prefix[len - 1] == CONNECTOR_TEE)
            ctx->prefix[len - 1] = CONNECTOR_PIPE;
        else if (ctx->prefix[len - 1] == CONNECTOR_ELBOW)
            ctx->prefix[len - 1] = CONNECTOR_BLANK;
    }
    tree_print_children (ctx, children, ranks, len);
}

static void tree_print_children (struct tree_ctx *ctx,
                                 json_t *children,
                                 const char *ranks,
                                 size_t len)
{
    size_t n = json_array_size (children);

    if (n == 1) {
        tree_print (ctx, json_array_get (children, 0), ranks, len);
        return;
    }
    if (len >= sizeof (ctx->prefix))
        return;
    for (size_t i = 0; i < n; i++) {
        ctx->prefix[len] = i == n - 1 ? CONNECTOR_ELBOW : CONNECTOR_TEE;
        tree_print (ctx, json_array_get (children, i), ranks, len + 1);
    }
}

void gdbmi_stack_tree_print (FILE *fp, json_t *tree, int flags)
{
    struct tree_ctx ctx = { .fp = fp, .flags = flags };

    tree_print_children (&ctx, json_object_get (tree, "children"), NULL, 0);
}

// vi:ts=4 sw=4 expandtab
