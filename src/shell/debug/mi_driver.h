/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mi_driver - drive one gdb process attached to one target pid
 *
 * See doc/guide/pdb.rst.
 */

#ifndef HAVE_SHELL_DEBUG_MI_DRIVER_H
#define HAVE_SHELL_DEBUG_MI_DRIVER_H

#include <sys/types.h>
#include <flux/core.h>

#include "mi_parse.h"

enum mi_driver_state {
    MI_DRIVER_ATTACHING,
    MI_DRIVER_STOPPED,
    MI_DRIVER_RUNNING,
    MI_DRIVER_EXITED,       // target exited, gdb is still running
    MI_DRIVER_DETACHING,
    MI_DRIVER_DETACHED,     // gdb has exited (terminal)
    MI_DRIVER_FAILED,       // see mi_driver_error (terminal)
};

struct mi_driver;

typedef void (*mi_driver_state_f)(struct mi_driver *d, void *arg);

typedef void (*mi_driver_async_f)(struct mi_driver *d,
                                  const struct mi_record *rec,
                                  void *arg);

/* rec is NULL on failure, with errno set to ETIMEDOUT or ECONNRESET.
 */
typedef void (*mi_driver_result_f)(struct mi_driver *d,
                                   const struct mi_record *rec,
                                   void *arg);

struct mi_driver_ops {
    mi_driver_state_f on_state;
    mi_driver_async_f on_async; // optional
};

/* Callbacks may call mi_driver_destroy().
 */
struct mi_driver *mi_driver_create (flux_reactor_t *r,
                                    pid_t pid,
                                    const struct mi_driver_ops *ops,
                                    void *arg);

// Kill gdb without detaching.  No further callbacks are made.
void mi_driver_destroy (struct mi_driver *d);

int mi_driver_command (struct mi_driver *d,
                       const char *mi,
                       double timeout,
                       mi_driver_result_f cb,
                       void *arg);

int mi_driver_detach (struct mi_driver *d);

enum mi_driver_state mi_driver_state (const struct mi_driver *d);
const char *mi_driver_state_string (enum mi_driver_state state);
const char *mi_driver_error (const struct mi_driver *d);
const char *mi_driver_reason (const struct mi_driver *d);

/* Console output of the command whose result is being handled.
 * Valid only in a mi_driver_result_f callback.
 */
const char *mi_driver_console (const struct mi_driver *d);
pid_t mi_driver_pid (const struct mi_driver *d);
pid_t mi_driver_gdb_pid (const struct mi_driver *d);

#endif /* !HAVE_SHELL_DEBUG_MI_DRIVER_H */

// vi:ts=4 sw=4 expandtab
