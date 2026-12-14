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
#include <unistd.h>
#include <jansson.h>
#include <flux/core.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "src/common/libgdbmi/session.h"
#include "util.h"

#define TIMEOUT 30.

struct op_ctx {
    bool done;
    json_t *result;
};

static void op_cb (struct gdbmi_session *s, json_t *result, void *arg)
{
    struct op_ctx *ctx = arg;

    json_decref (ctx->result);
    ctx->result = json_incref (result);
    ctx->done = true;
}

static void op_reset (struct op_ctx *ctx)
{
    json_decref (ctx->result);
    ctx->result = NULL;
    ctx->done = false;
}

static json_t *entry (struct op_ctx *ctx, int rank)
{
    size_t index;
    json_t *o;
    int r;

    json_array_foreach (ctx->result, index, o) {
        if (json_unpack (o, "{s:i}", "rank", &r) == 0 && r == rank)
            return o;
    }
    return NULL;
}

static const char *entry_str (struct op_ctx *ctx, int rank, const char *key)
{
    return json_string_value (json_object_get (entry (ctx, rank), key));
}

static bool entry_is (struct op_ctx *ctx,
                      int rank,
                      const char *key,
                      const char *val)
{
    const char *s = entry_str (ctx, rank, key);
    return s && streq (s, val);
}

static int owner_a;
static int owner_b;
#define A ((const void *)&owner_a)
#define B ((const void *)&owner_b)

static bool match (const void *owner, void *arg)
{
    return owner == arg;
}

// notify results arrive one target at a time; keep the latest per owner
struct notify_ctx {
    struct op_ctx a;
    struct op_ctx b;
};

static void notify_cb (struct gdbmi_session *s,
                       const void *owner,
                       json_t *result,
                       void *arg)
{
    struct notify_ctx *ctx = arg;

    op_cb (s, result, owner == A ? &ctx->a : &ctx->b);
}

// collect every notify result, which arrive one target at a time
static void collect_cb (struct gdbmi_session *s,
                        const void *owner,
                        json_t *result,
                        void *arg)
{
    struct op_ctx *ctx = arg;

    if (!ctx->result)
        ctx->result = json_array ();
    (void)json_array_extend (ctx->result, result);
}

