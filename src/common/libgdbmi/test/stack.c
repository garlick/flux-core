/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jansson.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "src/common/libgdbmi/stack.h"

/* Make a -stack-list-frames result for 'rank' with one frame per
 * function in 'funcs', a comma-separated list, innermost first.
 * Frames are given line 10, or 'line' for the innermost one.
 */
static json_t *frames_result (int rank, const char *funcs, int line)
{
    json_t *stack = json_array ();
    char *cpy = strdup (funcs);
    char *saveptr = NULL;
    char *func;
    int level = 0;

    if (!stack || !cpy)
        BAIL_OUT ("out of memory");
    func = strtok_r (cpy, ",", &saveptr);
    while (func) {
        char lvl[16];
        char ln[16];
        json_t *frame;

        snprintf (lvl, sizeof (lvl), "%d", level);
        snprintf (ln, sizeof (ln), "%d", level == 0 ? line : 10);
        if (!(frame = json_pack ("{s:{s:s s:s s:s s:s s:s}}",
                                 "frame",
                                 "level", lvl,
                                 "addr", "0x1",
                                 "func", func,
                                 "file", "t.c",
                                 "line", ln))
            || json_array_append_new (stack, frame) < 0)
            BAIL_OUT ("out of memory");
        level++;
        func = strtok_r (NULL, ",", &saveptr);
    }
    free (cpy);
    return json_pack ("{s:i s:s s:s s:{s:o}}",
                      "rank", rank,
                      "state", "stopped",
                      "class", "done",
                      "result",
                        "stack", stack);
}

/* Convert one result and label it with a thread id and optional name.
 * If by_name is true, the name goes in "names", else in "name".
 */
static json_t *entry (json_t *result,
                      const char *threads,
                      const char *name,
                      bool by_name)
{
    json_t *a = json_pack ("[o]", result);
    json_t *e = NULL;
    json_t *o;

    if (!a || !(e = gdbmi_stack_from_results (a)))
        BAIL_OUT ("gdbmi_stack_from_results failed");
    o = json_incref (json_array_get (e, 0));
    json_decref (e);
    json_decref (a);
    if (threads)
        json_object_set_new (o, "threads", json_string (threads));
    if (name && by_name)
        json_object_set_new (o, "names", json_pack ("[s]", name));
    else if (name)
        json_object_set_new (o, "name", json_string (name));
    return o;
}

static json_t *entries_new (void)
{
    json_t *a = json_array ();
    if (!a)
        BAIL_OUT ("out of memory");
    return a;
}

static void add (json_t *entries, json_t *e)
{
    if (json_array_append_new (entries, e) < 0)
        BAIL_OUT ("out of memory");
}

static const char *str (json_t *e, const char *key)
{
    return json_string_value (json_object_get (e, key));
}

static const char *first_name (json_t *e)
{
    json_t *names = json_object_get (e, "names");
    if (json_array_size (names) != 1)
        return "";
    return json_string_value (json_array_get (names, 0));
}

static char *print (json_t *entries, int flags)
{
    char *buf = NULL;
    size_t size = 0;
    FILE *fp;

    if (!(fp = open_memstream (&buf, &size)))
        BAIL_OUT ("open_memstream failed");
    gdbmi_stack_print (fp, entries, flags);
    fclose (fp);
    return buf;
}

static void test_from_results (void)
{
    json_t *results = entries_new ();
    json_t *entries;
    json_t *e;
    json_t *frame;

    add (results, frames_result (3, "foo,main", 42));
    add (results,
         json_pack ("{s:i s:s s:s}",
                    "rank", 4,
                    "state", "detached",
                    "error", "owned by another"));
    add (results,
         json_pack ("{s:i s:s s:s s:{s:s}}",
                    "rank", 5,
                    "state", "stopped",
                    "class", "error",
                    "result", "msg", "No stack."));
    entries = gdbmi_stack_from_results (results);
    ok (entries && json_array_size (entries) == 3,
        "gdbmi_stack_from_results returns one entry per result");

    e = json_array_get (entries, 0);
    frame = json_array_get (json_object_get (e, "stack"), 0);
    ok (streq (str (e, "ranks"), "3")
        && json_array_size (json_object_get (e, "stack")) == 2
        && streq (str (frame, "func"), "foo")
        && streq (str (frame, "line"), "42"),
        "a stack is converted to frames");
    ok (json_object_get (frame, "addr") == NULL,
        "frame addresses are dropped");

    e = json_array_get (entries, 1);
    ok (streq (str (e, "ranks"), "4")
        && streq (str (e, "error"), "owned by another"),
        "a task that failed has its error");
    e = json_array_get (entries, 2);
    ok (streq (str (e, "ranks"), "5")
        && streq (str (e, "error"), "No stack."),
        "an MI error result has its msg as the error");

    json_decref (entries);
    json_decref (results);
}

