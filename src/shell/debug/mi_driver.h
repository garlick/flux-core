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
 * The driver implements spawn, the stdout drain loop, the gdb version read +
 * minimum-version gate (9.1, for mi3), the async startup + attach sequence
 * (mi-async -> non-stop -> -target-attach), per-target stopped/running state,
 * unsolicited async delivery, the token-correlated per-command API with
 * per-command timeouts, and teardown.
 */

struct mi_driver;

/* Startup sequence completed.  err == 0 => the driver is attached and ready;
 * err != 0 => startup failed and the driver is unusable (spawn/exec failure,
 * gdb exited before becoming ready, gdb version could not be determined, gdb
 * is older than the 9.1 minimum required for mi3, or a startup command --
 * including -target-attach -- returned an MI error, e.g. attach was denied by
 * ptrace_scope).  Fires exactly once, on the -target-attach ^result.
 */
typedef void (*mi_driver_ready_f)(struct mi_driver *d, int err, void *arg);

/* An unsolicited async record arrived: an *exec record (*stopped / *running),
 * a +status record, or an =notify record.  ^result records are not delivered
 * here (they correlate to commands).  `rec` is owned by the driver and valid
 * only for the duration of the call.  Optional.
 */
typedef void (*mi_driver_async_f)(struct mi_driver *d,
                                  const struct mi_record *rec,
                                  void *arg);

/* A command issued with mi_driver_command() completed.  `token` is the value
 * that call returned.  `rec` is the correlated ^result record (^done, ^error,
 * ^running, ...), owned by the driver and valid only for this call; or NULL
 * with errno == ETIMEDOUT if the command's timeout elapsed with no reply.
 * Fires exactly once per command.
 */
typedef void (*mi_driver_result_f)(struct mi_driver *d,
                                   long token,
                                   const struct mi_record *rec,
                                   void *arg);

/* gdb exited unexpectedly after on_ready reported success.  Optional; fires at
 * most once. */
typedef void (*mi_driver_exit_f)(struct mi_driver *d, void *arg);

typedef struct {
    mi_driver_ready_f on_ready;
    mi_driver_async_f on_async;
    mi_driver_exit_f on_exit;
} mi_driver_ops_t;

/* Spawn `gdb --interpreter=mi3 -nx` on reactor r and begin the async startup
 * sequence, attaching to target process `pid` (§3.1/§3.2): verify the gdb
 * version, set mi-async and non-stop, then -target-attach <pid>.  on_ready
 * fires when attached (or on failure).  Callbacks in `ops` (copied) fire later
 * from the reactor; `arg` is passed back to them.  Returns a driver, or NULL
 * with errno set (EINVAL if r is NULL, ENOMEM, or the errno from spawning gdb).
 */
struct mi_driver *mi_driver_create (flux_reactor_t *r,
                                    pid_t pid,
                                    const mi_driver_ops_t *ops,
                                    void *arg);

/* Detach/kill gdb, close pipes, and free the driver.  No-op on NULL. */
void mi_driver_destroy (struct mi_driver *d);

/* The target pid the driver attached to. */
pid_t mi_driver_pid (const struct mi_driver *d);

/* The pid of the backend gdb subprocess (for diagnostics / signalling), or -1
 * if gdb is not running. */
pid_t mi_driver_gdb_pid (const struct mi_driver *d);

/* True if the target is currently stopped (§3.3), tracked from the *stopped /
 * *running async records.  False before the first stop and while running. */
bool mi_driver_is_stopped (const struct mi_driver *d);

/* Send one MI command `mi` (e.g. "-stack-list-frames") to gdb, correlating its
 * ^result to `cb` by an allocated decimal token that prefixes the command on
 * the wire (§3.5).  If `timeout` is > 0 and no reply arrives within that many
 * seconds, `cb` fires once with a NULL record and errno == ETIMEDOUT, and the
 * target is marked unresponsive (§7.1); `timeout` <= 0 means no timeout.
 *
 * Returns the token (>= 0), or -1 with errno set: EINVAL (d or mi NULL),
 * ENOTCONN (driver not attached/ready), ETIMEDOUT (target already marked
 * unresponsive by an earlier timeout), or ENOMEM / a write errno.  `cb` may be
 * NULL to fire-and-forget.
 */
long mi_driver_command (struct mi_driver *d,
                        const char *mi,
                        double timeout,
                        mi_driver_result_f cb,
                        void *arg);

#endif /* !HAVE_SHELL_DEBUG_MI_DRIVER_H */

/*
 * vi:ts=4 sw=4 expandtab
 */
