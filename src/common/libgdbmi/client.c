/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* client.c - client of the job shell GDB/MI service (RFC 55)
 *
 * Requests go to each job shell that runs a selected task, with only that
 * shell's tasks selected.  The shell is found by mapping task ranks to
 * shell ranks with the taskmap of the shell.start event, then shell ranks
 * to broker ranks in the order of the job's R.
 *
 * Start is the job's exec eventlog watch, read by the caller until
 * shell.start.  Attach is a chain of futures: the job's state, its R, and
 * finally a wait_all future of the first response of the gdbmi.attach
 * stream of each shell.  A request to several shells is a wait_all future
 * of one RPC per shell, named by its index in c->shells.  Each step runs
 * in the context of the future that is waited for, so that
 * flux_future_get() and flux_future_then() both work.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <jansson.h>
#include <flux/core.h>
#include <flux/idset.h>
#include <flux/taskmap.h>

#include "src/common/libutil/errprintf.h"
#include "src/common/libutil/errno_safe.h"
#include "src/common/libeventlog/eventlog.h"
#include "src/common/libtaskmap/taskmap_private.h"
#include "src/common/librlist/rlist.h"
#include "ccan/str/str.h"

#include "src/common/libgdbmi/client.h"
#include "src/common/libgdbmi/backtrace.h"
#include "src/common/libgdbmi/stack.h"

struct shell {
    uint32_t rank;          // broker rank
    char *ranks;            // selected task ranks on this shell
    int ntasks;             // number of selected task ranks
    int count;              // tasks this session attached
    bool lost;              // the shell failed the request
    int errnum;             // why it failed
};

struct gdbmi_client {
    flux_t *h;
    flux_jobid_t id;
    char *service;
    struct shell *shells;
    int nshells;
    struct idset *ranks;    // selected task ranks, NULL for all
    struct taskmap *map;
    bool started;           // the tasks have started
    bool attaching;         // attach was called
    bool attached;          // attach succeeded
    bool detached;
    json_t *results;        // attach results
    gdbmi_client_progress_f progress;
    void *progress_arg;
    int done;               // tasks with an attach result
    int total;              // tasks selected
};

struct gdbmi_client *gdbmi_client_create (flux_t *h, flux_jobid_t id)
{
    struct gdbmi_client *c;

    if (!h) {
        errno = EINVAL;
        return NULL;
    }
    if (!(c = calloc (1, sizeof (*c))))
        return NULL;
    if (!(c->results = json_array ())) {
        free (c);
        errno = ENOMEM;
        return NULL;
    }
    c->h = h;
    c->id = id;
    return c;
}

void gdbmi_client_destroy (struct gdbmi_client *c)
{
    if (c) {
        int saved_errno = errno;
        for (int i = 0; i < c->nshells; i++)
            free (c->shells[i].ranks);
        free (c->shells);
        free (c->service);
        idset_destroy (c->ranks);
        taskmap_destroy (c->map);
        json_decref (c->results);
        free (c);
        errno = saved_errno;
    }
}

static int topic_make (struct gdbmi_client *c,
                       char *buf,
                       size_t size,
                       const char *method)
{
    if (snprintf (buf, size, "%s.gdbmi.%s", c->service, method) >= size) {
        errno = EOVERFLOW;
        return -1;
    }
    return 0;
}

/* Fill c->shells with the shells that run a selected task.
 */
static int select_shells (struct gdbmi_client *c, const struct idset *brokers)
{
    int nnodes = taskmap_nnodes (c->map);
    unsigned int broker = idset_first (brokers);

    if (nnodes != idset_count (brokers)) {
        errno = EPROTO;
        return -1;
    }
    if (!(c->shells = calloc (nnodes, sizeof (c->shells[0]))))
        return -1;
    for (int nodeid = 0; nodeid < nnodes; nodeid++) {
        const struct idset *tasks = taskmap_taskids (c->map, nodeid);
        struct idset *sel = NULL;

        if (tasks && c->ranks)
            sel = idset_intersect (tasks, c->ranks);
        else if (tasks)
            sel = idset_copy (tasks);
        if (sel && !idset_empty (sel)) {
            struct shell *sh = &c->shells[c->nshells];
            if (!(sh->ranks = idset_encode (sel, IDSET_FLAG_RANGE))) {
                idset_destroy (sel);
                return -1;
            }
            sh->rank = broker;
            sh->ntasks = idset_count (sel);
            c->total += sh->ntasks;
            c->nshells++;
        }
        idset_destroy (sel);
        broker = idset_next (brokers, broker);
    }
    return 0;
}

