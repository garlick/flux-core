/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef HAVE_SHELL_DEBUG_DEBUG_SESSION_H
#define HAVE_SHELL_DEBUG_DEBUG_SESSION_H

#include <sys/types.h>
#include <jansson.h>
#include <flux/core.h>

/* debug_session - a group of gdb/MI drivers driven as one (design §6.5).
 *
 * A debug_session owns a rank -> mi_driver map and performs asynchronous
 * fan-out/gather over a set of targets: attach, command, interrupt, detach,
 * and a synchronous status snapshot.  It is the unit-tested core of the tier-2
 * per-shell gdb service plugin (design decision 5: a tested object plus a thin
 * wrapper, mirroring the mi_driver / plugin split).
 *
 * The session takes a flux_reactor_t and plain (rank, pid) integer arrays --
 * no flux_shell_t and no idset dependency -- so it is driven by a unit test
 * against toy targets exactly like mi_driver.  The plugin (debug.c) resolves
 * job rank -> local pid from shell task info and owns the idset decoding.
 *
 * Group ops are single-shot: each op allocates its own gather context (an
 * outstanding counter plus an accumulating result array), so concurrent ops
 * need no session-wide lock.  A group callback fires exactly once, when every
 * target in that op has settled, with an unreduced per-rank result array
 * (§6.5): the node-local tier does not reduce.
 *
 * All results are per-rank JSON in the shapes pinned by the run's WORKPLAN
 * (the node-local half of the §6 protocol):
 *   attach/detach:     [ {"rank":i, "state":s, "err":i} ]
 *   command/interrupt: [ {"rank":i, "state":s, "class":s, "result":o|"msg":s} ]
 *   status:            [ {"rank":i, "attached":b, "state":s} ]
 * where `state` is "stopped", "running", or "unresponsive".
 */

struct debug_session;

/* Group-op completion: fires exactly once when every target in the op has
 * settled.  `result` is a json_t array owned by the session for the duration
 * of the call; the callback may incref (steal) it to keep it, otherwise it is
 * freed when the callback returns.
 */
typedef void (*debug_session_cb)(struct debug_session *s,
                                 json_t *result,
                                 void *arg);

/* Create an empty session on reactor r.  Returns a session, or NULL with errno
 * set (EINVAL if r is NULL, ENOMEM). */
struct debug_session *debug_session_create (flux_reactor_t *r);

/* Destroy the session and every driver it owns (each mi_driver_destroy SIGKILLs
 * its gdb; the kernel auto-detaches the target -- §7.3).  No-op on NULL. */
void debug_session_destroy (struct debug_session *s);

/* Attach one mi_driver per (rank, pid) not already attached; a rank already in
 * the map is an idempotent no-op that reports its current state (§6.4).  The
 * group callback fires once, when every target has reached ready or error,
 * with an array of {rank, state, err} (err == 0 on success).  Returns 0, or -1
 * with errno set (EINVAL if s is NULL or n > 0 with NULL ranks/pids, ENOMEM). */
int debug_session_attach (struct debug_session *s,
                          const int *ranks,
                          const pid_t *pids,
                          size_t n,
                          debug_session_cb cb,
                          void *arg);

/* Issue MI command `mi` to each targeted attached rank (ranks == NULL => all
 * attached), gather the ^results, and fire the group callback once with an
 * array of {rank, state, class, result|msg} (unreduced, §6.5).  `result` is
 * present on ^done, `msg` on ^error.  A command against a running rank surfaces
 * that rank's "is running" error class (§3.3) without blocking.  `timeout` is
 * the per-command timeout in seconds (<= 0 means none).  Returns 0, or -1 with
 * errno set (EINVAL, ENOMEM). */
int debug_session_command (struct debug_session *s,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           double timeout,
                           debug_session_cb cb,
                           void *arg);

/* Send "-exec-interrupt" to each targeted attached rank (ranks == NULL => all),
 * gathered like debug_session_command.  Returns 0, or -1 with errno set. */
int debug_session_interrupt (struct debug_session *s,
                             const int *ranks,
                             size_t n,
                             debug_session_cb cb,
                             void *arg);

/* Detach (destroy the driver for) each targeted attached rank (ranks == NULL
 * => all attached).  The group callback fires once with an array of
 * {rank, state, err} reporting per-rank done.  Returns 0, or -1 with errno
 * set. */
int debug_session_detach (struct debug_session *s,
                          const int *ranks,
                          size_t n,
                          debug_session_cb cb,
                          void *arg);

/* Synchronous snapshot of the targeted ranks (ranks == NULL => all in the
 * map): an array of {rank, attached, state}.  Caller owns the returned json_t
 * (json_decref it).  Returns NULL with errno set on error (EINVAL, ENOMEM). */
json_t *debug_session_status (struct debug_session *s,
                              const int *ranks,
                              size_t n);

#endif /* !HAVE_SHELL_DEBUG_DEBUG_SESSION_H */

/*
 * vi:ts=4 sw=4 expandtab
 */
