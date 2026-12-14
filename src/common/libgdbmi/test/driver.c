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
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <jansson.h>
#include <flux/core.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "src/common/libgdbmi/driver.h"
#include "util.h"

#define TIMEOUT 30.

struct ctx {
    flux_reactor_t *r;
    struct gdbmi_driver *d;
    enum gdbmi_driver_state want;
    bool reached;
    bool destroy_on_state;
    int nstates;
    bool result_done;
    const char *result_class;
    json_t *result;
    int result_errno;
    char exit_code[16];
    char *console;
    char *output;           // console output reported by on_output
    int noutput;
    bool output_before_state;
};

static void output_cb (struct gdbmi_driver *d, void *arg)
{
    struct ctx *ctx = arg;
    const char *console = gdbmi_driver_output (d);
    size_t len = ctx->output ? strlen (ctx->output) : 0;
    char *s;

    ctx->noutput++;
    if (gdbmi_driver_state (d) == GDBMI_DRIVER_RUNNING)
        ctx->output_before_state = true;
    if ((s = realloc (ctx->output, len + strlen (console) + 1))) {
        strcpy (s + len, console);
        ctx->output = s;
    }
}

static void async_cb (struct gdbmi_driver *d,
                      const struct gdbmi_record *rec,
                      void *arg)
{
    struct ctx *ctx = arg;
    const char *code;

    if (gdbmi_record_type (rec) == GDBMI_RECORD_EXEC
        && json_unpack (gdbmi_record_results (rec), "{s:s}", "exit-code", &code)
           == 0)
        snprintf (ctx->exit_code, sizeof (ctx->exit_code), "%s", code);
}

static void state_cb (struct gdbmi_driver *d, void *arg)
{
    struct ctx *ctx = arg;

    ctx->nstates++;
    if (gdbmi_driver_state (d) == ctx->want)
        ctx->reached = true;
    if (ctx->destroy_on_state) {
        gdbmi_driver_destroy (d);
        ctx->d = NULL;
        ctx->reached = true;
    }
}

static bool wait_state (struct ctx *ctx, enum gdbmi_driver_state state)
{
    ctx->want = state;
    ctx->reached = (gdbmi_driver_state (ctx->d) == state);
    return run_until (ctx->r, &ctx->reached, TIMEOUT);
}

static void result_cb (struct gdbmi_driver *d,
                       const struct gdbmi_record *rec,
                       void *arg)
{
    struct ctx *ctx = arg;

    ctx->result_done = true;
    ctx->result_errno = rec ? 0 : errno;
    ctx->result_class = rec ? gdbmi_record_class (rec) : NULL;
    json_decref (ctx->result);
    ctx->result = rec ? json_incref (gdbmi_record_results (rec)) : NULL;
    free (ctx->console);
    ctx->console = rec ? strdup (gdbmi_driver_output (d)) : NULL;
    if (ctx->result_class)
        ctx->result_class = streq (ctx->result_class, "done") ? "done"
                          : streq (ctx->result_class, "running") ? "running"
                          : "error";
}

static bool command (struct ctx *ctx, const char *mi, double timeout)
{
    ctx->result_done = false;
    if (gdbmi_driver_command (ctx->d, mi, timeout, result_cb, ctx) < 0) {
        diag ("%s: %s", mi, strerror (errno));
        return false;
    }
    return run_until (ctx->r, &ctx->result_done, TIMEOUT);
}

static void ctx_init (struct ctx *ctx, flux_reactor_t *r, pid_t pid)
{
    struct gdbmi_driver_ops ops = {
        .on_state = state_cb,
        .on_async = async_cb,
        .on_output = output_cb,
    };

    memset (ctx, 0, sizeof (*ctx));
    ctx->r = r;
    if (!(ctx->d = gdbmi_driver_create (r, pid, &ops, ctx)))
        BAIL_OUT ("gdbmi_driver_create failed");
}

static void ctx_fini (struct ctx *ctx)
{
    gdbmi_driver_destroy (ctx->d);
    json_decref (ctx->result);
    free (ctx->console);
    free (ctx->output);
}