static int append_results (json_t *results, json_t *o, int *count)
{
    size_t index;
    json_t *entry;

    json_array_foreach (o, index, entry) {
        if (count && !json_object_get (entry, "error"))
            (*count)++;
        if (json_array_append (results, entry) < 0)
            return -1;
    }
    return 0;
}

static const char *refused (int errnum)
{
    if (errnum == ETIMEDOUT)
        return "no response";
    if (errnum == EPERM)
        return "the job refused the request"
               " (only jobs of the instance owner can be debugged)";
    if (errnum == ENOSYS)
        return "the job shell is not running";
    return strerror (errnum);
}

/* Give up on a shell: report each of its tasks with an error in the attach
 * results.  If the shell attached tasks, it detaches them when the client
 * disconnects.
 */
static int shell_lost (struct gdbmi_client *c, struct shell *sh, int errnum)
{
    const char *host = flux_get_hostbyrank (c->h, sh->rank);
    char msg[256];
    struct idset *ids;
    unsigned int rank;
    int rc = -1;

    if (sh->lost)
        return 0;
    sh->lost = true;
    sh->errnum = errnum;
    sh->count = 0;
    snprintf (msg,
              sizeof (msg),
              "job shell on %s: %s",
              host ? host : "?",
              refused (errnum));
    if (!(ids = idset_decode (sh->ranks)))
        return -1;
    rank = idset_first (ids);
    while (rank != IDSET_INVALID_ID) {
        json_t *o;
        if (!(o = json_pack ("{s:i s:s s:s}",
                             "rank", rank,
                             "state", "unknown",
                             "error", msg))
            || json_array_append_new (c->results, o) < 0)
            goto out;
        rank = idset_next (ids, rank);
    }
    rc = 0;
out:
    idset_destroy (ids);
    return rc;
}

/* Wrap the futures of one request per shell, indexed like c->shells, in
 * a wait_all future, which takes ownership of them.
 */
static flux_future_t *shells_wait_all (struct gdbmi_client *c,
                                       flux_t *h,
                                       flux_future_t **fs)
{
    flux_future_t *f;

    if (!(f = flux_future_wait_all_create ()))
        goto error;
    flux_future_set_flux (f, h);
    for (int i = 0; i < c->nshells; i++) {
        char name[16];
        if (!fs[i])
            continue;
        snprintf (name, sizeof (name), "%d", i);
        if (flux_future_push (f, name, fs[i]) < 0)
            goto error;
        fs[i] = NULL;
    }
    return f;
error:
    for (int i = 0; i < c->nshells; i++)
        flux_future_destroy (fs[i]);
    flux_future_destroy (f);
    return NULL;
}

/* Return the shell of child 'name' of a wait_all future.
 */
static struct shell *child_shell (struct gdbmi_client *c, const char *name)
{
    int i = strtol (name, NULL, 10);
    return i >= 0 && i < c->nshells ? &c->shells[i] : NULL;
}

/* The first response of the gdbmi.attach stream of one shell, which
 * completes the attach of the shell.  Later responses report state
 * changes, which this client does not follow, so the stream is destroyed.
 * The job shell keeps the session until its tasks are detached.
 */
static void stream_continuation (flux_future_t *f, void *arg)
{
    struct shell *sh = arg;
    struct gdbmi_client *c = flux_future_aux_get (f, "gdbmi::client");
    json_t *o;

    if (flux_rpc_get_unpack (f, "{s:o}", "results", &o) < 0) {
        if (shell_lost (c, sh, errno) < 0)
            goto error;
    }
    else if (append_results (c->results, o, &sh->count) < 0)
        goto error;
    c->done += sh->ntasks;
    if (c->progress)
        c->progress (c->done, c->total, c->progress_arg);
    flux_future_fulfill_next (f, NULL, NULL);
    flux_future_destroy (f);
    return;
error:
    flux_future_continue_error (f, errno, NULL);
    flux_future_destroy (f);
}

