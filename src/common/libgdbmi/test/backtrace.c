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
#include "src/common/libgdbmi/session.h"
#include "src/common/libgdbmi/backtrace.h"
#include "util.h"

#define TIMEOUT 30.

struct bt_ctx {
    bool done;
    json_t *result;
    int errnum;
};

static void bt_cb (json_t *result, void *arg)
{
    struct bt_ctx *ctx = arg;

    json_decref (ctx->result);
    ctx->result = json_incref (result);
    ctx->errnum = result ? 0 : errno;
    ctx->done = true;
}

static void bt_reset (struct bt_ctx *ctx)
{
    json_decref (ctx->result);
    ctx->result = NULL;
    ctx->done = false;
}

static void op_cb (struct gdbmi_session *s, json_t *result, void *arg)
{
    *(bool *)arg = true;
}

static int owner;
#define OWNER ((const void *)&owner)

static bool match (const void *o, void *arg)
{
    return o == arg;
}

static const char *str (json_t *o, const char *key)
{
    return json_string_value (json_object_get (o, key));
}

/* Return the stack entry of 'threads', or NULL.
 */
static json_t *find (json_t *result, const char *threads)
{
    size_t index;
    json_t *entry;

    json_array_foreach (json_object_get (result, "stacks"), index, entry) {
        const char *t = str (entry, "threads");
        if (t && streq (t, threads))
            return entry;
    }
    return NULL;
}

/* Return the entry of 'threads' in an array of stack entries, or NULL.
 */
static json_t *find_in (json_t *stacks, const char *threads)
{
    json_t *o = json_pack ("{s:O}", "stacks", stacks);
    json_t *e = find (o, threads);

    json_decref (o);
    return e;
}

static bool has_func (json_t *entry, const char *func)
{
    size_t index;
    json_t *frame;

    json_array_foreach (json_object_get (entry, "stack"), index, frame) {
        const char *f = str (frame, "func");
        if (f && streq (f, func))
            return true;
    }
    return false;
}

