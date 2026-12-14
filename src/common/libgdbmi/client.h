/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* client - client of the job shell GDB/MI service (RFC 55)
 *
 * Opens a session on each job shell that runs a selected task, runs MI
 * commands on the attached tasks, and detaches them.  If the process exits
 * without detaching, the job shells detach its tasks when its connection
 * is closed.
 *
 * The functions that return a future are built on RPC futures, so their
 * results may be waited for with flux_future_get() or flux_future_then().
 * A timeout given to flux_future_then() applies to the whole operation.
 * Destroy the futures of a client before the client.
 *
 * Use a client in order: start, then attach once the tasks have started,
 * then backtrace and command once attach has succeeded, then detach.
 */

#ifndef HAVE_GDBMI_CLIENT_H
#define HAVE_GDBMI_CLIENT_H 1

#include <stdbool.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/idset.h>

struct gdbmi_client;

/* Called as attach results arrive, with the number of tasks whose
 * attach result has arrived and the number selected.
 */
typedef void (*gdbmi_client_progress_f)(int done, int total, void *arg);

struct gdbmi_client *gdbmi_client_create (flux_t *h, flux_jobid_t id);
void gdbmi_client_destroy (struct gdbmi_client *c);

/* Watch the job's exec eventlog for the start of its tasks.  The future
 * is a streaming RPC, fulfilled with each event: call gdbmi_client_start_get()
 * and then flux_future_reset() on each.  A timeout given to
 * flux_future_then() is the time to wait for the next event.
 */
flux_future_t *gdbmi_client_start (struct gdbmi_client *c);

/* Read the next event of the exec eventlog.  'started' is set once the
 * shell.start event, which follows the start of all tasks, has been read.
 * The watch is canceled then, and the future fails with ENODATA once it
 * has ended, after which it may be destroyed.  Fail with ENODATA before
 * that if the job has no running tasks, or with the error of the future.
 */
int gdbmi_client_start_get (struct gdbmi_client *c,
                            flux_future_t *f,
                            bool *started,
                            flux_error_t *error);

/* Attach the tasks in 'ranks' (NULL for all tasks).  The future is
 * fulfilled once every task is attached, so that all are stopped at once.
 * progress may be NULL.  A client attaches once.  Fail if the tasks have
 * not started.
 */
flux_future_t *gdbmi_client_attach (struct gdbmi_client *c,
                                    const struct idset *ranks,
                                    gdbmi_client_progress_f progress,
                                    void *arg);

/* Get the attach result of each task.  A task that could not be attached
 * has an "error" key, and is not commanded or detached.  A job shell that
 * fails the request is not used again, and each of its tasks gets an
 * error.  Fail if every job shell fails, or if the future timed out.
 * 'results' is valid until the client is destroyed.
 */
int gdbmi_client_attach_get (flux_future_t *f,
                             json_t **results,
                             flux_error_t *error);

/* Get the stacks of the selected threads of the attached tasks.  Each job
 * shell gets its own stacks and combines them, and the results are merged,
 * with an error entry for each task that could not be attached.  'threads'
 * is as described in backtrace.h.  A job shell that fails the request is
 * treated as by attach.  Fail if attach has not succeeded.
 */
flux_future_t *gdbmi_client_backtrace (struct gdbmi_client *c,
                                       const char *threads);

/* Get the result of gdbmi_client_backtrace(), as described in
 * backtrace.h.  'result' is valid until the future is destroyed.
 */
int gdbmi_client_backtrace_get (flux_future_t *f,
                                json_t **result,
                                flux_error_t *error);

/* Run an MI command on one attached task.  The future is fulfilled with
 * the gdbmi.command response.  Fail if attach has not succeeded.
 */
flux_future_t *gdbmi_client_command_rank (struct gdbmi_client *c,
                                          int rank,
                                          const char *mi);

/* Get the result of gdbmi_client_command_rank().  The result is valid
 * until the future is destroyed.
 */
int gdbmi_client_command_rank_get (flux_future_t *f,
                                   json_t **result,
                                   flux_error_t *error);

// Get the broker rank of the job shell that runs task 'rank'.
int gdbmi_client_broker_rank (struct gdbmi_client *c,
                              int rank,
                              uint32_t *broker_rank);

/* Detach the attached tasks.  The requests have no response, and the tasks
 * run once their debuggers have detached.  Later backtraces and commands
 * fail.
 */
int gdbmi_client_detach (struct gdbmi_client *c);

#endif /* !HAVE_GDBMI_CLIENT_H */

// vi:ts=4 sw=4 expandtab