/* Every shell has sent its first response.  Fail if every shell failed.
 */
static void attached_continuation (flux_future_t *f, void *arg)
{
    struct gdbmi_client *c = arg;
    int errnum = 0;
    int nlost = 0;

    for (int i = 0; i < c->nshells; i++) {
        struct shell *sh = &c->shells[i];
        if (sh->lost) {
            if (!errnum)
                errnum = sh->errnum;
            nlost++;
        }
    }
    if (nlost == c->nshells)
        flux_future_continue_error (f, errnum, refused (errnum));
    else {
        c->attached = true;
        flux_future_fulfill_next (f, NULL, NULL);
    }
    flux_future_destroy (f);
}

static void attach_shells (flux_future_t *prev, struct gdbmi_client *c)
{
    flux_t *h = flux_future_get_flux (prev);
    char topic[256];
    flux_future_t **fs;
    flux_future_t *f = NULL;

    if (!(fs = calloc (c->nshells, sizeof (fs[0])))
        || topic_make (c, topic, sizeof (topic), "attach") < 0)
        goto error;
    if (c->progress)
        c->progress (0, c->total, c->progress_arg);
    for (int i = 0; i < c->nshells; i++) {
        struct shell *sh = &c->shells[i];
        flux_future_t *stream;

        if (!(stream = flux_rpc_pack (h,
                                      topic,
                                      sh->rank,
                                      FLUX_RPC_STREAMING,
                                      "{s:s}",
                                      "ranks", sh->ranks))
            || flux_future_aux_set (stream, "gdbmi::client", c, NULL) < 0
            || !(fs[i] = flux_future_and_then (stream,
                                               stream_continuation,
                                               sh))
            || !flux_future_or_then (stream, stream_continuation, sh)) {
            if (!fs[i])
                flux_future_destroy (stream);
            goto error;
        }
    }
    if (!(f = shells_wait_all (c, h, fs))
        || !(f = flux_future_and_then (f, attached_continuation, c))
        || flux_future_continue (prev, f) < 0)
        goto error;
    free (fs);
    return;
error:
    flux_future_continue_error (prev, errno, NULL);
    if (fs) {
        for (int i = 0; i < c->nshells; i++)
            flux_future_destroy (fs[i]);
        free (fs);
    }
    flux_future_destroy (f);
}

static void lookup_continuation (flux_future_t *f, void *arg)
{
    struct gdbmi_client *c = arg;
    const char *R;
    struct rlist *rl = NULL;
    struct idset *brokers = NULL;

    if (flux_rpc_get_unpack (f, "{s:s}", "R", &R) < 0)
        goto error;
    if (!(rl = rlist_from_R (R)) || !(brokers = rlist_ranks (rl))) {
        errno = EPROTO;
        goto error;
    }
    if (select_shells (c, brokers) < 0)
        goto error;
    if (c->nshells == 0)
        flux_future_continue_error (f, ENOENT, "no tasks were selected");
    else
        attach_shells (f, c);
    goto out;
error:
    flux_future_continue_error (f, errno, "error looking up R");
out:
    rlist_destroy (rl);
    idset_destroy (brokers);
    flux_future_destroy (f);
}

flux_future_t *gdbmi_client_start (struct gdbmi_client *c)
{
    if (!c || c->started) {
        errno = EINVAL;
        return NULL;
    }
    return flux_job_event_watch (c->h,
                                 c->id,
                                 "guest.exec.eventlog",
                                 FLUX_JOB_EVENT_WATCH_WAITCREATE);
}

/* Read one exec eventlog entry for the shell service name and the
 * taskmap.  shell.start follows the start of all tasks.  Cancel the watch
 * there; it then ends with ENODATA.
 */