static void test_badargs (flux_reactor_t *r)
{
    struct gdbmi_session *s;
    int rank = 0;

    if (!(s = gdbmi_session_create (r)))
        BAIL_OUT ("gdbmi_session_create failed");
    errno = 0;
    ok (gdbmi_backtrace (NULL, match, NULL, NULL, 0, NULL, bt_cb, NULL)
            < 0
        && errno == EINVAL,
        "gdbmi_backtrace s=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_backtrace (s, match, NULL, NULL, 1, NULL, bt_cb, NULL) < 0
        && errno == EINVAL,
        "gdbmi_backtrace ranks=NULL n=1 fails with EINVAL");
    errno = 0;
    ok (gdbmi_backtrace (s, match, NULL, &rank, 1, NULL, NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_backtrace cb=NULL fails with EINVAL");
    gdbmi_session_destroy (s);
}

static void test_not_attached (flux_reactor_t *r)
{
    struct gdbmi_session *s;
    struct bt_ctx ctx = { 0 };
    int rank = 3;
    json_t *e;

    if (!(s = gdbmi_session_create (r)))
        BAIL_OUT ("gdbmi_session_create failed");
    ok (gdbmi_backtrace (s,
                         match,
                         (void *)OWNER,
                         &rank,
                         1,
                         NULL,
                         bt_cb,
                         &ctx) == 0
        && ctx.done
        && ctx.result != NULL,
        "gdbmi_backtrace of a rank that is not a target completes at once");
    e = json_array_get (json_object_get (ctx.result, "stacks"), 0);
    ok (json_array_size (json_object_get (ctx.result, "stacks")) == 1
        && streq (str (e, "ranks"), "3")
        && str (e, "error") != NULL,
        "the rank has an error entry");
    ok (!gdbmi_backtrace_selected (ctx.result),
        "no thread was selected");
    bt_reset (&ctx);
    gdbmi_session_destroy (s);
}

static void test_backtrace (flux_reactor_t *r)
{
    struct gdbmi_session *s;
    struct bt_ctx ctx = { 0 };
    bool attached = false;
    int ranks[] = { 4, 5 };
    pid_t pids[2];
    json_t *e;

    if ((pids[0] = target_start ()) < 0 || (pids[1] = target_start ()) < 0)
        BAIL_OUT ("could not start targets");
    if (!(s = gdbmi_session_create (r)))
        BAIL_OUT ("gdbmi_session_create failed");
    if (gdbmi_session_attach (s, OWNER, ranks, pids, 2, op_cb,
                              &attached) < 0
        || !run_until (r, &attached, TIMEOUT))
        BAIL_OUT ("attach failed");

    ok (gdbmi_backtrace (s,
                         match,
                         (void *)OWNER,
                         ranks,
                         2,
                         NULL,
                         bt_cb,
                         &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && ctx.result != NULL,
        "gdbmi_backtrace of two targets completes");
    diag ("%s", json_dumps (ctx.result, JSON_COMPACT));
    ok (json_array_size (json_object_get (ctx.result, "stacks")) == 2,
        "the threads of both targets are combined into two entries");
    ok ((e = find (ctx.result, "1"))
        && streq (str (e, "ranks"), "4-5")
        && str (e, "name") == NULL,
        "thread 1 of both targets is one entry, without a shared name");
    ok ((e = find (ctx.result, "2"))
        && streq (str (e, "ranks"), "4-5")
        && has_func (e, "debug_tick") + has_func (e, "usleep") > 0,
        "thread 2 of both targets is one entry");
    ok (gdbmi_backtrace_selected (ctx.result),
        "a thread was selected");

    bt_reset (&ctx);
    ok (gdbmi_backtrace (s,
                         match,
                         (void *)OWNER,
                         ranks,
                         2,
                         "2",
                         bt_cb,
                         &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && json_array_size (json_object_get (ctx.result, "stacks")) == 1
        && find (ctx.result, "2") != NULL,
        "threads=2 selects only thread 2");

    bt_reset (&ctx);
    ok (gdbmi_backtrace (s,
                         match,
                         (void *)OWNER,
                         ranks,
                         2,
                         "nosuch*",
                         bt_cb,
                         &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && json_array_size (json_object_get (ctx.result, "stacks")) == 0
        && !gdbmi_backtrace_selected (ctx.result),
        "a pattern that matches nothing selects no threads");

    bt_reset (&ctx);
    ok (gdbmi_backtrace (s,
                         match,
                         (void *)&ctx,
                         ranks,
                         2,
                         NULL,
                         bt_cb,
                         &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && json_array_size (json_object_get (ctx.result, "stacks")) == 1
        && streq (str (json_array_get (json_object_get (ctx.result, "stacks"),
                                       0),
                       "ranks"),
                  "4-5"),
        "targets of another owner get one combined error entry");

    bt_reset (&ctx);
    attached = false;
    if (gdbmi_session_detach (s, match, (void *)OWNER, NULL, 0, op_cb,
                              &attached) < 0
        || !run_until (r, &attached, TIMEOUT))
        BAIL_OUT ("detach failed");
    gdbmi_session_destroy (s);
    target_stop (pids[0]);
    target_stop (pids[1]);
}

static json_t *result_pack (const char *stacks)
{
    json_t *o;

    if (!(o = json_pack ("{s:o}", "stacks", json_loads (stacks, 0, NULL))))
        BAIL_OUT ("json_pack failed");
    return o;
}

static void test_merge (void)
{
    json_t *dst;
    json_t *src;
    json_t *stacks;
    json_t *e;

    dst = gdbmi_backtrace_result_create ();
    ok (dst != NULL && json_array_size (json_object_get (dst, "stacks")) == 0,
        "gdbmi_backtrace_result_create returns an empty result");

    src = result_pack ("[{\"ranks\":\"0-1\",\"threads\":\"1\",\"name\":\"a\","
                       "\"stack\":[{\"func\":\"main\",\"line\":\"7\"}]},"
                       "{\"ranks\":\"0-1\",\"threads\":\"2\",\"name\":\"w\","
                       "\"stack\":[{\"func\":\"worker\"}]}]");
    ok (gdbmi_backtrace_merge (dst, src) == 0,
        "gdbmi_backtrace_merge works");
    json_decref (src);
    src = result_pack ("[{\"ranks\":\"2\",\"threads\":\"1\",\"name\":\"a\","
                       "\"stack\":[{\"func\":\"main\",\"line\":\"8\"}]},"
                       "{\"ranks\":\"3\",\"error\":\"gdb failed\"}]");
    ok (gdbmi_backtrace_merge (dst, src) == 0,
        "gdbmi_backtrace_merge of a second result works");
    json_decref (src);
    ok ((e = find (dst, "1"))
        && streq (str (e, "ranks"), "0-2")
        && json_object_get (json_array_get (json_object_get (e, "stack"), 0),
                            "line") == NULL,
        "entries that differ only in ranks and lines are combined");
    ok (json_array_size (json_object_get (dst, "stacks")) == 3,
        "the entries of both results are merged");

    stacks = gdbmi_backtrace_stacks (dst);
    ok ((e = json_array_get (stacks, 0))
        && json_array_size (json_object_get (e, "names")) == 1
        && json_object_get (e, "name") == NULL,
        "threads are labeled by name if every stack has a thread name");
    json_decref (stacks);

    src = result_pack ("[{\"ranks\":\"4\",\"threads\":\"1\","
                       "\"stack\":[{\"func\":\"main\"}]}]");
    ok (gdbmi_backtrace_merge (dst, src) == 0,
        "a stack without a thread name is merged");
    json_decref (src);
    stacks = gdbmi_backtrace_stacks (dst);
    ok ((e = find_in (stacks, "2"))
        && json_object_get (e, "names") == NULL
        && streq (str (e, "name"), "w"),
        "otherwise threads are labeled by id, and keep their name");
    json_decref (stacks);

    src = json_pack ("{s:s}", "stacks", "bad");
    errno = 0;
    ok (gdbmi_backtrace_merge (dst, src) < 0 && errno == EPROTO,
        "gdbmi_backtrace_merge of a bad result fails with EPROTO");
    json_decref (src);
    json_decref (dst);
}

int main (int argc, char **argv)
{
    flux_reactor_t *r;

    plan (NO_PLAN);

    if (!(r = flux_reactor_create (0)))
        BAIL_OUT ("flux_reactor_create failed");
    test_badargs (r);
    test_not_attached (r);
    test_merge ();
    if (debug_test_ok ())
        test_backtrace (r);
    else
        diag ("skipping remaining tests: need gdb >= 9.1 and ptrace access");
    flux_reactor_destroy (r);
    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
