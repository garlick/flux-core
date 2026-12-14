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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#ifdef HAVE_SYS_PRCTL_H
#include <sys/prctl.h>
#endif
#include <pthread.h>
#include <flux/core.h>

#include "src/common/libtap/tap.h"
#include "util.h"

bool debug_test_ok (void)
{
    FILE *fp;
    char line[256];
    unsigned major = 0;
    unsigned minor = 0;
    int scope = 0;

    if ((fp = fopen ("/proc/sys/kernel/yama/ptrace_scope", "r"))) {
        if (fscanf (fp, "%d", &scope) != 1)
            scope = 0;
        fclose (fp);
    }
    if (scope > 1)
        return false;
    if (!(fp = popen ("gdb --version 2>/dev/null", "r")))
        return false;
    if (fgets (line, sizeof (line), fp)) {
        char *p = strrchr (line, ' ');
        if (p && sscanf (p + 1, "%u.%u", &major, &minor) != 2)
            major = 0;
    }
    pclose (fp);
    return major > 9 || (major == 9 && minor >= 1);
}

volatile unsigned long debug_counter;
volatile int debug_exit;

void debug_tick (void)
{
    debug_counter++;
}

static void *worker (void *arg)
{
    for (;;) {
        debug_tick ();
        usleep (10000);
    }
    return NULL;
}

static void target_main (int fd)
{
    pthread_t t;

#ifdef PR_SET_PTRACER
    (void)prctl (PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
    if (pthread_create (&t, NULL, worker, NULL) != 0
        || write (fd, "x", 1) != 1)
        _exit (1);
    close (fd);
    while (!debug_exit) {
        debug_tick ();
        usleep (10000);
    }
    _exit (debug_exit);
}

pid_t target_start (void)
{
    int fd[2];
    pid_t pid;
    char c;

    if (pipe (fd) < 0)
        return -1;
    if ((pid = fork ()) < 0) {
        close (fd[0]);
        close (fd[1]);
        return -1;
    }
    if (pid == 0) {
        close (fd[0]);
        target_main (fd[1]);
    }
    close (fd[1]);
    if (read (fd[0], &c, 1) != 1) {
        close (fd[0]);
        (void)target_stop (pid);
        return -1;
    }
    close (fd[0]);
    return pid;
}

int target_stop (pid_t pid)
{
    int status = 0;

    if (pid > 0) {
        kill (pid, SIGKILL);
        if (waitpid (pid, &status, 0) < 0)
            return -1;
    }
    return status;
}

bool target_is_running (pid_t pid)
{
    char path[64];
    char buf[256];
    FILE *fp;
    char *p;
    bool running = false;

    snprintf (path, sizeof (path), "/proc/%d/stat", (int)pid);
    if (!(fp = fopen (path, "r")))
        return false;
    if (fgets (buf, sizeof (buf), fp) && (p = strrchr (buf, ')')))
        running = (p[2] != 't' && p[2] != 'T' && p[2] != 'Z');
    fclose (fp);
    return running;
}

bool target_wait_running (pid_t pid, bool running)
{
    for (int i = 0; i < 50; i++) {
        if (target_is_running (pid) == running)
            return true;
        usleep (100000);
    }
    return false;
}

static void timeout_cb (flux_reactor_t *r,
                        flux_watcher_t *w,
                        int revents,
                        void *arg)
{
    flux_reactor_stop (r);
}

static void prepare_cb (flux_reactor_t *r,
                        flux_watcher_t *w,
                        int revents,
                        void *arg)
{
    bool *flag = arg;

    if (*flag)
        flux_reactor_stop (r);
}

bool run_until (flux_reactor_t *r, bool *flag, double timeout)
{
    flux_watcher_t *prepare;
    flux_watcher_t *timer;

    if (*flag)
        return true;
    prepare = flux_prepare_watcher_create (r, prepare_cb, flag);
    timer = flux_timer_watcher_create (r, timeout, 0., timeout_cb, NULL);
    if (!prepare || !timer)
        BAIL_OUT ("could not create watchers");
    flux_watcher_start (prepare);
    flux_watcher_start (timer);
    (void)flux_reactor_run (r, 0);
    flux_watcher_destroy (prepare);
    flux_watcher_destroy (timer);
    return *flag;
}

// vi:ts=4 sw=4 expandtab
