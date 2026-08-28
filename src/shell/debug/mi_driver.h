/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef HAVE_SHELL_DEBUG_MI_DRIVER_H
#define HAVE_SHELL_DEBUG_MI_DRIVER_H

#include <sys/types.h>
#include <flux/core.h>

#include "mi_stream.h"

/* Asynchronous gdb/MI driver object (design §3.1, §3.4, §7.1).  One driver
 * spawns and drives one `gdb --interpreter=mi3` subprocess on a caller-supplied
 * reactor, feeding gdb's stdout through mi_stream/mi_parse.  It never blocks
 * reading MI output: all I/O is event-driven on the reactor, because blocking
 * gdb's own loop starves async delivery (§3.3).  The MI dialect is pinned to
 * mi3 (gdb >= 9.1), whose multi-location breakpoint output is well-formed.
 *
 * The driver takes a flux_reactor_t (not a flux_shell_t) so it can be driven by
 * a unit test with its own reactor.  One gdb per target pid (§3.4); multi-
 * inferior remains a future optimization behind this same API.
 *
 * NOTE (incremental): this is the first slice of the driver.  It implements
 * spawn, the stdout drain loop, the gdb version read + minimum-version gate
 * (9.1, for mi3), and teardown.  The attach sequence, per-target
 * stopped/running state, unsolicited async delivery, and the token-correlated
 * command API are added in later slices; see the roadmap in WORKPLAN/DESIGN.
 */

struct mi_driver;

/* Startup sequence completed.  err == 0 => the driver is ready; err != 0 =>
 * startup failed and the driver is unusable (spawn/exec failure, gdb exited
 * before becoming ready, gdb version could not be determined, or gdb is older
 * than the 9.1 minimum required for mi3).  Fires exactly once.
 *
 * (This slice fires on_ready after the version gate; a later slice moves it to
 * fire after the -target-attach step.)
 */
typedef void (*mi_driver_ready_f)(struct mi_driver *d, int err, void *arg);

/* gdb exited unexpectedly after on_ready reported success.  Optional; fires at
 * most once. */
typedef void (*mi_driver_exit_f)(struct mi_driver *d, void *arg);

typedef struct {
    mi_driver_ready_f on_ready;
    mi_driver_exit_f on_exit;
} mi_driver_ops_t;

/* Spawn `gdb --interpreter=mi3 -nx` on reactor r and begin the async startup
 * sequence.  `pid` is the target process the driver will attach to in a later
 * slice; it is recorded now (see mi_driver_pid()) but not yet attached.
 * Callbacks in `ops` (copied) fire later from the reactor; `arg` is passed
 * back to them.  Returns a driver, or NULL with errno set (EINVAL if r is
 * NULL, ENOMEM, or the errno from spawning gdb).
 */
struct mi_driver *mi_driver_create (flux_reactor_t *r,
                                    pid_t pid,
                                    const mi_driver_ops_t *ops,
                                    void *arg);

/* Kill gdb, close pipes, and free the driver.  No-op on NULL. */
void mi_driver_destroy (struct mi_driver *d);

/* The target pid recorded at create time. */
pid_t mi_driver_pid (const struct mi_driver *d);

#endif /* !HAVE_SHELL_DEBUG_MI_DRIVER_H */

/*
 * vi:ts=4 sw=4 expandtab
 */