static void test_reduce_ranks (void)
{
    json_t *entries = entries_new ();
    json_t *out;
    json_t *e;
    json_t *stack;

    add (entries, entry (frames_result (0, "foo,main", 1), NULL, NULL, 0));
    add (entries, entry (frames_result (1, "foo,main", 1), NULL, NULL, 0));
    add (entries, entry (frames_result (2, "foo,main", 2), NULL, NULL, 0));
    add (entries, entry (frames_result (3, "bar,main", 1), NULL, NULL, 0));
    out = gdbmi_stack_reduce (entries);
    ok (out && json_array_size (out) == 2,
        "tasks with the same functions are combined");
    e = json_array_get (out, 0);
    stack = json_object_get (e, "stack");
    ok (streq (str (e, "ranks"), "0-2"),
        "the group has the ranks of its members");
    ok (json_object_get (json_array_get (stack, 0), "line") == NULL,
        "a line that differs within the group is dropped");
    ok (streq (str (json_array_get (stack, 1), "line"), "10"),
        "a line that is the same within the group is kept");
    ok (streq (str (json_array_get (out, 1), "ranks"), "3"),
        "a task with different functions is its own group");
    json_decref (out);
    json_decref (entries);
}

static void test_reduce_errors (void)
{
    json_t *entries = entries_new ();
    json_t *out;

    add (entries,
         json_pack ("{s:s s:s}", "ranks", "2", "error", "owned by another"));
    add (entries,
         json_pack ("{s:s s:s}", "ranks", "0", "error", "owned by another"));
    add (entries,
         json_pack ("{s:s s:s}", "ranks", "1", "error", "gdb failed"));
    out = gdbmi_stack_reduce (entries);
    ok (out
        && json_array_size (out) == 2
        && streq (str (json_array_get (out, 0), "ranks"), "0,2")
        && streq (str (json_array_get (out, 1), "ranks"), "1"),
        "tasks with the same error are combined");
    json_decref (out);
    json_decref (entries);
}

static void test_reduce_thread_ids (void)
{
    json_t *entries = entries_new ();
    json_t *out;

    for (int rank = 0; rank < 2; rank++) {
        add (entries,
             entry (frames_result (rank, "main", 1), "1", NULL, 0));
        add (entries,
             entry (frames_result (rank, "worker,start", 1), "2", NULL, 0));
        add (entries,
             entry (frames_result (rank, "worker,start", 1), "3", NULL, 0));
    }
    out = gdbmi_stack_reduce (entries);
    ok (out && json_array_size (out) == 2,
        "threads with the same stack are combined");
    ok (streq (str (json_array_get (out, 0), "ranks"), "0-1")
        && streq (str (json_array_get (out, 0), "threads"), "1"),
        "the main thread is combined across ranks");
    ok (streq (str (json_array_get (out, 1), "ranks"), "0-1")
        && streq (str (json_array_get (out, 1), "threads"), "2-3"),
        "worker threads are combined across ranks and threads");
    json_decref (out);
    json_decref (entries);
}

static void test_reduce_thread_names (void)
{
    json_t *entries = entries_new ();
    json_t *out;
    json_t *e;

    // gdb numbers the progress thread differently in each task
    add (entries, entry (frames_result (0, "progress", 1), "2", "prog", 1));
    add (entries, entry (frames_result (1, "progress", 1), "3", "prog", 1));
    add (entries, entry (frames_result (0, "main", 1), "1", "app", 1));
    add (entries, entry (frames_result (1, "main", 1), "1", "app", 1));
    out = gdbmi_stack_reduce (entries);
    ok (out && json_array_size (out) == 2,
        "named threads are combined by name");
    e = json_array_get (out, 1);
    ok (streq (str (e, "ranks"), "0-1")
        && streq (first_name (e), "prog")
        && streq (str (e, "threads"), "2-3"),
        "a thread numbered differently in each task is one group");
    json_decref (out);
    json_decref (entries);
}

