/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* gdbmi-target - a multi-threaded process for the debugger tests to attach to
 *
 * Usage: gdbmi-target [--name] [--split]
 *
 * Allows any process to ptrace it, writes one byte to stdout once the
 * worker thread is running, then calls debug_tick() in a loop from both
 * threads.  Exits with status N once a debugger sets debug_exit to N.
 * With --name, the worker thread is named "worker", and the main thread is
 * named "target-RANK" after its task rank.  With --split, the main thread
 * of tasks with odd ranks loops in odd_wait() instead of main().
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <pthread.h>
#ifdef HAVE_SYS_PRCTL_H
#include <sys/prctl.h>
#endif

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

void odd_wait (void)
{
    while (!debug_exit) {
        debug_tick ();
        usleep (10000);
    }
}

int main (int argc, char *argv[])
{
    pthread_t t;
    const char *rank = getenv ("FLUX_TASK_RANK");
    int split = 0;

#ifdef PR_SET_PTRACER
    (void)prctl (PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
    if (pthread_create (&t, NULL, worker, NULL) != 0)
        return 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp (argv[i], "--name") == 0) {
            char name[16];

            snprintf (name, sizeof (name), "target-%s", rank ? rank : "0");
#if HAVE_PTHREAD_SETNAME_NP_WITH_TID
            (void)pthread_setname_np (pthread_self (), name);
            (void)pthread_setname_np (t, "worker");
#endif
        }
        else if (strcmp (argv[i], "--split") == 0)
            split = 1;
    }
    if (write (STDOUT_FILENO, "x", 1) != 1)
        return 1;
    if (split && rank && atoi (rank) % 2 == 1)
        odd_wait ();
    while (!debug_exit) {
        debug_tick ();
        usleep (10000);
    }
    return debug_exit;
}

// vi:ts=4 sw=4 expandtab
