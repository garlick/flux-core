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
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <jansson.h>

#include <flux/core.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "debug/mi_driver.h"

/* gdb minimum version this driver requires (mi3 first appeared in gdb 9.1). */
#define GDB_MIN_MAJOR 9
#define GDB_MIN_MINOR 1

/* Extract the last "N.N" match from a line (same heuristic as the driver). */
static int parse_version (const char *s, unsigned *major, unsigned *minor)
{
    const char *p;
    int found = 0;

    for (p = s; *p != '\0'; p++) {
        unsigned a, b;
        if (!isdigit ((unsigned char)*p))
            continue;
        if (p != s && isdigit ((unsigned char)p[-1]))
            continue;
        if (sscanf (p, "%u.%u", &a, &b) == 2) {
            *major = a;
            *minor = b;
            found = 1;
        }
    }
    return found ? 0 : -1;
}

/* Probe PATH for a usable gdb (>= 9.1) so the suite skips cleanly on images
 * without gdb or with one too old, and runs for real otherwise. */
static int gdb_usable (void)
{
    FILE *fp;
    char line[256];
    unsigned major = 0, minor = 0;
    int usable = 0;

    if (!(fp = popen ("gdb --version 2>/dev/null", "r")))
        return 0;
    if (fgets (line, sizeof (line), fp) != NULL
        && strstr (line, "GNU gdb") != NULL
        && parse_version (line, &major, &minor) == 0) {
        if (major > GDB_MIN_MAJOR
            || (major == GDB_MIN_MAJOR && minor >= GDB_MIN_MINOR))
            usable = 1;
    }
    pclose (fp);
    return usable;
}

/* Fork a toy target that parks in pause() for the driver to attach to.  Under
 * ptrace_scope=1 gdb (a sibling of the toy, both children of this test) may
 * not PTRACE_ATTACH unless the toy opts in, so the toy calls
 * prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY).  A pipe makes the parent wait
 * until that opt-in is in effect, so attach is never racy.  Returns the toy
 * pid, or -1 on failure. */