static void test_reduce_names_per_rank (void)
{
    json_t *entries = entries_new ();
    json_t *out;
    json_t *e;

    // a main thread named after its rank, like flux-broker-N
    add (entries, entry (frames_result (0, "main", 1), "1", "app-0", 1));
    add (entries, entry (frames_result (1, "main", 1), "1", "app-1", 1));
    add (entries, entry (frames_result (2, "main", 1), "1", "app-2", 1));
    out = gdbmi_stack_reduce (entries);
    ok (out && json_array_size (out) == 1,
        "a thread named per rank is combined by thread id");
    e = json_array_get (out, 0);
    ok (streq (str (e, "ranks"), "0-2")
        && streq (str (e, "threads"), "1")
        && json_object_get (e, "names") == NULL,
        "the group is labeled by thread id, not by name");
    json_decref (out);
    json_decref (entries);
}

static void test_sort (void)
{
    json_t *entries = entries_new ();

    add (entries, json_pack ("{s:s s:s}", "ranks", "2", "threads", "1"));
    add (entries, json_pack ("{s:s s:s}", "ranks", "0", "threads", "2"));
    add (entries, json_pack ("{s:s s:s}", "ranks", "0", "threads", "1"));
    gdbmi_stack_sort (entries);
    ok (streq (str (json_array_get (entries, 0), "threads"), "1")
        && streq (str (json_array_get (entries, 0), "ranks"), "0")
        && streq (str (json_array_get (entries, 1), "threads"), "2")
        && streq (str (json_array_get (entries, 2), "ranks"), "2"),
        "gdbmi_stack_sort orders by rank, then thread");
    json_decref (entries);
}

static void test_print (void)
{
    json_t *entries = entries_new ();
    char *s;

    add (entries, entry (frames_result (0, "foo,main", 7), "1", NULL, 0));
    add (entries, entry (frames_result (1, "foo", 7), "2", "worker", 0));
    add (entries, entry (frames_result (2, "foo", 7), "2", "prog", 1));
    add (entries,
         json_pack ("{s:s s:s}", "ranks", "3", "error", "gdb failed"));
    add (entries, entry (frames_result (4, "foo", 7), "2-3", NULL, 0));
    s = print (entries, 0);
    diag ("%s", s);
    ok (strstr (s, "0 [thread 1]:\n  #0 foo at t.c:7\n  #1 main at t.c:10\n")
        != NULL,
        "a stack is printed with its rank and thread");
    ok (strstr (s, "1 [thread 2 worker]:\n") != NULL,
        "a thread name is printed after its id");
    ok (strstr (s, "2 [prog]:\n") != NULL,
        "a thread grouped by name is labeled by name");
    ok (strstr (s, "3:\n  gdb failed\n") != NULL,
        "an error is printed under its rank");
    ok (strstr (s, "4 [threads 2-3]:\n") != NULL,
        "several threads are labeled as threads");
    free (s);
    s = print (entries, GDBMI_STACK_PRINT_COLOR);
    ok (strstr (s, "\x1b[36m4\x1b[0m [\x1b[35mthreads 2-3\x1b[0m]:\n")
            != NULL
        && strstr (s, "  \x1b[31mgdb failed\x1b[0m\n") != NULL,
        "stacks are colorized with GDBMI_STACK_PRINT_COLOR");
    free (s);
    json_decref (entries);
}

static char *print_tree (json_t *tree, int flags)
{
    char *buf = NULL;
    size_t size = 0;
    FILE *fp;

    if (!(fp = open_memstream (&buf, &size)))
        BAIL_OUT ("open_memstream failed");
    gdbmi_stack_tree_print (fp, tree, flags);
    fclose (fp);
    return buf;
}

static json_t *child (json_t *node, size_t i)
{
    return json_array_get (json_object_get (node, "children"), i);
}

