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
#include <string.h>
#include <jansson.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "debug/debug_reduce.h"

/* Return the class entry whose "ranks" equals `ranks`, or NULL. */
static json_t *find_ranks (json_t *out, const char *ranks)
{
    size_t i;
    json_t *o;

    json_array_foreach (out, i, o) {
        const char *r;
        if (json_unpack (o, "{s:s}", "ranks", &r) == 0 && streq (r, ranks))
            return o;
    }
    return NULL;
}

/* The "ranks" string of the entry at index i, or NULL. */
static const char *ranks_at (json_t *out, size_t i)
{
    const char *r = NULL;
    json_t *o = json_array_get (out, i);

    if (o)
        (void)json_unpack (o, "{s:s}", "ranks", &r);
    return r;
}

static void test_badarg (void)
{
    errno = 0;
    ok (debug_reduce (NULL) == NULL && errno == EINVAL,
        "debug_reduce (NULL) fails with EINVAL");
    errno = 0;
    ok (debug_reduce (json_object ()) == NULL && errno == EINVAL,
        "debug_reduce (non-array) fails with EINVAL");
}

static void test_empty (void)
{
    json_t *in = json_array ();
    json_t *out = debug_reduce (in);

    ok (out != NULL && json_is_array (out) && json_array_size (out) == 0,
        "debug_reduce ([]) returns an empty array");
    json_decref (in);
    json_decref (out);
}

static void test_merge_identical (void)
{
    json_t *in;
    json_t *out;
    json_t *e;
    const char *state = NULL;

    in = json_pack ("[{s:i s:s},{s:i s:s},{s:i s:s}]",
                    "rank", 0, "state", "stopped",
                    "rank", 1, "state", "stopped",
                    "rank", 2, "state", "stopped");
    out = debug_reduce (in);
    ok (out != NULL && json_array_size (out) == 1,
        "three identical entries collapse to one class");
    e = json_array_get (out, 0);
    ok (e && json_unpack (e, "{s:s}", "state", &state) == 0
        && streq (state, "stopped"),
        "the class keeps the shared fields");
    ok (e && (state = NULL, json_unpack (e, "{s:s}", "ranks", &state) == 0)
        && streq (state, "0-2"),
        "the class ranks are the idset 0-2");
    json_decref (in);
    json_decref (out);
}

static void test_distinct (void)
{
    json_t *in;
    json_t *out;

    in = json_pack ("[{s:i s:s},{s:i s:s}]",
                    "rank", 0, "state", "stopped",
                    "rank", 1, "state", "running");
    out = debug_reduce (in);
    ok (out != NULL && json_array_size (out) == 2,
        "entries differing in a field stay in separate classes");
    ok (find_ranks (out, "0") != NULL && find_ranks (out, "1") != NULL,
        "each distinct rank appears as its own singleton class");
    json_decref (in);
    json_decref (out);
}

static void test_singleton_lift (void)
{
    json_t *in;
    json_t *out;
    json_t *e;
    const char *r = NULL;
    int val = 0;

    in = json_pack ("[{s:i s:i}]", "rank", 5, "depth", 7);
    out = debug_reduce (in);
    e = json_array_get (out, 0);
    ok (out != NULL && json_array_size (out) == 1 && e != NULL
        && json_unpack (e, "{s:s s:i}", "ranks", &r, "depth", &val) == 0
        && streq (r, "5") && val == 7,
        "a {rank:i} entry lifts to a {ranks:\"i\"} singleton class");
    /* The scalar "rank" field must be gone, replaced by "ranks". */
    ok (e && json_object_get (e, "rank") == NULL,
        "the scalar rank field is removed from the reduced entry");
    json_decref (in);
    json_decref (out);
}

static void test_order (void)
{
    json_t *in;
    json_t *out;

    /* Distinct classes presented out of order come back lowest-rank first. */
    in = json_pack ("[{s:i s:s},{s:i s:s}]",
                    "rank", 3, "state", "a",
                    "rank", 0, "state", "b");
    out = debug_reduce (in);
    ok (out != NULL && json_array_size (out) == 2
        && ranks_at (out, 0) && streq (ranks_at (out, 0), "0")
        && ranks_at (out, 1) && streq (ranks_at (out, 1), "3"),
        "classes are ordered by lowest rank");
    json_decref (in);
    json_decref (out);
}

static void test_composability (void)
{
    json_t *in;
    json_t *once;
    json_t *twice;
    json_t *e;
    const char *r = NULL;

    /* Reduced entries (carrying "ranks" idsets) are themselves re-reducible. */
    in = json_pack ("[{s:s s:s},{s:s s:s}]",
                    "ranks", "0-1", "state", "stopped",
                    "ranks", "2", "state", "stopped");
    once = debug_reduce (in);
    e = json_array_get (once, 0);
    ok (once != NULL && json_array_size (once) == 1 && e != NULL
        && json_unpack (e, "{s:s}", "ranks", &r) == 0 && streq (r, "0-2"),
        "reducing already-reduced entries unions their idsets (0-1 + 2 = 0-2)");

    /* Idempotence: reduce(reduce(x)) == reduce(x). */
    twice = debug_reduce (once);
    ok (twice != NULL && json_equal (once, twice),
        "debug_reduce is idempotent on an already-reduced array");
    json_decref (in);
    json_decref (once);
    json_decref (twice);
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    test_badarg ();
    test_empty ();
    test_merge_identical ();
    test_distinct ();
    test_singleton_lift ();
    test_order ();
    test_composability ();

    done_testing ();
    return 0;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