static void test_badargs (flux_reactor_t *r)
{
    struct gdbmi_session *s;
    int rank = 0;

    errno = 0;
    ok (gdbmi_session_create (NULL) == NULL && errno == EINVAL,
        "gdbmi_session_create r=NULL fails with EINVAL");
    if (!(s = gdbmi_session_create (r)))
        BAIL_OUT ("gdbmi_session_create failed");
    errno = 0;
    ok (gdbmi_session_attach (NULL, A, NULL, NULL, 0, NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_session_attach s=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_session_attach (s, A, &rank, NULL, 1, NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_session_attach pids=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_session_attach (s, NULL, NULL, NULL, 0, NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_session_attach owner=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_session_command (s, match, (void *)A, NULL, 0, NULL,
                               NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_session_command mi=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_session_detach (s, match, (void *)A, NULL, 1, NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_session_detach ranks=NULL n=1 fails with EINVAL");
    errno = 0;
    ok (gdbmi_session_detach (s, NULL, (void *)A, NULL, 0, NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_session_detach match=NULL fails with EINVAL");
    lives_ok ({gdbmi_session_destroy (NULL);},
        "gdbmi_session_destroy s=NULL doesn't crash");
    gdbmi_session_destroy (s);
}

static void test_session (flux_reactor_t *r)
{
    struct gdbmi_session *s;
    struct op_ctx ctx = { 0 };
    struct notify_ctx nctx = { 0 };
    int ranks[] = { 4, 5 };
    pid_t pids[2];
    pid_t bad_pid;

    if ((pids[0] = target_start ()) < 0 || (pids[1] = target_start ()) < 0)
        BAIL_OUT ("could not start targets");
    if ((bad_pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    target_stop (bad_pid);
    if (!(s = gdbmi_session_create (r)))
        BAIL_OUT ("gdbmi_session_create failed");

    ok (gdbmi_session_attach (s, A, ranks, pids, 2, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT),
        "attach to ranks 4-5 completes");
    ok (json_array_size (ctx.result) == 2
        && entry_is (&ctx, 4, "state", "stopped")
        && entry_is (&ctx, 5, "state", "stopped"),
        "both ranks are stopped");

    op_reset (&ctx);
    ok (gdbmi_session_attach (s, A, ranks, pids, 1, op_cb, &ctx) == 0
        && ctx.done
        && entry_is (&ctx, 4, "state", "stopped"),
        "attach to an attached rank reports its state immediately");

    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)A, NULL, 0, "-thread-info",
                               op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT),
        "-thread-info on all ranks completes");
    ok (json_array_size (ctx.result) == 2
        && entry_is (&ctx, 4, "class", "done")
        && entry_is (&ctx, 5, "class", "done"),
        "both ranks returned ^done");
    ok (json_array_size (json_object_get (json_object_get (entry (&ctx, 4),
                                                           "result"),
                                          "threads")) == 2,
        "rank 4 result lists two threads");

    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)A, ranks, 1,
                               "-exec-continue", op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 4, "class", "running"),
        "-exec-continue on rank 4 returns ^running");

    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)A, NULL, 0,
                               "-stack-list-frames", op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT),
        "-stack-list-frames on all ranks completes");
    ok (entry_is (&ctx, 4, "class", "error")
        && entry_is (&ctx, 4, "state", "running"),
        "the running rank returned ^error");
    ok (entry_is (&ctx, 5, "class", "done")
        && entry_is (&ctx, 5, "state", "stopped"),
        "the stopped rank returned ^done");

    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)A, NULL, 0,
                               "-data-evaluate-expression 6*7",
                               op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && streq (json_string_value (json_object_get (json_object_get (
                                                          entry (&ctx, 5),
                                                          "result"),
                                                      "value")),
                  "42"),
        "-data-evaluate-expression returns a value");

    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)A, &ranks[1], 1,
                               "-interpreter-exec console \"gcore /dev/full\"",
                               op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "class", "done")
        && entry_str (&ctx, 5, "output") != NULL
        && strstr (entry_str (&ctx, 5, "output"), "No space left on device"),
        "a gcore that fails to write returns the warnings as output");

    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)A, (int[]){ 9 }, 1,
                               "-thread-info", op_cb, &ctx) == 0
        && ctx.done
        && entry_is (&ctx, 9, "error", "not attached"),
        "a command to an unknown rank reports not attached");

    // detach rank 5 while a command is outstanding
    op_reset (&ctx);
    struct op_ctx cmd_ctx = { 0 };
    ok (gdbmi_session_command (s, match, (void *)A, &ranks[1], 1,
                               "-thread-info", op_cb, &cmd_ctx) == 0
        && gdbmi_session_detach (s, match, (void *)A, &ranks[1], 1,
                                 op_cb, &ctx) == 0,
        "detach rank 5 with a command outstanding");
    ok (run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "detached"),
        "rank 5 detached");
    ok (cmd_ctx.done && entry_is (&cmd_ctx, 5, "class", "done"),
        "the outstanding command completed");
    op_reset (&cmd_ctx);

    ok (gdbmi_session_count (s, A) == 1,
        "one target is left after detaching rank 5");

    // console output is returned with a command result
    op_reset (&ctx);
    ok (gdbmi_session_command (s,
                               match,
                               (void *)A,
                               ranks,
                               1,
                               "-interpreter-exec console \"info threads\"",
                               op_cb,
                               &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_str (&ctx, 4, "output") != NULL
        && strstr (entry_str (&ctx, 4, "output"), "Target Id"),
        "a console command result has output");

    // the notify callback reports state changes to the owner
    op_reset (&ctx);
    gdbmi_session_set_notify (s, notify_cb, &nctx);
    ok (gdbmi_session_command (s, match, (void *)A, ranks, 1,
                               "-exec-interrupt", NULL, NULL) == 0
        && run_until (r, &nctx.a.done, TIMEOUT)
        && entry_is (&nctx.a, 4, "state", "stopped"),
        "notify reports to the owner that rank 4 is stopped");
    op_reset (&nctx.a);
    ok (gdbmi_session_command (s, match, (void *)A, ranks, 1,
                               "-exec-continue", NULL, NULL) == 0
        && run_until (r, &nctx.a.done, TIMEOUT)
        && entry_is (&nctx.a, 4, "state", "running"),
        "notify reports to the owner that rank 4 is running");
    op_reset (&nctx.a);

    // ownership
    ok (gdbmi_session_count (s, A) == 1 && gdbmi_session_count (s, B) == 0,
        "owner A has one target, B has none");
    ok (gdbmi_session_count (s, NULL) == 1,
        "a NULL owner counts all targets");
    op_reset (&ctx);
    ok (gdbmi_session_command (s, match, (void *)B, ranks, 1, "-thread-info",
                               op_cb, &ctx) == 0
        && ctx.done
        && entry_is (&ctx, 4, "error", "not attached"),
        "a command from B on A's target reports not attached");
    op_reset (&ctx);
    ok (gdbmi_session_attach (s, B, ranks, pids, 1, op_cb, &ctx) == 0
        && ctx.done
        && entry_str (&ctx, 4, "error") != NULL
        && gdbmi_session_count (s, A) == 1,
        "B attach of A's target fails: %s",
        entry_str (&ctx, 4, "error"));
    op_reset (&nctx.b);
    gdbmi_session_set_notify (s, NULL, NULL);

    // attach to a dead pid fails, and the rank may be attached again
    op_reset (&ctx);
    ok (gdbmi_session_attach (s, A, &ranks[1], &bad_pid, 1,
                              op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "failed")
        && entry_str (&ctx, 5, "error") != NULL,
        "attach to an exited pid fails: %s", entry_str (&ctx, 5, "error"));
    op_reset (&ctx);
    ok (gdbmi_session_attach (s, A, &ranks[1], &pids[1], 1,
                              op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "stopped"),
        "rank 5 can be attached again after a failure");

    // release detaches targets that have an operation in progress
    op_reset (&ctx);
    op_reset (&nctx.a);
    gdbmi_session_set_notify (s, collect_cb, &nctx.a);
    ok (gdbmi_session_detach (s, match, (void *)A, &ranks[1], 1,
                              op_cb, &ctx) == 0
        && gdbmi_session_release (s, "killed") == 1,
        "release counts only targets that are not already detaching");
    op_reset (&cmd_ctx);
    ok (gdbmi_session_command (s, match, (void *)A, NULL, 0, "-thread-info",
                               op_cb, &cmd_ctx) == 0
        && cmd_ctx.done
        && json_array_size (cmd_ctx.result) == 2
        && entry_is (&cmd_ctx, 4, "error", "operation in progress")
        && entry_is (&cmd_ctx, 5, "error", "operation in progress"),
        "a command on a detaching target reports operation in progress");
    op_reset (&cmd_ctx);
    ok (run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "detached"),
        "the pending detach completes");
    for (int i = 0; i < 100 && gdbmi_session_count (s, A) > 0; i++) {
        bool never = false;
        run_until (r, &never, 0.05);
    }
    ok (gdbmi_session_count (s, A) == 0,
        "rank 4 is detached after release");
    ok (entry_is (&nctx.a, 4, "state", "detached")
        && entry_is (&nctx.a, 4, "reason", "killed"),
        "the owner is told rank 4 was detached with the release reason");
    ok (!entry_str (&ctx, 5, "reason"),
        "a target already detaching has no release reason");
    op_reset (&nctx.a);
    gdbmi_session_set_notify (s, NULL, NULL);
    op_reset (&ctx);
    ok (gdbmi_session_attach (s, A, ranks, pids, 2, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 4, "state", "stopped")
        && entry_is (&ctx, 5, "state", "stopped"),
        "attach both ranks again");

    op_reset (&ctx);
    ok (gdbmi_session_detach (s, match, (void *)A, NULL, 0, op_cb, &ctx) == 0
        && gdbmi_session_detach (s, match, (void *)A, NULL, 0, NULL, NULL) == 0,
        "detach all twice");
    ok (run_until (r, &ctx.done, TIMEOUT)
        && json_array_size (ctx.result) == 2
        && entry_is (&ctx, 4, "state", "detached")
        && entry_is (&ctx, 5, "state", "detached"),
        "both ranks detached");
    ok (target_wait_running (pids[0], true)
        && target_wait_running (pids[1], true),
        "both targets are running");
    ok (gdbmi_session_count (s, A) == 0,
        "no targets are left");

    // a detach of a target that is not attached is ignored
    op_reset (&ctx);
    ok (gdbmi_session_detach (s, match, (void *)A, (int[]){ 9 }, 1,
                              op_cb, &ctx) == 0
        && ctx.done
        && json_array_size (ctx.result) == 0,
        "a detach of an unknown rank is ignored");

    // an attach waits for a detaching target
    struct op_ctx det_ctx = { 0 };
    op_reset (&ctx);
    ok (gdbmi_session_attach (s, A, ranks, pids, 1, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 4, "state", "stopped"),
        "attach rank 4");
    op_reset (&ctx);
    ok (gdbmi_session_detach (s, match, (void *)A, ranks, 1,
                              op_cb, &det_ctx) == 0
        && gdbmi_session_detach (s, match, (void *)A, ranks, 1,
                                 op_cb, &cmd_ctx) == 0
        && cmd_ctx.done
        && json_array_size (cmd_ctx.result) == 0,
        "a second detach of a detaching target is ignored");
    op_reset (&cmd_ctx);
    ok (gdbmi_session_attach (s, B, ranks, pids, 1, op_cb, &ctx) == 0
        && !ctx.done,
        "an attach of a detaching target waits");
    ok (run_until (r, &ctx.done, TIMEOUT)
        && det_ctx.done
        && entry_is (&det_ctx, 4, "state", "detached")
        && entry_is (&ctx, 4, "state", "stopped"),
        "the attach completes after the detach");
    ok (gdbmi_session_count (s, B) == 1,
        "the waiting owner owns the target");

    // a detach during an attach takes effect when the attach completes
    op_reset (&ctx);
    op_reset (&det_ctx);
    op_reset (&nctx.a);
    gdbmi_session_set_notify (s, collect_cb, &nctx.a);
    ok (gdbmi_session_detach (s, match, (void *)B, ranks, 1,
                              op_cb, &det_ctx) == 0
        && gdbmi_session_attach (s, A, ranks, pids, 1, op_cb, &ctx) == 0
        && gdbmi_session_detach (s, match, (void *)A, ranks, 1,
                                 op_cb, &cmd_ctx) == 0
        && cmd_ctx.done
        && json_array_size (cmd_ctx.result) == 0,
        "detach rank 4 while an attach waits on it");
    op_reset (&cmd_ctx);
    ok (run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 4, "state", "stopped"),
        "the waiting attach completes");
    for (int i = 0; i < 100 && gdbmi_session_count (s, NULL) > 0; i++) {
        bool never = false;
        run_until (r, &never, 0.05);
    }
    ok (gdbmi_session_count (s, NULL) == 0
        && entry_is (&nctx.a, 4, "state", "detached"),
        "the target is detached once attached, and its owner is told");
    gdbmi_session_set_notify (s, NULL, NULL);
    op_reset (&nctx.a);
    op_reset (&det_ctx);
    ok (target_wait_running (pids[0], true),
        "the target is running");

    // destroy with an attach outstanding
    op_reset (&ctx);
    ok (gdbmi_session_attach (s, A, ranks, pids, 2, op_cb, &ctx) == 0,
        "attach again");
    lives_ok ({gdbmi_session_destroy (s);},
        "gdbmi_session_destroy with an attach outstanding doesn't crash");
    ok (!ctx.done,
        "the attach callback was not called");

    op_reset (&ctx);
    target_stop (pids[0]);
    target_stop (pids[1]);
}