static pid_t spawn_toy (void)
{
    int sync[2];
    pid_t pid;
    char c;

    if (pipe (sync) < 0)
        return -1;
    if ((pid = fork ()) < 0) {
        close (sync[0]);
        close (sync[1]);
        return -1;
    }
    if (pid == 0) {
        close (sync[0]);
        prctl (PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
        c = 'x';
        if (write (sync[1], &c, 1) < 0)  /* signal: opt-in is in effect */
            _exit (1);
        close (sync[1]);
        for (;;)
            pause ();
        _exit (0);
    }
    close (sync[1]);
    if (read (sync[0], &c, 1) < 0) {     /* wait for the toy's opt-in */
        close (sync[0]);
        return -1;
    }
    close (sync[0]);
    return pid;
}

struct ctx {
    flux_reactor_t *r;
    struct mi_driver *d;
    int ready_called;
    int ready_err;
    int stopped_seen;
    int timed_out;
    int attach_done;            /* attach phase over; command phase drives */
};

/* During the attach phase, stop the reactor once both the ready reply and the
 * attach *stopped (which arrives after the -target-attach ^result) are seen.
 * Once the attach phase is over, the per-command callbacks drive the reactor,
 * so async records must not stop it here. */
static void maybe_done (struct ctx *c)
{
    if (!c->attach_done && c->ready_called > 0 && c->stopped_seen > 0)
        flux_reactor_stop (c->r);
}

static void ready_cb (struct mi_driver *d, int err, void *arg)
{
    struct ctx *c = arg;

    c->ready_called++;
    c->ready_err = err;
    if (err)
        flux_reactor_stop (c->r);       /* startup failed: stop now */
    else
        maybe_done (c);
}

static void async_cb (struct mi_driver *d,
                     const struct mi_record *rec,
                     void *arg)
{
    struct ctx *c = arg;

    if (mi_driver_is_stopped (d))
        c->stopped_seen++;
    maybe_done (c);
}

static void timeout_cb (flux_reactor_t *r,
                        flux_watcher_t *w,
                        int revents,
                        void *arg)
{
    struct ctx *c = arg;

    c->timed_out = 1;
    flux_reactor_stop (c->r);
}

/* Per-command result capture; stops the reactor when the command completes. */
struct cmd_ctx {
    flux_reactor_t *r;
    int called;
    int err;                    /* errno when rec == NULL (timeout) */
    char class[32];             /* ^result class ("done"/"error"/"running") */
    int has_stack;              /* results carried a non-empty "stack" array */
    char msg[128];              /* ^error "msg" field, if any */
};

static void cmd_cb (struct mi_driver *d,
                   long token,
                   const struct mi_record *rec,
                   void *arg)
{
    struct cmd_ctx *cc = arg;

    cc->called++;
    if (!rec)
        cc->err = errno;
    else {
        const char *cls = mi_record_class (rec);
        json_t *results = mi_record_results (rec);
        json_t *stack;
        const char *msg = NULL;

        if (cls)
            snprintf (cc->class, sizeof (cc->class), "%s", cls);
        if (results
            && (stack = json_object_get (results, "stack"))
            && json_is_array (stack)
            && json_array_size (stack) > 0)
            cc->has_stack = 1;
        if (results)
            (void)json_unpack (results, "{s:s}", "msg", &msg);
        if (msg)
            snprintf (cc->msg, sizeof (cc->msg), "%s", msg);
    }
    flux_reactor_stop (cc->r);
}

/* Issue one command and run the reactor until its result (or the watchdog). */
static void run_command (struct ctx *c,
                        struct cmd_ctx *cc,
                        const char *mi,
                        double timeout)
{
    memset (cc, 0, sizeof (*cc));
    cc->r = c->r;
    ok (mi_driver_command (c->d, mi, timeout, cmd_cb, cc) >= 0,
        "mi_driver_command %s returns a token", mi);
    flux_reactor_run (c->r, 0);
}

/* Attach the driver to a toy target and confirm the full startup + attach
 * sequence succeeds: on_ready fires with success and the target becomes
 * stopped (§3.3) from the attach *stopped record. */
static void test_attach (void)
{
    flux_reactor_t *r;
    flux_watcher_t *tmo;
    struct mi_driver *d;
    mi_driver_ops_t ops = { .on_ready = ready_cb, .on_async = async_cb };
    struct ctx c;
    struct cmd_ctx cc;
    pid_t toy;
    int rc;

    memset (&c, 0, sizeof (c));
    ok ((r = flux_reactor_create (0)) != NULL,
        "flux_reactor_create");
    c.r = r;

    /* Watchdog: guarantee the test cannot hang if the sequence never completes. */
    ok ((tmo = flux_timer_watcher_create (r, 30., 0., timeout_cb, &c)) != NULL,
        "create watchdog timer");
    flux_watcher_start (tmo);

    ok ((toy = spawn_toy ()) > 0,
        "forked toy target parked in pause()");

    ok ((d = mi_driver_create (r, toy, &ops, &c)) != NULL,
        "mi_driver_create spawns gdb and attaches to the toy");
    c.d = d;
    ok (mi_driver_pid (d) == toy,
        "mi_driver_pid returns the target pid");

    rc = flux_reactor_run (r, 0);
    ok (rc >= 0,
        "flux_reactor_run returned without error");
    ok (c.timed_out == 0,
        "startup + attach completed before the watchdog fired");
    ok (c.ready_called == 1,
        "on_ready fired exactly once");
    ok (c.ready_err == 0,
        "on_ready reported success (attached, gdb >= %d.%d)",
        GDB_MIN_MAJOR, GDB_MIN_MINOR);
    ok (c.stopped_seen > 0,
        "an async *stopped was delivered on_async");
    ok (mi_driver_is_stopped (d),
        "mi_driver_is_stopped true after the attach *stopped");

    /* --- token-correlated commands (§3.5) --- */
    c.attach_done = 1;              /* from here the command cbs drive the loop */

    /* 1. Stopped target: -stack-list-frames returns ^done with a stack. */
    run_command (&c, &cc, "-stack-list-frames", 30.);
    ok (cc.called == 1 && streq (cc.class, "done") && cc.has_stack,
        "-stack-list-frames on a stopped target returns ^done with frames");

    /* 2. Resume: -exec-continue returns ^running. */
    run_command (&c, &cc, "-exec-continue", 30.);
    ok (cc.called == 1 && streq (cc.class, "running"),
        "-exec-continue returns ^running");

    /* 3. Running target: a stack unwind returns the 'is running' error class
     *    (§3.3), not a hang. */
    run_command (&c, &cc, "-stack-list-frames", 30.);
    ok (cc.called == 1 && streq (cc.class, "error")
        && strstr (cc.msg, "running") != NULL,
        "-stack-list-frames on a running target errors (%s)", cc.msg);

    /* 4. Per-command timeout: freeze gdb so it cannot reply and confirm the
     *    timeout path fires exactly once with ETIMEDOUT. */
    kill (mi_driver_gdb_pid (d), SIGSTOP);
    run_command (&c, &cc, "-stack-list-frames", 0.2);
    ok (cc.called == 1 && cc.err == ETIMEDOUT,
        "per-command timeout fires once with ETIMEDOUT");
    kill (mi_driver_gdb_pid (d), SIGCONT);

    mi_driver_destroy (d);          /* detaches gdb; toy resumes */
    kill (toy, SIGKILL);
    waitpid (toy, NULL, 0);
    flux_watcher_destroy (tmo);
    flux_reactor_destroy (r);
}

/* mi_driver_create rejects a NULL reactor. */
static void test_badarg (void)
{
    errno = 0;
    ok (mi_driver_create (NULL, getpid (), NULL, NULL) == NULL
        && errno == EINVAL,
        "mi_driver_create (NULL reactor) fails with EINVAL");
    /* NULL-safe teardown / accessor. */
    mi_driver_destroy (NULL);
    ok (mi_driver_pid (NULL) == -1,
        "mi_driver_pid (NULL) returns -1");
    pass ("mi_driver_destroy (NULL) is a no-op");
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    test_badarg ();

    skip (!gdb_usable (), 19, "no usable gdb (>= %d.%d) found in PATH",
          GDB_MIN_MAJOR, GDB_MIN_MINOR);
    test_attach ();
    end_skip;

    done_testing ();
    return 0;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
