/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* driver - drive one gdb process attached to one target pid
 *
 * gdb runs in all-stop mode with mi-async on.  Execution commands act on
 * every thread of the task and return ^running at once.
 *
 *   ATTACHING --> STOPPED <--> RUNNING
 *                    |            |
 *                    +-> EXITED <-+
 *                          |
 *   any non-terminal ------+--> DETACHING --> DETACHED
 *   any non-terminal ---------------------------> FAILED
 */

#ifndef HAVE_GDBMI_DRIVER_H
#define HAVE_GDBMI_DRIVER_H

#include <sys/types.h>
#include <flux/core.h>

#include "parse.h"

// The states of RFC 55 Target States, plus ATTACHING and DETACHING.
enum gdbmi_driver_state {
    GDBMI_DRIVER_ATTACHING,
    GDBMI_DRIVER_STOPPED,
    GDBMI_DRIVER_RUNNING,
    GDBMI_DRIVER_EXITED,       // target exited, gdb is still running
    GDBMI_DRIVER_DETACHING,
    GDBMI_DRIVER_DETACHED,     // gdb has exited (terminal)
    GDBMI_DRIVER_FAILED,       // see gdbmi_driver_error (terminal)
};
// gdb is killed when a FAILED driver is destroyed.

struct gdbmi_driver;

typedef void (*gdbmi_driver_state_f)(struct gdbmi_driver *d, void *arg);

/* Called with console and log output that gdb wrote while no command was
 * pending, batched for up to 0.1s, and before a state change that follows
 * it.  Output written while attaching or detaching is discarded.
 */
typedef void (*gdbmi_driver_output_f)(struct gdbmi_driver *d, void *arg);

typedef void (*gdbmi_driver_async_f)(struct gdbmi_driver *d,
                                     const struct gdbmi_record *rec,
                                     void *arg);

/* rec is NULL on failure, with errno set to ETIMEDOUT or ECONNRESET.
 */
typedef void (*gdbmi_driver_result_f)(struct gdbmi_driver *d,
                                      const struct gdbmi_record *rec,
                                      void *arg);

struct gdbmi_driver_ops {
    gdbmi_driver_state_f on_state;
    gdbmi_driver_async_f on_async; // optional, used by tests
    gdbmi_driver_output_f on_output; // optional
};

/* Start gdb and attach it to pid.  The state is ATTACHING until gdb has
 * attached and the task has stopped.  Callbacks may call
 * gdbmi_driver_destroy().
 */
struct gdbmi_driver *gdbmi_driver_create (flux_reactor_t *r,
                                          pid_t pid,
                                          const struct gdbmi_driver_ops *ops,
                                          void *arg);

// Kill gdb without detaching.  No further callbacks are made.
void gdbmi_driver_destroy (struct gdbmi_driver *d);

/* Send an MI command.  cb may be NULL.  If timeout > 0 and gdb does not
 * reply in time, cb gets ETIMEDOUT and the driver fails.  Fails with EAGAIN
 * while attaching, or ENOTCONN after detach or failure.
 */
int gdbmi_driver_command (struct gdbmi_driver *d,
                          const char *mi,
                          double timeout,
                          gdbmi_driver_result_f cb,
                          void *arg);

/* Ask gdb to remove breakpoints, detach, and exit, after commands already
 * sent.  gdb is killed if it has not exited after 10 seconds.
 */
int gdbmi_driver_detach (struct gdbmi_driver *d);

enum gdbmi_driver_state gdbmi_driver_state (const struct gdbmi_driver *d);
const char *gdbmi_driver_state_string (enum gdbmi_driver_state state);
const char *gdbmi_driver_error (const struct gdbmi_driver *d);
// Why the task stopped or exited, e.g. "SIGSEGV in foo () at foo.c:42"
const char *gdbmi_driver_reason (const struct gdbmi_driver *d);

/* Console and log output, in the order gdb wrote it, of the command whose
 * result is being handled, or in a gdbmi_driver_output_f callback, the
 * output being reported.  Valid only in those callbacks.  Output beyond
 * 1 MiB is dropped.
 */
const char *gdbmi_driver_output (const struct gdbmi_driver *d);
// for tests
pid_t gdbmi_driver_pid (const struct gdbmi_driver *d);
pid_t gdbmi_driver_gdb_pid (const struct gdbmi_driver *d);

#endif /* !HAVE_GDBMI_DRIVER_H */

// vi:ts=4 sw=4 expandtab
