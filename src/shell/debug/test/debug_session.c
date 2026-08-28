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
#include "debug/debug_session.h"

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

/* Fork a toy target that parks in pause() for a driver to attach to.  Under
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

struct group_ctx {
    flux_reactor_t *r;
    int called;
    json_t *result;             /* incref'd snapshot for inspection */
};

static void group_cb (struct debug_session *s, json_t *result, void *arg)
{
    struct group_ctx *g = arg;

    g->called++;
    g->result = json_incref (result);
    flux_reactor_stop (g->r);
}

static int timed_out;

static void timeout_cb (flux_reactor_t *r,
                        flux_watcher_t *w,
                        int revents,
                        void *arg)
{
    timed_out = 1;
    flux_reactor_stop (r);
}

/* Find the {rank,...} entry for `rank` in a result array. */
static json_t *result_find (json_t *result, int rank)
{
    size_t i;
    json_t *o;

    json_array_foreach (result, i, o) {
        int r;
        if (json_unpack (o, "{s:i}", "rank", &r) == 0 && r == rank)
            return o;
    }
    return NULL;
}

/* A command result entry that is ^done on a stopped target with frames. */
static int entry_done_with_stack (json_t *entry)
{
    const char *cls = NULL;
    const char *state = NULL;
    json_t *result = NULL;
    json_t *stack;

    if (!entry
        || json_unpack (entry, "{s:s s:s s:o}",
                        "class", &cls,
                        "state", &state,
                        "result", &result) < 0)
        return 0;
    if (!streq (cls, "done") || !streq (state, "stopped"))
        return 0;
    stack = json_object_get (result, "stack");
    return stack && json_is_array (stack) && json_array_size (stack) > 0;
}

/* A status entry that reports attached and stopped. */
static int entry_attached_stopped (json_t *entry)
{
    int attached = 0;
    const char *state = NULL;

    if (!entry
        || json_unpack (entry, "{s:b s:s}",
                        "attached", &attached,
                        "state", &state) < 0)
        return 0;
    return attached && streq (state, "stopped");
}

/* Reset the group context and submit-ready it for the next op. */
static void group_reset (struct group_ctx *g, flux_reactor_t *r)
{
    if (g->result)
        json_decref (g->result);
    g->result = NULL;
    g->called = 0;
    g->r = r;
}

/* Poll a rank's status until it reaches `want` state, driving the reactor so
 * gdb's exec async records (running / stopped) are processed.  The interrupt /
 * resume transition is observable via debug_session_status
 * (mi_driver_is_stopped), but arrives after the command ^result, so the test
 * must let it settle.  The 30s watchdog backstops a transition that never
 * happens. */
struct wait_ctx {
    struct debug_session *s;
    int rank;
    const char *want;
    int matched;
};

static void wait_cb (flux_reactor_t *r,
                     flux_watcher_t *w,
                     int revents,
                     void *arg)
{
    struct wait_ctx *wc = arg;
    json_t *st = debug_session_status (wc->s, &wc->rank, 1);
    json_t *e = st ? result_find (st, wc->rank) : NULL;
    const char *state = NULL;

    if (e)
        (void)json_unpack (e, "{s:s}", "state", &state);
    if (state && streq (state, wc->want)) {
        wc->matched = 1;
        flux_reactor_stop (r);
    }
    json_decref (st);
}

static int wait_state (struct debug_session *s,
                       flux_reactor_t *r,
                       int rank,
                       const char *want)
{
    struct wait_ctx wc = { .s = s, .rank = rank, .want = want, .matched = 0 };
    flux_watcher_t *w;

    if (!(w = flux_timer_watcher_create (r, 0.02, 0.05, wait_cb, &wc)))
        return 0;
    flux_watcher_start (w);
    flux_reactor_run (r, 0);
    flux_watcher_destroy (w);
    return wc.matched;
}

/* Attach two toy targets in one group op and confirm the group callback fires
 * exactly once with both ranks attached and stopped (attach yields *stopped). */