static void test_tree (void)
{
    json_t *entries = entries_new ();
    json_t *tree;
    json_t *n;
    json_t *t;
    char *s;

    add (entries, entry (frames_result (0, "usleep,main", 7), "1", NULL, 0));
    add (entries, entry (frames_result (2, "usleep,main", 8), "1", NULL, 0));
    add (entries,
         entry (frames_result (1, "poll,wait,main", 7), "1", NULL, 0));
    add (entries,
         entry (frames_result (3, "read,wait,main", 7), "1", NULL, 0));
    add (entries,
         entry (frames_result (1, "usleep,worker", 7), "2", "worker", 0));
    add (entries,
         json_pack ("{s:s s:s}", "ranks", "4", "error", "gdb failed"));

    tree = gdbmi_stack_tree (entries);
    ok (tree != NULL, "gdbmi_stack_tree works");
    ok (streq (str (tree, "ranks"), "0-4")
        && str (tree, "func") == NULL
        && json_array_size (json_object_get (tree, "children")) == 3,
        "the root has all ranks and one child per outermost function");
    n = child (tree, 0);
    ok (streq (str (n, "func"), "main")
        && streq (str (n, "ranks"), "0-3")
        && json_array_size (json_object_get (n, "children")) == 2,
        "stacks with the same outermost frame share a node");
    ok (streq (str (child (n, 0), "func"), "usleep")
        && streq (str (child (n, 0), "ranks"), "0,2")
        && json_object_get (child (n, 0), "children") == NULL,
        "frames that differ only in line share a node");
    t = json_object_get (child (n, 0), "threads");
    ok (json_array_size (t) == 1
        && streq (json_string_value (json_array_get (t, 0)), "thread 1"),
        "a node where stacks end lists their threads once");
    n = child (n, 1);
    ok (streq (str (n, "func"), "wait")
        && streq (str (n, "ranks"), "1,3")
        && streq (str (child (n, 0), "func"), "poll")
        && streq (str (child (n, 0), "ranks"), "1")
        && streq (str (child (n, 1), "func"), "read")
        && streq (str (child (n, 1), "ranks"), "3"),
        "stacks branch where their functions differ");
    ok (streq (str (child (tree, 1), "func"), "worker")
        && streq (str (child (tree, 1), "ranks"), "1"),
        "another thread's stack is its own branch");
    ok (streq (str (child (tree, 2), "error"), "gdb failed")
        && streq (str (child (tree, 2), "ranks"), "4"),
        "an error is a child of the root, sorted last");

    s = print_tree (tree, 0);
    diag ("\n%s", s);
    ok (streq (s,
               "├─ main [0-3]\n"
               "│  ├─ usleep [0,2]: thread 1\n"
               "│  └─ wait [1,3]\n"
               "│     ├─ poll [1]: thread 1\n"
               "│     └─ read [3]: thread 1\n"
               "├─ worker [1]\n"
               "│  usleep: thread 2 worker\n"
               "└─ error: gdb failed [4]\n"),
        "the tree is printed with branches, ranks, and threads");
    free (s);
    s = print_tree (tree, GDBMI_STACK_PRINT_COLOR);
    ok (strstr (s, "\x1b[33mmain\x1b[0m [\x1b[36m0-3\x1b[0m]\n") != NULL
        && strstr (s, ": \x1b[35mthread 1\x1b[0m\n") != NULL
        && strstr (s, "\x1b[31merror: gdb failed\x1b[0m") != NULL,
        "the tree is colorized with GDBMI_STACK_PRINT_COLOR");
    free (s);
    json_decref (tree);

    json_decref (entries);
    entries = entries_new ();
    add (entries,
         json_pack ("{s:s s:s s:[{s:s s:s} {s:s s:s} {s:s}]}",
                    "ranks", "0",
                    "threads", "3",
                    "stack",
                      "func", "??", "from", "/lib/libzmq.so.5",
                      "func", "??", "from", "libc.so.6",
                      "func", "??"));
    if (!(tree = gdbmi_stack_tree (entries)))
        BAIL_OUT ("gdbmi_stack_tree failed");
    s = print_tree (tree, 0);
    diag ("\n%s", s);
    ok (streq (s, "?? [0]\n?? (libc.so.6)\n?? (libzmq.so.5): thread 3\n"),
        "an unknown function is named by its library");
    free (s);
    s = print_tree (tree, GDBMI_STACK_PRINT_COLOR);
    ok (strstr (s, "\x1b[33m??\x1b[0m (\x1b[32mlibc.so.6\x1b[0m)\n") != NULL,
        "the library of an unknown function is colorized as a file");
    free (s);
    json_decref (tree);

    errno = 0;
    ok (gdbmi_stack_tree (NULL) == NULL && errno == EINVAL,
        "gdbmi_stack_tree (NULL) fails with EINVAL");
    json_decref (entries);
}

int main (int argc, char *argv[])
{
    plan (NO_PLAN);

    test_from_results ();
    test_reduce_ranks ();
    test_reduce_errors ();
    test_reduce_thread_ids ();
    test_reduce_thread_names ();
    test_reduce_names_per_rank ();
    test_sort ();
    test_print ();
    test_tree ();

    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