int gdbmi_client_start_get (struct gdbmi_client *c,
                            flux_future_t *f,
                            bool *started,
                            flux_error_t *error)
{
    const char *entry;
    const char *name;
    json_t *context;
    json_t *o = NULL;
    const char *errstr;
    int rc = -1;

    if (!c || !f || !started) {
        errno = EINVAL;
        return errprintf (error, "invalid argument");
    }
    if (flux_job_event_watch_get (f, &entry) < 0) {
        if (errno == ENODATA && c->started)
            errstr = "the watch has ended";
        else if (errno == ENODATA)
            errstr = "the job has no running tasks";
        else if (errno == ENOENT)
            errstr = "no such job";
        else if (errno == ETIMEDOUT)
            errstr = "timed out waiting for tasks to start";
        else
            errstr = future_strerror (f, errno);
        return errprintf (error, "%s", errstr);
    }
    if (c->started) { // events after the cancel
        *started = true;
        return 0;
    }
    if (!(o = eventlog_entry_decode (entry))
        || eventlog_entry_parse (o, NULL, &name, &context) < 0) {
        errstr = "error decoding exec eventlog entry";
        goto error;
    }
    if (streq (name, "shell.init")) {
        const char *service;
        if (json_unpack (context, "{s:s}", "service", &service) < 0
            || !(c->service = strdup (service))) {
            errstr = "error decoding shell.init event";
            goto error;
        }
    }
    else if (streq (name, "shell.start")) {
        flux_error_t e;
        json_t *omap;
        if (!(omap = json_object_get (context, "taskmap"))
            || !(c->map = taskmap_decode_json (omap, &e))) {
            errstr = "error decoding shell.start taskmap";
            goto error;
        }
        if (!c->service) {
            errstr = "shell.start was not preceded by shell.init";
            goto error;
        }
        if (flux_job_event_watch_cancel (f) < 0) {
            errstr = "error canceling the exec eventlog watch";
            goto error_errno;
        }
        c->started = true;
    }
    else if (streq (name, "complete")) {
        errstr = "the job has no running tasks";
        errno = ENODATA;
        goto error_errno;
    }
    *started = c->started;
    rc = 0;
    goto out;
error:
    errno = EPROTO;
error_errno:
    errprintf (error, "%s", errstr);
out:
    ERRNO_SAFE_WRAP (json_decref, o);
    return rc;
}

/* The job is running.  Look up R to find the broker rank of each shell.
 */
static void list_continuation (flux_future_t *f, void *arg)
{
    struct gdbmi_client *c = arg;
    flux_job_state_t state;
    flux_future_t *lookup = NULL;
    flux_future_t *next = NULL;

    if (flux_rpc_get_unpack (f, "{s:{s:i}}", "job", "state", &state) < 0) {
        if (errno == ENOENT)
            flux_future_continue_error (f, errno, "no such job");
        else
            flux_future_continue_error (f, errno, future_strerror (f, errno));
        goto out;
    }
    if (state == FLUX_JOB_STATE_CLEANUP || state == FLUX_JOB_STATE_INACTIVE) {
        flux_future_continue_error (f, ENODATA, "the job has no running tasks");
        goto out;
    }
    if (!(lookup = flux_rpc_pack (flux_future_get_flux (f),
                                  "job-info.lookup",
                                  FLUX_NODEID_ANY,
                                  0,
                                  "{s:I s:[s] s:i}",
                                  "id", c->id,
                                  "keys", "R",
                                  "flags", 0))
        || !(next = flux_future_and_then (lookup, lookup_continuation, c))
        || !flux_future_or_then (lookup, lookup_continuation, c)
        || flux_future_continue (f, next) < 0) {
        flux_future_destroy (next ? next : lookup);
        flux_future_continue_error (f, errno, "error looking up R");
    }
out:
    flux_future_destroy (f);
}

