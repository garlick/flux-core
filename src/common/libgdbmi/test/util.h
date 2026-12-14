/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef HAVE_GDBMI_TEST_UTIL_H
#define HAVE_GDBMI_TEST_UTIL_H

#include <sys/types.h>
#include <flux/core.h>

/* Return true if gdb >= 9.1 is in PATH and this process may ptrace
 * its children.
 */
bool debug_test_ok (void);

/* Fork a two-threaded process that calls debug_tick() in a loop, and wait
 * until it is ready to be attached to.  It exits with status N once a
 * debugger sets debug_exit to N.
 */
pid_t target_start (void);

// Kill and reap the target.  Return its wait status.
int target_stop (pid_t pid);

// Return true if the target is not stopped by a signal or ptrace.
bool target_is_running (pid_t pid);

// Wait up to 5s for target_is_running() to return 'running'.
bool target_wait_running (pid_t pid, bool running);

/* Run the reactor until *flag becomes true or timeout seconds elapse.
 * Return true if *flag became true.
 */
bool run_until (flux_reactor_t *r, bool *flag, double timeout);

#endif /* !HAVE_GDBMI_TEST_UTIL_H */

// vi:ts=4 sw=4 expandtab