static void test_badargs (flux_reactor_t *r)
{
    struct gdbmi_driver_ops ops = { .on_state = state_cb };

    errno = 0;
    ok (gdbmi_driver_create (NULL, 1, &ops, NULL) == NULL && errno == EINVAL,
        "gdbmi_driver_create r=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_driver_create (r, 0, &ops, NULL) == NULL && errno == EINVAL,
        "gdbmi_driver_create pid=0 fails with EINVAL");
    errno = 0;
    ok (gdbmi_driver_create (r, 1, NULL, NULL) == NULL && errno == EINVAL,
        "gdbmi_driver_create ops=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_driver_command (NULL, "-foo", 0., NULL, NULL) < 0
        && errno == EINVAL,
        "gdbmi_driver_command d=NULL fails with EINVAL");
    errno = 0;
    ok (gdbmi_driver_detach (NULL) < 0 && errno == EINVAL,
        "gdbmi_driver_detach d=NULL fails with EINVAL");
    lives_ok ({gdbmi_driver_destroy (NULL);},
        "gdbmi_driver_destroy d=NULL doesn't crash");
    is (gdbmi_driver_state_string (GDBMI_DRIVER_STOPPED), "stopped",
        "gdbmi_driver_state_string works");
    is (gdbmi_driver_state_string (99), "unknown",
        "gdbmi_driver_state_string returns unknown for a bad state");
}

/* Continue and interrupt act on all threads of the target.
 */
static void test_run_control (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    ok (gdbmi_driver_state (ctx.d) == GDBMI_DRIVER_ATTACHING,
        "state is attaching after create");
    errno = 0;
    ok (gdbmi_driver_command (ctx.d, "-thread-info", 0., NULL, NULL) < 0
        && errno == EAGAIN,
        "gdbmi_driver_command fails with EAGAIN while attaching");
    ok (wait_state (&ctx, GDBMI_DRIVER_STOPPED),
        "state becomes stopped");
    ok (gdbmi_driver_pid (ctx.d) == pid,
        "gdbmi_driver_pid returns the target pid");
    ok (!target_is_running (pid),
        "target is stopped");

    ok (command (&ctx, "-thread-info", 0.)
        && streq (ctx.result_class, "done")
        && json_array_size (json_object_get (ctx.result, "threads")) == 2,
        "-thread-info lists two threads");
    ok (command (&ctx, "-stack-list-frames", 0.)
        && streq (ctx.result_class, "done"),
        "-stack-list-frames works on the stopped target");

    ok (command (&ctx, "-exec-continue", 0.)
        && streq (ctx.result_class, "running"),
        "-exec-continue returns ^running");
    ok (wait_state (&ctx, GDBMI_DRIVER_RUNNING),
        "state becomes running");
    ok (target_wait_running (pid, true),
        "target is running");
    ok (command (&ctx, "-stack-list-frames", 0.)
        && streq (ctx.result_class, "error"),
        "-stack-list-frames fails on the running target");

    ok (ctx.noutput == 0,
        "output written while attaching is not reported");
    ok (command (&ctx, "-exec-interrupt", 0.)
        && streq (ctx.result_class, "done"),
        "-exec-interrupt returns ^done");
    ok (wait_state (&ctx, GDBMI_DRIVER_STOPPED),
        "state becomes stopped");
    ok (ctx.output && strstr (ctx.output, "SIGINT"),
        "output written while no command is pending is reported");
    ok (ctx.output_before_state,
        "it is reported before the state change that follows it");
    ok (ctx.console && !strstr (ctx.console, "SIGINT"),
        "it is not part of the output of a command");
    ok (!target_is_running (pid),
        "target is stopped");
    ok (gdbmi_driver_reason (ctx.d) == NULL,
        "an interrupted target has no stop reason");

    ok (command (&ctx, "-interpreter-exec console \"info threads\"", 0.)
        && streq (ctx.result_class, "done")
        && ctx.console
        && strstr (ctx.console, "Target Id"),
        "console output of a CLI command is captured");
    ok (command (&ctx, "-thread-info", 0.)
        && ctx.console
        && streq (ctx.console, ""),
        "an MI command has no console output");

    ok (command (&ctx, "-break-insert debug_tick", 0.)
        && streq (ctx.result_class, "done"),
        "-break-insert debug_tick works");
    // the breakpoint may be hit before -exec-continue returns, so watch
    // for the stop from the start
    ctx.want = GDBMI_DRIVER_STOPPED;
    ctx.reached = false;
    ctx.nstates = 0;
    ok (command (&ctx, "-exec-continue", 0.)
        && run_until (ctx.r, &ctx.reached, TIMEOUT)
        && ctx.nstates == 2,
        "target stops at the breakpoint after -exec-continue");
    ok (gdbmi_driver_reason (ctx.d) != NULL
        && strstarts (gdbmi_driver_reason (ctx.d),
                      "breakpoint 1 in debug_tick"),
        "stop reason is %s", gdbmi_driver_reason (ctx.d));

    // a watchpoint stop names the watchpoint and the change in value
    ok (command (&ctx, "-break-delete 1", 0.)
        && streq (ctx.result_class, "done")
        && command (&ctx, "-break-watch debug_counter", 0.)
        && streq (ctx.result_class, "done"),
        "-break-watch debug_counter works");
    ctx.want = GDBMI_DRIVER_STOPPED;
    ctx.reached = false;
    ctx.nstates = 0;
    ok (command (&ctx, "-exec-continue", 0.)
        && run_until (ctx.r, &ctx.reached, TIMEOUT)
        && gdbmi_driver_reason (ctx.d) != NULL
        && strstarts (gdbmi_driver_reason (ctx.d), "watchpoint 2 (")
        && strstr (gdbmi_driver_reason (ctx.d), " -> "),
        "stop reason is %s", gdbmi_driver_reason (ctx.d));

    ctx_fini (&ctx);
    target_stop (pid);
}