// Return the string 'key' of element 'i' of array 'a', or NULL.
static const char *at (json_t *a, size_t i, const char *key)
{
    return json_string_value (json_object_get (json_array_get (a, i), key));
}

static void test_combine (void)
{
    json_t *in;
    json_t *out;
    json_t *more;

    errno = 0;
    ok (gdbmi_session_combine (NULL) == NULL && errno == EINVAL,
        "gdbmi_session_combine (NULL) fails with EINVAL");

    in = json_pack ("[{s:i s:s s:s s:{s:s}},"
                    " {s:i s:s s:s s:{s:s}},"
                    " {s:i s:s s:s s:{s:s}},"
                    " {s:i s:s s:s}]",
                    "rank", 0, "state", "stopped", "class", "done",
                      "result", "value", "1",
                    "rank", 2, "state", "stopped", "class", "done",
                      "result", "value", "2",
                    "rank", 1, "state", "stopped", "class", "done",
                      "result", "value", "1",
                    "rank", 3, "state", "detached", "error", "not attached");
    if (!in)
        BAIL_OUT ("json_pack failed");
    out = gdbmi_session_combine (in);
    ok (out != NULL && json_array_size (out) == 3,
        "results equal except for rank are combined");
    ok (out
        && json_object_size (json_array_get (out, 0)) == 4
        && streq (at (out, 0, "class"), "done"),
        "a combined result keeps its other keys");
    ok (out
        && streq (at (out, 0, "ranks"), "0-1")
        && !json_object_get (json_array_get (out, 0), "rank"),
        "the combined result has ranks 0-1 and no rank");
    ok (out
        && streq (at (out, 1, "ranks"), "2")
        && streq (at (out, 2, "ranks"), "3"),
        "different results keep their own ranks, in order");

    // combined results of two job shells can be combined again
    more = json_pack ("[{s:s s:s s:s s:{s:s}}]",
                      "ranks", "4-5",
                      "state", "stopped",
                      "class", "done",
                      "result", "value", "1");
    if (!more || json_array_extend (more, out) < 0)
        BAIL_OUT ("json_pack failed");
    json_decref (out);
    out = gdbmi_session_combine (more);
    ok (out != NULL
        && json_array_size (out) == 3
        && streq (at (out, 0, "ranks"), "0-1,4-5"),
        "results with ranks are combined again");
    json_decref (more);
    json_decref (out);

    more = json_pack ("[{s:s}]", "state", "stopped");
    errno = 0;
    ok (gdbmi_session_combine (more) == NULL && errno == EPROTO,
        "a result without rank or ranks fails with EPROTO");
    json_decref (more);
    json_decref (in);
}

