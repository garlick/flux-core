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
#include "debug/debug_session.h"
#include "util.h"

#define TIMEOUT 30.

struct op_ctx {
    bool done;
    json_t *result;
};

static void op_cb (struct debug_session *s, json_t *result, void *arg)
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

// watch results arrive one target at a time; keep the latest
static void watch_cb (struct debug_session *s, json_t *result, void *arg)
{
    op_cb (s, result, arg);
}

static void test_badargs (flux_reactor_t *r)
{
    struct debug_session *s;
    int rank = 0;

    errno = 0;
    ok (debug_session_create (NULL) == NULL && errno == EINVAL,
        "debug_session_create r=NULL fails with EINVAL");
    if (!(s = debug_session_create (r)))
        BAIL_OUT ("debug_session_create failed");
    errno = 0;
    ok (debug_session_attach (NULL, NULL, NULL, 0, NULL, NULL) < 0
        && errno == EINVAL,
        "debug_session_attach s=NULL fails with EINVAL");
    errno = 0;
    ok (debug_session_attach (s, &rank, NULL, 1, NULL, NULL) < 0
        && errno == EINVAL,
        "debug_session_attach pids=NULL fails with EINVAL");
    errno = 0;
    ok (debug_session_command (s, NULL, 0, NULL, 0., NULL, NULL) < 0
        && errno == EINVAL,
        "debug_session_command mi=NULL fails with EINVAL");
    errno = 0;
    ok (debug_session_detach (s, NULL, 1, NULL, NULL) < 0 && errno == EINVAL,
        "debug_session_detach ranks=NULL n=1 fails with EINVAL");
    errno = 0;
    ok (debug_session_status (NULL, NULL, 0) == NULL && errno == EINVAL,
        "debug_session_status s=NULL fails with EINVAL");
    lives_ok ({debug_session_destroy (NULL);},
        "debug_session_destroy s=NULL doesn't crash");
    debug_session_destroy (s);
}