/* Detach removes breakpoints and resumes the target.
 */
static void test_detach (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;
    int status;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    ok (command (&ctx, "-break-insert debug_tick", 0.)
        && streq (ctx.result_class, "done"),
        "-break-insert debug_tick works");
    ok (gdbmi_driver_detach (ctx.d) == 0,
        "gdbmi_driver_detach works");
    ok (gdbmi_driver_state (ctx.d) == GDBMI_DRIVER_DETACHING,
        "state is detaching");
    errno = 0;
    ok (gdbmi_driver_command (ctx.d, "-thread-info", 0., NULL, NULL) < 0
        && errno == ENOTCONN,
        "gdbmi_driver_command fails with ENOTCONN while detaching");
    ok (wait_state (&ctx, GDBMI_DRIVER_DETACHED),
        "state becomes detached");
    ok (gdbmi_driver_gdb_pid (ctx.d) < 0
        || kill (gdbmi_driver_gdb_pid (ctx.d), 0) < 0,
        "gdb has exited");
    ok (target_wait_running (pid, true) && waitpid (pid, &status, WNOHANG) == 0,
        "target is running after hitting the removed breakpoint");
    ctx_fini (&ctx);
    target_stop (pid);
}

/* A task stopped by SIGSTOP, as in exec, runs after detach.
 */
static void test_detach_stopped (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;
    int status;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    kill (pid, SIGSTOP);
    ok (target_wait_running (pid, false),
        "target is stopped by SIGSTOP");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    ok (gdbmi_driver_detach (ctx.d) == 0
        && wait_state (&ctx, GDBMI_DRIVER_DETACHED),
        "detach works");
    ok (target_wait_running (pid, true) && waitpid (pid, &status, WNOHANG) == 0,
        "target stopped by SIGSTOP is running after detach");
    ctx_fini (&ctx);
    target_stop (pid);
}

/* Detach while a command is outstanding completes the command first.
 */
static void test_detach_pending (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    ok (gdbmi_driver_command (ctx.d, "-thread-info", 0., result_cb, &ctx) == 0
        && gdbmi_driver_detach (ctx.d) == 0,
        "detach immediately after sending a command");
    ok (wait_state (&ctx, GDBMI_DRIVER_DETACHED),
        "state becomes detached");
    ok (ctx.result_done && streq (ctx.result_class, "done"),
        "the outstanding command completed");
    ctx_fini (&ctx);
    target_stop (pid);
}

/* If gdb dies, outstanding commands fail and the state becomes failed.
 */
static void test_gdb_killed (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    kill (gdbmi_driver_gdb_pid (ctx.d), SIGSTOP);
    ok (gdbmi_driver_command (ctx.d, "-thread-info", 0., result_cb, &ctx) == 0,
        "send a command to the stopped gdb");
    kill (gdbmi_driver_gdb_pid (ctx.d), SIGKILL);
    ok (wait_state (&ctx, GDBMI_DRIVER_FAILED),
        "state becomes failed");
    ok (ctx.result_done && ctx.result_errno == ECONNRESET,
        "the outstanding command failed with ECONNRESET");
    ok (gdbmi_driver_error (ctx.d) != NULL,
        "gdbmi_driver_error is set: %s", gdbmi_driver_error (ctx.d));
    ctx_fini (&ctx);
    target_stop (pid);
}

