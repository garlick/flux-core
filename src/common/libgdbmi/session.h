/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* session - a set of gdbmi_drivers indexed by task rank
 *
 * Results are RFC 55 Task Result Objects.  Ownership and concurrency are
 * as in RFC 55 Ownership and Concurrency.  Callbacks must not destroy the
 * session.
 */

#ifndef HAVE_GDBMI_SESSION_H
#define HAVE_GDBMI_SESSION_H

#include <stdbool.h>
#include <sys/types.h>
#include <jansson.h>
#include <flux/core.h>

struct gdbmi_session;
struct gdbmi_combiner;

/* result is valid only for the duration of the callback.
 */
typedef void (*gdbmi_session_f)(struct gdbmi_session *s,
                                json_t *result,
                                void *arg);

/* Called with a one-element result array when a target owned by 'owner'
 * becomes stopped, running, exited, detached, or failed, except when the
 * change completes an attach, or with "output" set when gdb writes output
 * while no command is pending.  The target is no longer counted by
 * gdbmi_session_count() once it is detached or failed.
 */
typedef void (*gdbmi_session_notify_f)(struct gdbmi_session *s,
                                       const void *owner,
                                       json_t *result,
                                       void *arg);

// Return true if a target owned by 'owner' may be acted on.
typedef bool (*gdbmi_session_match_f)(const void *owner, void *arg);

struct gdbmi_session *gdbmi_session_create (flux_reactor_t *r);

// Kill all gdb processes without detaching.  Pending callbacks are not made.
void gdbmi_session_destroy (struct gdbmi_session *s);

/* Attach each rank for 'owner'.  A rank that is already a target of
 * 'owner' gets its current state.  A rank owned by another, or with an
 * operation in progress, gets an error.  A rank whose target is detaching
 * is attached once the target is gone.
 */
int gdbmi_session_attach (struct gdbmi_session *s,
                          const void *owner,
                          const int *ranks,
                          const pid_t *pids,
                          size_t n,
                          gdbmi_session_f cb,
                          void *arg);

// ranks == NULL selects all matching targets
int gdbmi_session_command (struct gdbmi_session *s,
                           gdbmi_session_match_f match,
                           void *match_arg,
                           const int *ranks,
                           size_t n,
                           const char *mi,
                           gdbmi_session_f cb,
                           void *arg);

/* Detach the selected targets.  Ranks that are not matching targets, and
 * targets that are already detaching, are ignored.  A target with an attach
 * in progress, including one waiting on a detaching target, is detached
 * when the attach completes, and is not reported to cb.  Each detached or
 * failed target is also reported to the notify callback.
 * ranks == NULL selects all matching targets.
 */
int gdbmi_session_detach (struct gdbmi_session *s,
                          gdbmi_session_match_f match,
                          void *match_arg,
                          const int *ranks,
                          size_t n,
                          gdbmi_session_f cb,
                          void *arg);

/* Detach all targets, including those with an operation in progress.
 * Pending operations complete as the targets detach.  An attach waiting on
 * a detaching target completes with an error.  If reason is not NULL, it is
 * the reason of each target's detached result.  Return the number of
 * targets not already detaching.
 */
int gdbmi_session_release (struct gdbmi_session *s, const char *reason);

void gdbmi_session_set_notify (struct gdbmi_session *s,
                               gdbmi_session_notify_f cb,
                               void *arg);

/* Combine task results that are equal except for their rank.  Return an
 * array of results in which "rank" is replaced by "ranks", an idset of the
 * ranks of the combined results, in order of first appearance.  Results
 * that already have "ranks" are merged the same way, so the results of
 * several job shells can be combined in any order.
 */
json_t *gdbmi_session_combine (json_t *results);

/* A combiner combines results as they arrive, as gdbmi_session_combine()
 * does, while keeping the results of each rank in the order they were
 * added.
 */
struct gdbmi_combiner *gdbmi_combiner_create (void);
void gdbmi_combiner_destroy (struct gdbmi_combiner *c);

/* Add result 'o', which has "rank".  Fail with EAGAIN if it can be added
 * only out of order with an earlier result of its rank, or equal to one, in
 * which case the combined results should be taken first.
 */
int gdbmi_combiner_add (struct gdbmi_combiner *c, json_t *o);

/* Take the combined results, each with "ranks", in order of their first
 * result, and empty the combiner.  Return an empty array if there are none,
 * or NULL with errno set on failure.
 */
json_t *gdbmi_combiner_take (struct gdbmi_combiner *c);

// Return the number of combined results in the combiner.
size_t gdbmi_combiner_count (struct gdbmi_combiner *c);

/* Return the state of the target of 'rank', e.g. "running", or NULL if
 * the rank is not a target.
 */
const char *gdbmi_session_state (struct gdbmi_session *s, int rank);

// Return the number of targets owned by 'owner', or of all if it is NULL.
int gdbmi_session_count (struct gdbmi_session *s, const void *owner);

#endif /* !HAVE_GDBMI_SESSION_H */

// vi:ts=4 sw=4 expandtab
