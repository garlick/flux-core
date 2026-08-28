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

#include <flux/core.h>

#include "src/common/libtap/tap.h"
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

struct ctx {
    flux_reactor_t *r;
    int ready_called;
    int ready_err;
    int timed_out;
};

static void ready_cb (struct mi_driver *d, int err, void *arg)
{
    struct ctx *c = arg;

    c->ready_called++;
    c->ready_err = err;
    flux_reactor_stop (c->r);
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

/* Spawn gdb, run the startup/version-gate sequence, and confirm on_ready fires
 * once with success on this (>= 9.1) gdb, then tear down cleanly. */
static void test_startup (void)
{
    flux_reactor_t *r;
    flux_watcher_t *tmo;
    struct mi_driver *d;
    mi_driver_ops_t ops = { .on_ready = ready_cb };
    struct ctx c;
    int rc;

    memset (&c, 0, sizeof (c));
    ok ((r = flux_reactor_create (0)) != NULL,
        "flux_reactor_create");
    c.r = r;

    /* Watchdog: guarantee the test cannot hang if on_ready never fires. */
    ok ((tmo = flux_timer_watcher_create (r, 30., 0., timeout_cb, &c)) != NULL,
        "create watchdog timer");
    flux_watcher_start (tmo);

    ok ((d = mi_driver_create (r, getpid (), &ops, &c)) != NULL,
        "mi_driver_create spawns gdb");
    ok (mi_driver_pid (d) == getpid (),
        "mi_driver_pid returns the recorded target pid");

    rc = flux_reactor_run (r, 0);
    ok (rc >= 0,
        "flux_reactor_run returned without error");
    ok (c.timed_out == 0,
        "startup completed before the watchdog fired");
    ok (c.ready_called == 1,
        "on_ready fired exactly once");
    ok (c.ready_err == 0,
        "on_ready reported success (gdb >= %d.%d)", GDB_MIN_MAJOR,
        GDB_MIN_MINOR);

    mi_driver_destroy (d);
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

    skip (!gdb_usable (), 8, "no usable gdb (>= %d.%d) found in PATH",
          GDB_MIN_MAJOR, GDB_MIN_MINOR);
    test_startup ();
    end_skip;

    done_testing ();
    return 0;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