/* A command timeout fails the command and the driver.
 */
static void test_timeout (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    kill (gdbmi_driver_gdb_pid (ctx.d), SIGSTOP);
    ok (command (&ctx, "-thread-info", 0.1)
        && ctx.result_errno == ETIMEDOUT,
        "a command times out with ETIMEDOUT");
    ok (gdbmi_driver_state (ctx.d) == GDBMI_DRIVER_FAILED,
        "state is failed");
    is (gdbmi_driver_error (ctx.d), "gdb command timed out",
        "gdbmi_driver_error says the command timed out");
    kill (gdbmi_driver_gdb_pid (ctx.d), SIGCONT);
    ctx_fini (&ctx);
    target_stop (pid);
}

static void test_target_exit (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    ok (command (&ctx, "-data-evaluate-expression debug_exit=3", 0.)
        && streq (ctx.result_class, "done"),
        "tell the target to exit");
    ok (command (&ctx, "-exec-continue", 0.),
        "continue the target");
    ok (wait_state (&ctx, GDBMI_DRIVER_EXITED),
        "state becomes exited when the target exits");
    is (ctx.exit_code, "03",
        "exit code 3 was reported");
    is (gdbmi_driver_reason (ctx.d), "exit code 3",
        "stop reason is exit code 3");
    ok (gdbmi_driver_detach (ctx.d) == 0
        && wait_state (&ctx, GDBMI_DRIVER_DETACHED),
        "detach works after the target exits");
    ctx_fini (&ctx);
}

static void test_target_kill (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    if (!wait_state (&ctx, GDBMI_DRIVER_STOPPED))
        BAIL_OUT ("attach failed");
    ok (command (&ctx, "-interpreter-exec console \"kill\"", 0.)
        && streq (ctx.result_class, "done"),
        "kill the stopped target");
    ok (wait_state (&ctx, GDBMI_DRIVER_EXITED),
        "state becomes exited when gdb kills the target");
    is (gdbmi_driver_reason (ctx.d), "killed by SIGKILL",
        "stop reason is killed by SIGKILL");
    ok (gdbmi_driver_detach (ctx.d) == 0
        && wait_state (&ctx, GDBMI_DRIVER_DETACHED),
        "detach works after the target is killed");
    ctx_fini (&ctx);
    target_stop (pid);
}

static void test_attach_fail (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    target_stop (pid);
    ctx_init (&ctx, r, pid);
    ok (wait_state (&ctx, GDBMI_DRIVER_FAILED),
        "attach to a nonexistent pid fails");
    ok (gdbmi_driver_error (ctx.d)
        && strstr (gdbmi_driver_error (ctx.d), "ptrace"),
        "gdbmi_driver_error has the gdb error: %s", gdbmi_driver_error (ctx.d));
    ctx_fini (&ctx);
}

static void test_destroy_in_callback (flux_reactor_t *r)
{
    struct ctx ctx;
    pid_t pid;

    if ((pid = target_start ()) < 0)
        BAIL_OUT ("could not start target");
    ctx_init (&ctx, r, pid);
    ctx.destroy_on_state = true;
    ok (run_until (r, &ctx.reached, TIMEOUT) && ctx.d == NULL,
        "gdbmi_driver_destroy can be called from the state callback");
    ok (ctx.nstates == 1,
        "no callbacks were made after destroy");
    ctx_fini (&ctx);
    target_stop (pid);
}

int main (int argc, char **argv)
{
    flux_reactor_t *r;

    plan (NO_PLAN);

    if (!(r = flux_reactor_create (0)))
        BAIL_OUT ("flux_reactor_create failed");
    test_badargs (r);
    if (!debug_test_ok ()) {
        diag ("skipping remaining tests: need gdb >= 9.1 and ptrace access");
        goto done;
    }
    test_run_control (r);
    test_detach (r);
    test_detach_stopped (r);
    test_detach_pending (r);
    test_gdb_killed (r);
    test_timeout (r);
    test_target_exit (r);
    test_target_kill (r);
    test_attach_fail (r);
    test_destroy_in_callback (r);
done:
    flux_reactor_destroy (r);
    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