static void test_session (flux_reactor_t *r)
{
    struct debug_session *s;
    struct op_ctx ctx = { 0 };
    struct op_ctx watch_ctx = { 0 };
    int ranks[] = { 4, 5 };
    pid_t pids[2];
    pid_t bad_pid;
    json_t *status;

    if ((pids[0] = target_start ()) < 0 || (pids[1] = target_start ()) < 0)
        BAIL_OUT ("could not start targets");
    if ((bad_pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    target_stop (bad_pid);
    if (!(s = debug_session_create (r)))
        BAIL_OUT ("debug_session_create failed");

    ok (debug_session_attach (s, ranks, pids, 2, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT),
        "attach to ranks 4-5 completes");
    ok (json_array_size (ctx.result) == 2
        && entry_is (&ctx, 4, "state", "stopped")
        && entry_is (&ctx, 5, "state", "stopped"),
        "both ranks are stopped");

    op_reset (&ctx);
    ok (debug_session_attach (s, ranks, pids, 1, op_cb, &ctx) == 0
        && ctx.done
        && entry_is (&ctx, 4, "state", "stopped"),
        "attach to an attached rank reports its state immediately");

    op_reset (&ctx);
    ok (debug_session_command (s, NULL, 0, "-thread-info", 0., op_cb, &ctx)
            == 0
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
    ok (debug_session_command (s, ranks, 1, "-exec-continue", 0., op_cb, &ctx)
            == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 4, "class", "running"),
        "-exec-continue on rank 4 returns ^running");

    op_reset (&ctx);
    ok (debug_session_command (s, NULL, 0, "-stack-list-frames", 0.,
                               op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT),
        "-stack-list-frames on all ranks completes");
    ok (entry_is (&ctx, 4, "class", "error")
        && entry_is (&ctx, 4, "state", "running"),
        "the running rank returned ^error");
    ok (entry_is (&ctx, 5, "class", "done")
        && entry_is (&ctx, 5, "state", "stopped"),
        "the stopped rank returned ^done");

    op_reset (&ctx);
    ok (debug_session_command (s, NULL, 0, "-data-evaluate-expression 6*7",
                               0., op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && streq (json_string_value (json_object_get (json_object_get (
                                                          entry (&ctx, 5),
                                                          "result"),
                                                      "value")),
                  "42"),
        "-data-evaluate-expression returns a value");

    op_reset (&ctx);
    ok (debug_session_command (s, (int[]){ 9 }, 1, "-thread-info", 0.,
                               op_cb, &ctx) == 0
        && ctx.done
        && entry_is (&ctx, 9, "error", "not attached"),
        "a command to an unknown rank reports not attached");

    // detach rank 5 while a command is outstanding
    op_reset (&ctx);
    struct op_ctx cmd_ctx = { 0 };
    ok (debug_session_command (s, &ranks[1], 1, "-thread-info", 0.,
                               op_cb, &cmd_ctx) == 0
        && debug_session_detach (s, &ranks[1], 1, op_cb, &ctx) == 0,
        "detach rank 5 with a command outstanding");
    ok (run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "detached"),
        "rank 5 detached");
    ok (cmd_ctx.done && entry_is (&cmd_ctx, 5, "class", "done"),
        "the outstanding command completed");
    op_reset (&cmd_ctx);

    status = debug_session_status (s, NULL, 0);
    ok (status && json_array_size (status) == 1,
        "status lists one target after detaching rank 5");
    json_decref (status);

    // console output is returned with a command result
    op_reset (&ctx);
    ok (debug_session_command (s,
                               ranks,
                               1,
                               "-interpreter-exec console \"info threads\"",
                               0.,
                               op_cb,
                               &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_str (&ctx, 4, "console") != NULL
        && strstr (entry_str (&ctx, 4, "console"), "Target Id"),
        "a console command result has console output");

    // the watch callback reports state changes
    op_reset (&ctx);
    op_reset (&watch_ctx);
    debug_session_set_watch (s, watch_cb, &watch_ctx);
    ok (debug_session_command (s, ranks, 1, "-exec-interrupt", 0., NULL, NULL)
        == 0
        && run_until (r, &watch_ctx.done, TIMEOUT)
        && entry_is (&watch_ctx, 4, "state", "stopped"),
        "watch reports that rank 4 is stopped");
    op_reset (&watch_ctx);
    ok (debug_session_command (s, ranks, 1, "-exec-continue", 0., NULL, NULL)
        == 0
        && run_until (r, &watch_ctx.done, TIMEOUT)
        && entry_is (&watch_ctx, 4, "state", "running"),
        "watch reports that rank 4 is running");
    debug_session_set_watch (s, NULL, NULL);
    op_reset (&watch_ctx);

    // attach to a dead pid fails, and the rank may be attached again
    op_reset (&ctx);
    ok (debug_session_attach (s, &ranks[1], &bad_pid, 1, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "failed")
        && entry_str (&ctx, 5, "error") != NULL,
        "attach to an exited pid fails: %s", entry_str (&ctx, 5, "error"));
    op_reset (&ctx);
    ok (debug_session_attach (s, &ranks[1], &pids[1], 1, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "stopped"),
        "rank 5 can be attached again after a failure");

    // release detaches targets that have an operation in progress
    op_reset (&ctx);
    ok (debug_session_detach (s, &ranks[1], 1, op_cb, &ctx) == 0
        && debug_session_release (s) == 1,
        "release counts only targets that are not already detaching");
    ok (run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 5, "state", "detached"),
        "the pending detach completes");
    status = NULL;
    for (int i = 0; i < 100; i++) {
        bool never = false;
        json_decref (status);
        run_until (r, &never, 0.05);
        if ((status = debug_session_status (s, NULL, 0))
            && json_array_size (status) == 0)
            break;
    }
    ok (status && json_array_size (status) == 0,
        "rank 4 is detached after release");
    json_decref (status);
    op_reset (&ctx);
    ok (debug_session_attach (s, ranks, pids, 2, op_cb, &ctx) == 0
        && run_until (r, &ctx.done, TIMEOUT)
        && entry_is (&ctx, 4, "state", "stopped")
        && entry_is (&ctx, 5, "state", "stopped"),
        "attach both ranks again");

    op_reset (&ctx);
    ok (debug_session_detach (s, NULL, 0, op_cb, &ctx) == 0
        && debug_session_detach (s, NULL, 0, NULL, NULL) == 0,
        "detach all twice");
    ok (run_until (r, &ctx.done, TIMEOUT)
        && json_array_size (ctx.result) == 2
        && entry_is (&ctx, 4, "state", "detached")
        && entry_is (&ctx, 5, "state", "detached"),
        "both ranks detached");
    usleep (100000);
    ok (target_is_running (pids[0]) && target_is_running (pids[1]),
        "both targets are running");
    status = debug_session_status (s, NULL, 0);
    ok (status && json_array_size (status) == 0,
        "status lists no targets");
    json_decref (status);

    // destroy with an attach outstanding
    op_reset (&ctx);
    ok (debug_session_attach (s, ranks, pids, 2, op_cb, &ctx) == 0,
        "attach again");
    lives_ok ({debug_session_destroy (s);},
        "debug_session_destroy with an attach outstanding doesn't crash");
    ok (!ctx.done,
        "the attach callback was not called");

    op_reset (&ctx);
    target_stop (pids[0]);
    target_stop (pids[1]);
}

int main (int argc, char **argv)
{
    flux_reactor_t *r;

    plan (NO_PLAN);

    if (!(r = flux_reactor_create (0)))
        BAIL_OUT ("flux_reactor_create failed");
    test_badargs (r);
    if (debug_test_ok ())
        test_session (r);
    else
        diag ("skipping remaining tests: need gdb >= 9.1 and ptrace access");
    flux_reactor_destroy (r);
    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