flux_future_t *gdbmi_client_attach (struct gdbmi_client *c,
                                    const struct idset *ranks,
                                    gdbmi_client_progress_f progress,
                                    void *arg)
{
    flux_future_t *f;
    flux_future_t *next;

    if (!c || !c->started || c->attaching) {
        errno = EINVAL;
        return NULL;
    }
    if (ranks && !(c->ranks = idset_copy (ranks)))
        return NULL;
    c->progress = progress;
    c->progress_arg = arg;
    if (!(f = flux_job_list_id (c->h, c->id, "[\"state\"]")))
        return NULL;
    if (!(next = flux_future_and_then (f, list_continuation, c))
        || !flux_future_or_then (f, list_continuation, c)
        || flux_future_aux_set (next, "gdbmi::client", c, NULL) < 0) {
        flux_future_destroy (next ? next : f);
        return NULL;
    }
    c->attaching = true;
    return next;
}

int gdbmi_client_attach_get (flux_future_t *f,
                             json_t **results,
                             flux_error_t *error)
{
    struct gdbmi_client *c;

    if (!f || !(c = flux_future_aux_get (f, "gdbmi::client"))) {
        errno = EINVAL;
        return errprintf (error, "invalid argument");
    }
    if (flux_future_get (f, NULL) < 0) {
        if (errno == ETIMEDOUT)
            return errprintf (error, "timed out waiting for the job shells");
        return errprintf (error, "%s", future_strerror (f, errno));
    }
    if (results)
        *results = c->results;
    return 0;
}

/* Add an error entry for each task that could not be attached.
 */
static int add_attach_errors (struct gdbmi_client *c, json_t *result)
{
    json_t *failed;
    json_t *errors = NULL;
    json_t *o = NULL;
    size_t index;
    json_t *entry;
    int rc = -1;

    if (!(failed = json_array ()))
        return -1;
    json_array_foreach (c->results, index, entry) {
        if (json_object_get (entry, "error")
            && json_array_append (failed, entry) < 0)
            goto out;
    }
    if (json_array_size (failed) == 0) {
        rc = 0;
        goto out;
    }
    if (!(errors = gdbmi_stack_from_results (failed))
        || !(o = gdbmi_backtrace_result_create ())
        || json_object_set (o, "stacks", errors) < 0
        || gdbmi_backtrace_merge (result, o) < 0)
        goto out;
    rc = 0;
out:
    json_decref (o);
    json_decref (errors);
    json_decref (failed);
    return rc;
}

/* Merge the backtrace responses of the shells.  A shell that failed is
 * treated as by attach.  Called whether or not every response succeeded.
 */
static void backtrace_continuation (flux_future_t *f, void *arg)
{
    struct gdbmi_client *c = arg;
    json_t *result;
    const char *name;

    if (!(result = gdbmi_backtrace_result_create ()))
        goto error;
    name = flux_future_first_child (f);
    while (name) {
        struct shell *sh = child_shell (c, name);
        flux_future_t *child = flux_future_get_child (f, name);
        json_t *o;

        if (flux_rpc_get_unpack (child, "o", &o) < 0) {
            if (shell_lost (c, sh, errno) < 0)
                goto error;
        }
        else if (gdbmi_backtrace_merge (result, o) < 0)
            goto error;
        name = flux_future_next_child (f);
    }
    if (add_attach_errors (c, result) < 0)
        goto error;
    flux_future_fulfill_next (f, result, (flux_free_f)json_decref);
    flux_future_destroy (f);
    return;
error:
    json_decref (result);
    flux_future_continue_error (f, errno, NULL);
    flux_future_destroy (f);
}

flux_future_t *gdbmi_client_backtrace (struct gdbmi_client *c,
                                       const char *threads)
{
    char topic[256];
    flux_future_t **fs;
    flux_future_t *f = NULL;
    flux_future_t *next;

    if (!c || !c->attached || c->detached) {
        errno = EINVAL;
        return NULL;
    }
    if (topic_make (c, topic, sizeof (topic), "backtrace") < 0
        || !(fs = calloc (c->nshells, sizeof (fs[0]))))
        return NULL;
    for (int i = 0; i < c->nshells; i++) {
        struct shell *sh = &c->shells[i];
        json_t *o;

        if (sh->count == 0)
            continue;
        if (!(o = json_pack ("{s:s}", "ranks", sh->ranks))
            || (threads
                && json_object_set_new (o, "threads", json_string (threads))
                       < 0)
            || !(fs[i] = flux_rpc_pack (c->h, topic, sh->rank, 0, "O", o))) {
            json_decref (o);
            goto error;
        }
        json_decref (o);
    }
    if (!(f = shells_wait_all (c, c->h, fs)))
        goto error_nofs;
    free (fs);
    if (!(next = flux_future_and_then (f, backtrace_continuation, c))
        || !flux_future_or_then (f, backtrace_continuation, c)) {
        flux_future_destroy (next ? next : f);
        return NULL;
    }
    return next;
error:
    for (int i = 0; i < c->nshells; i++)
        flux_future_destroy (fs[i]);
error_nofs:
    free (fs);
    return NULL;
}

