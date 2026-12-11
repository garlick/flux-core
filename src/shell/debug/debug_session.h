/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* debug_session - a set of mi_drivers indexed by task rank
 *
 * See doc/guide/pdb.rst for the result formats.
 */

#ifndef HAVE_SHELL_DEBUG_DEBUG_SESSION_H
#define HAVE_SHELL_DEBUG_DEBUG_SESSION_H

#include <sys/types.h>
#include <jansson.h>
#include <flux/core.h>

struct debug_session;

/* result is valid only for the duration of the callback.
 */
typedef void (*debug_session_f)(struct debug_session *s,
                                json_t *result,
                                void *arg);

struct debug_session *debug_session_create (flux_reactor_t *r);

// Kill all gdb processes without detaching.  Pending callbacks are not made.
void debug_session_destroy (struct debug_session *s);

int debug_session_attach (struct debug_session *s,
                          const int *ranks,
                          const pid_t *pids,
                          size_t n,
                          debug_session_f cb,
                          void *arg);

// ranks == NULL selects all targets
int debug_session_command (struct debug_session *s,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           double timeout,
                           debug_session_f cb,
                           void *arg);

int debug_session_detach (struct debug_session *s,
                          const int *ranks,
                          size_t n,
                          debug_session_f cb,
                          void *arg);

/* Detach all targets, including those with an operation in progress.
 * Pending operations complete as the targets detach.  Return the number
 * of targets not already detaching.
 */
int debug_session_release (struct debug_session *s);

/* Call cb with a one-element result array each time a target changes
 * to a state other than attaching or detaching.
 */
void debug_session_set_watch (struct debug_session *s,
                              debug_session_f cb,
                              void *arg);

json_t *debug_session_status (struct debug_session *s,
                              const int *ranks,
                              size_t n);

#endif /* !HAVE_SHELL_DEBUG_DEBUG_SESSION_H */

// vi:ts=4 sw=4 expandtab