static void test_attach (void)
{
    flux_reactor_t *r;
    flux_watcher_t *tmo;
    struct debug_session *s;
    struct group_ctx g;
    pid_t toy0, toy1;
    int ranks[2] = { 0, 1 };
    pid_t pids[2];
    json_t *e0, *e1;
    const char *state = NULL;
    int err = -1;
    int rc;

    memset (&g, 0, sizeof (g));
    timed_out = 0;

    ok ((r = flux_reactor_create (0)) != NULL,
        "flux_reactor_create");
    g.r = r;

    ok ((tmo = flux_timer_watcher_create (r, 30., 0., timeout_cb, NULL)) != NULL,
        "create watchdog timer");
    flux_watcher_start (tmo);

    ok ((toy0 = spawn_toy ()) > 0 && (toy1 = spawn_toy ()) > 0,
        "forked two toy targets parked in pause()");
    pids[0] = toy0;
    pids[1] = toy1;

    ok ((s = debug_session_create (r)) != NULL,
        "debug_session_create");

    ok (debug_session_attach (s, ranks, pids, 2, group_cb, &g) == 0,
        "debug_session_attach of two ranks returns 0");

    rc = flux_reactor_run (r, 0);
    ok (rc >= 0,
        "flux_reactor_run returned without error");
    ok (timed_out == 0,
        "attach group op completed before the watchdog fired");
    ok (g.called == 1,
        "group callback fired exactly once");
    ok (g.result != NULL && json_is_array (g.result)
        && json_array_size (g.result) == 2,
        "result is an array of two per-rank entries");

    ok ((e0 = result_find (g.result, 0)) != NULL
        && (e1 = result_find (g.result, 1)) != NULL,
        "both ranks 0 and 1 are present in the result");

    if (e0 && json_unpack (e0, "{s:s s:i}", "state", &state, "err", &err) == 0)
        ok (err == 0 && state && streq (state, "stopped"),
            "rank 0 attached with err=0 and state=stopped");
    else
        fail ("rank 0 entry did not unpack");

    state = NULL;
    err = -1;
    if (e1 && json_unpack (e1, "{s:s s:i}", "state", &state, "err", &err) == 0)
        ok (err == 0 && state && streq (state, "stopped"),
            "rank 1 attached with err=0 and state=stopped");
    else
        fail ("rank 1 entry did not unpack");

    /* Idempotent re-attach (§6.4): same rank reports state, no new driver. */
    json_decref (g.result);
    memset (&g, 0, sizeof (g));
    g.r = r;
    ok (debug_session_attach (s, ranks, pids, 1, group_cb, &g) == 0,
        "re-attach of an already-attached rank returns 0");
    /* No new driver means nothing to wait on: the op settled synchronously. */
    ok (g.called == 1,
        "re-attach group callback fired once (idempotent, synchronous)");
    ok (g.result != NULL && json_array_size (g.result) == 1,
        "re-attach reported the single targeted rank");

    /* --- command fan-out across all attached ranks (§6.5, unreduced) --- */
    group_reset (&g, r);
    ok (debug_session_command (s, NULL, 0, "-stack-list-frames", 30.,
                               group_cb, &g) == 0,
        "debug_session_command (-stack-list-frames, all ranks) returns 0");
    flux_reactor_run (r, 0);
    ok (g.called == 1,
        "command group callback fired exactly once");
    ok (g.result != NULL && json_array_size (g.result) == 2,
        "command result carries both ranks");
    ok (entry_done_with_stack (result_find (g.result, 0)),
        "rank 0: -stack-list-frames returned ^done with frames");
    ok (entry_done_with_stack (result_find (g.result, 1)),
        "rank 1: -stack-list-frames returned ^done with frames");

    /* --- synchronous status snapshot of all attached ranks --- */
    {
        json_t *st = debug_session_status (s, NULL, 0);
        ok (st != NULL && json_array_size (st) == 2,
            "debug_session_status lists both attached ranks");
        ok (entry_attached_stopped (result_find (st, 0))
            && entry_attached_stopped (result_find (st, 1)),
            "status reports both ranks attached and stopped");
        json_decref (st);
    }

    /* --- targeting a subset returns only that subset --- */
    {
        int one[1] = { 0 };
        json_t *st;

        group_reset (&g, r);
        ok (debug_session_command (s, one, 1, "-stack-list-frames", 30.,
                                   group_cb, &g) == 0,
            "debug_session_command targeting rank 0 only returns 0");
        flux_reactor_run (r, 0);
        ok (g.called == 1 && g.result != NULL
            && json_array_size (g.result) == 1,
            "subset command result carries exactly one rank");
        ok (result_find (g.result, 0) != NULL
            && result_find (g.result, 1) == NULL,
            "subset command result is rank 0 and not rank 1");

        st = debug_session_status (s, one, 1);
        ok (st != NULL && json_array_size (st) == 1
            && result_find (st, 0) != NULL && result_find (st, 1) == NULL,
            "status targeting rank 0 only returns just rank 0");
        json_decref (st);
    }

    /* --- resume / interrupt / detach lifecycle on rank 0 (§3.3, §7.3) --- */
    {
        int sel0[1] = { 0 };
        json_t *st;
        json_t *e0, *e1;
        const char *s0 = NULL;
        const char *s1 = NULL;

        /* Resume rank 0; it runs (blocked in pause()) while rank 1 stays put. */
        group_reset (&g, r);
        ok (debug_session_command (s, sel0, 1, "-exec-continue", 30.,
                                   group_cb, &g) == 0,
            "debug_session_command (-exec-continue on rank 0) returns 0");
        flux_reactor_run (r, 0);
        ok (g.called == 1,
            "resume command callback fired once");
        ok (wait_state (s, r, 0, "running"),
            "rank 0 is running after -exec-continue");

        st = debug_session_status (s, NULL, 0);
        e0 = result_find (st, 0);
        e1 = result_find (st, 1);
        if (e0)
            (void)json_unpack (e0, "{s:s}", "state", &s0);
        if (e1)
            (void)json_unpack (e1, "{s:s}", "state", &s1);
        ok (s0 && streq (s0, "running") && s1 && streq (s1, "stopped"),
            "status shows rank 0 running and rank 1 stopped");
        json_decref (st);

        /* A target-accessing command on the running rank errors (§3.3), never
         * hangs the gather. */
        group_reset (&g, r);
        ok (debug_session_command (s, sel0, 1, "-stack-list-frames", 30.,
                                   group_cb, &g) == 0,
            "debug_session_command on the running rank 0 returns 0");
        flux_reactor_run (r, 0);
        {
            const char *cls = NULL;
            const char *msg = NULL;
            e0 = g.result ? result_find (g.result, 0) : NULL;
            if (e0)
                (void)json_unpack (e0, "{s:s s?s}",
                                   "class", &cls, "msg", &msg);
            ok (g.called == 1 && cls && streq (cls, "error")
                && msg && strstr (msg, "running") != NULL,
                "running rank 0: command errors with a running message (%s)",
                msg ? msg : "");
        }

        /* Interrupt rank 0; it returns to stopped. */
        group_reset (&g, r);
        ok (debug_session_interrupt (s, sel0, 1, group_cb, &g) == 0,
            "debug_session_interrupt (rank 0) returns 0");
        flux_reactor_run (r, 0);
        ok (g.called == 1,
            "interrupt callback fired once");
        ok (wait_state (s, r, 0, "stopped"),
            "rank 0 returns to stopped after interrupt");

        /* Detach rank 0; it leaves the map, rank 1 remains. */
        group_reset (&g, r);
        ok (debug_session_detach (s, sel0, 1, group_cb, &g) == 0,
            "debug_session_detach (rank 0) returns 0");
        ok (g.called == 1,
            "detach callback fired once (synchronous)");
        ok (g.result != NULL && json_array_size (g.result) == 1
            && result_find (g.result, 0) != NULL,
            "detach reported rank 0 done");

        st = debug_session_status (s, NULL, 0);
        ok (st != NULL && json_array_size (st) == 1
            && result_find (st, 0) == NULL && result_find (st, 1) != NULL,
            "after detach, status lists only rank 1");
        json_decref (st);
    }

    json_decref (g.result);
    debug_session_destroy (s);      /* SIGKILLs each gdb; kernel auto-detaches */
    kill (toy0, SIGKILL);
    kill (toy1, SIGKILL);
    waitpid (toy0, NULL, 0);
    waitpid (toy1, NULL, 0);
    flux_watcher_destroy (tmo);
    flux_reactor_destroy (r);
}

/* NULL-arg safety on the API surface exercised in this step. */
static void test_badarg (void)
{
    errno = 0;
    ok (debug_session_create (NULL) == NULL && errno == EINVAL,
        "debug_session_create (NULL reactor) fails with EINVAL");
    errno = 0;
    ok (debug_session_attach (NULL, NULL, NULL, 0, NULL, NULL) == -1
        && errno == EINVAL,
        "debug_session_attach (NULL session) fails with EINVAL");
    debug_session_destroy (NULL);
    pass ("debug_session_destroy (NULL) is a no-op");
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    test_badarg ();

    skip (!gdb_usable (), 39, "no usable gdb (>= %d.%d) found in PATH",
          GDB_MIN_MAJOR, GDB_MIN_MINOR);
    test_attach ();
    end_skip;

    done_testing ();
    return 0;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