int gdbmi_client_backtrace_get (flux_future_t *f,
                                json_t **result,
                                flux_error_t *error)
{
    const void *o;

    if (!f || !result) {
        errno = EINVAL;
        return errprintf (error, "invalid argument");
    }
    if (flux_future_get (f, &o) < 0) {
        if (errno == ETIMEDOUT)
            return errprintf (error, "timed out waiting for the job shells");
        return errprintf (error, "%s", future_strerror (f, errno));
    }
    *result = (json_t *)o;
    return 0;
}

static struct shell *shell_find (struct gdbmi_client *c, int rank)
{
    for (int i = 0; i < c->nshells; i++) {
        struct idset *ids;
        bool found;

        if (!(ids = idset_decode (c->shells[i].ranks)))
            return NULL;
        found = idset_test (ids, rank);
        idset_destroy (ids);
        if (found)
            return &c->shells[i];
    }
    errno = ENOENT;
    return NULL;
}

flux_future_t *gdbmi_client_command_rank (struct gdbmi_client *c,
                                          int rank,
                                          const char *mi)
{
    struct shell *sh;
    char topic[256];
    char ranks[32];

    if (!c || !c->attached || c->detached || rank < 0 || !mi) {
        errno = EINVAL;
        return NULL;
    }
    if (!(sh = shell_find (c, rank))
        || topic_make (c, topic, sizeof (topic), "command") < 0)
        return NULL;
    if (sh->lost) {
        errno = sh->errnum;
        return NULL;
    }
    snprintf (ranks, sizeof (ranks), "%d", rank);
    return flux_rpc_pack (c->h,
                          topic,
                          sh->rank,
                          0,
                          "{s:s s:s}",
                          "ranks", ranks,
                          "mi", mi);
}

int gdbmi_client_command_rank_get (flux_future_t *f,
                                   json_t **result,
                                   flux_error_t *error)
{
    json_t *o;

    if (!f || !result) {
        errno = EINVAL;
        return errprintf (error, "invalid argument");
    }
    if (flux_rpc_get_unpack (f, "{s:o}", "results", &o) < 0)
        return errprintf (error, "%s", refused (errno));
    if (json_array_size (o) != 1) {
        errno = EPROTO;
        return errprintf (error, "expected one result");
    }
    *result = json_array_get (o, 0);
    return 0;
}

int gdbmi_client_broker_rank (struct gdbmi_client *c,
                              int rank,
                              uint32_t *broker_rank)
{
    struct shell *sh;

    if (!c || rank < 0 || !broker_rank) {
        errno = EINVAL;
        return -1;
    }
    if (!(sh = shell_find (c, rank)))
        return -1;
    *broker_rank = sh->rank;
    return 0;
}

int gdbmi_client_detach (struct gdbmi_client *c)
{
    char topic[256];
    int rc = 0;

    if (!c || !c->attached || c->detached) {
        errno = EINVAL;
        return -1;
    }
    if (topic_make (c, topic, sizeof (topic), "detach") < 0)
        return -1;
    c->detached = true;
    for (int i = 0; i < c->nshells; i++) {
        struct shell *sh = &c->shells[i];
        flux_future_t *f;

        if (sh->count == 0)
            continue;
        if (!(f = flux_rpc_pack (c->h,
                                 topic,
                                 sh->rank,
                                 FLUX_RPC_NORESPONSE,
                                 "{s:s}",
                                 "ranks", sh->ranks)))
            rc = -1;
        flux_future_destroy (f);
    }
    return rc;
}

// vi:ts=4 sw=4 expandtab