static json_t *result (int rank, const char *state)
{
    json_t *o;

    if (!(o = json_pack ("{s:i s:s}", "rank", rank, "state", state)))
        BAIL_OUT ("json_pack failed");
    return o;
}

static int add (struct gdbmi_combiner *c, int rank, const char *state)
{
    json_t *o = result (rank, state);
    int rc = gdbmi_combiner_add (c, o);
    json_decref (o);
    return rc;
}

static void test_combiner (void)
{
    struct gdbmi_combiner *c;
    json_t *out;
    json_t *o;

    if (!(c = gdbmi_combiner_create ()))
        BAIL_OUT ("gdbmi_combiner_create failed");
    errno = 0;
    o = json_pack ("{s:s}", "state", "stopped");
    ok (gdbmi_combiner_add (c, o) < 0 && errno == EINVAL,
        "gdbmi_combiner_add of a result without rank fails with EINVAL");
    json_decref (o);
    out = gdbmi_combiner_take (c);
    ok (out != NULL && json_array_size (out) == 0,
        "gdbmi_combiner_take of an empty combiner returns an empty array");
    json_decref (out);

    // each rank goes running, then stopped
    ok (add (c, 0, "running") == 0
        && add (c, 1, "running") == 0
        && add (c, 0, "stopped") == 0
        && add (c, 2, "running") == 0
        && add (c, 1, "stopped") == 0
        && add (c, 2, "stopped") == 0
        && gdbmi_combiner_count (c) == 2,
        "interleaved results of three ranks combine into two");
    out = gdbmi_combiner_take (c);
    ok (out != NULL
        && json_array_size (out) == 2
        && streq (at (out, 0, "state"), "running")
        && streq (at (out, 0, "ranks"), "0-2")
        && streq (at (out, 1, "state"), "stopped")
        && streq (at (out, 1, "ranks"), "0-2")
        && !json_object_get (json_array_get (out, 0), "rank"),
        "the combined results keep the order of each rank");
    json_decref (out);
    ok (gdbmi_combiner_count (c) == 0,
        "take empties the combiner");

    // a rank that returns to an earlier state must not join it
    ok (add (c, 0, "running") == 0
        && add (c, 0, "stopped") == 0,
        "a rank can go running, then stopped");
    errno = 0;
    ok (add (c, 0, "running") < 0 && errno == EAGAIN,
        "a rank that goes running again fails with EAGAIN");
    errno = 0;
    ok (add (c, 0, "stopped") < 0 && errno == EAGAIN,
        "a rank repeating its last result fails with EAGAIN");
    ok (add (c, 1, "running") == 0 && gdbmi_combiner_count (c) == 2,
        "another rank may still join an earlier result");
    out = gdbmi_combiner_take (c);
    ok (out != NULL
        && streq (at (out, 0, "ranks"), "0-1")
        && streq (at (out, 1, "ranks"), "0"),
        "the results are those added before EAGAIN");
    json_decref (out);
    ok (add (c, 0, "running") == 0,
        "after take, the rank can be added again");
    gdbmi_combiner_destroy (c);
}

int main (int argc, char **argv)
{
    flux_reactor_t *r;

    plan (NO_PLAN);

    if (!(r = flux_reactor_create (0)))
        BAIL_OUT ("flux_reactor_create failed");
    test_badargs (r);
    test_combine ();
    test_combiner ();
    if (debug_test_ok ())
        test_session (r);
    else
        diag ("skipping remaining tests: need gdb >= 9.1 and ptrace access");
    flux_reactor_destroy (r);
    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
