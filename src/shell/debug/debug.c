/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* debug.c - tier-2 per-shell gdb service plugin (design §2, §6.5)
 *
 * This builtin lives inside flux-shell and drives gdb against the node's local
 * task pids via a debug_session (the unit-tested group object in libdebug).
 * It exposes the node-local debug-local.* protocol (design §6.5): the shell
 * service methods debug-local.{attach,command,status,detach,interrupt}, whose
 * topics become <uid>-shell-<jobid>.debug-local.<op>.
 *
 * A request selects targets by a "ranks" field that is either an idset of job
 * ranks or the string "all" (every local task).  The plugin resolves those job
 * ranks to local task pids by iterating the shell task list, calls the matching
 * debug_session op, and responds with the unreduced per-rank JSON (§6.5):
 *   attach/detach:     {"results": [ {"rank", "state", "err"} ]}
 *   command/interrupt: {"results": [ {"rank", "state", "class", "result"|"msg"} ]}
 *   status:            {"targets": [ {"rank", "attached", "state"} ]}
 *
 * An in-flight async op holds a per-RPC completion reference so the op does not
 * race job completion; it is released when the response is sent.  The plugin
 * deliberately holds no session-long reference: a stopped task already keeps
 * the job alive, and continue/detach must let it proceed (§6.5).  On shell exit
 * the session is destroyed, tearing down every driver (§7.3).
 *
 * The heavy lifting (async gdb/MI fan-out, gather, state) is in debug_session;
 * this file is the thin flux-shell wrapper (design decision 5).
 */
#define FLUX_SHELL_PLUGIN_NAME "debug"

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <jansson.h>

#include <flux/core.h>
#include <flux/shell.h>
#include <flux/idset.h>

#include "ccan/str/str.h"
#include "builtins.h"
#include "debug/debug_session.h"

/* One local task's job rank and pid. */
struct local_task {
    int rank;
    pid_t pid;
};

/* Per-RPC context for an async op: holds the request and a completion
 * reference until the group callback responds. */
struct debug_rpc {
    flux_t *h;
    flux_shell_t *shell;
    const flux_msg_t *msg;
    const char *key;            /* response array key ("results") */
};

static struct debug_session *get_session (flux_shell_t *shell)
{
    return flux_shell_aux_get (shell, "debug::session");
}

/* Collect this shell's local tasks as (rank, pid) pairs.  Returns 0 with a
 * malloc'd array in *tp (free with free()) and its length in *np, or -1. */
static int local_tasks (flux_shell_t *shell,
                        struct local_task **tp,
                        size_t *np)
{
    flux_shell_task_t *task;
    struct local_task *arr = NULL;
    size_t n = 0;
    size_t cap = 0;

    task = flux_shell_task_first (shell);
    while (task) {
        int rank;
        json_int_t pid;

        if (flux_shell_task_info_unpack (task,
                                         "{s:i s:I}",
                                         "rank", &rank,
                                         "pid", &pid) < 0)
            goto error;
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            struct local_task *tmp = realloc (arr, ncap * sizeof (*tmp));
            if (!tmp)
                goto error;
            arr = tmp;
            cap = ncap;
        }
        arr[n].rank = rank;
        arr[n].pid = (pid_t)pid;
        n++;
        task = flux_shell_task_next (shell);
    }
    *tp = arr;
    *np = n;
    return 0;
error:
    free (arr);
    return -1;
}

/* Resolve the request's "ranks" selector against the local tasks.  "all"
 * selects every local task; otherwise the value is an idset of job ranks and
 * the local tasks whose rank is a member are selected.  Fills *ranksp (always)
 * and *pidsp (when pidsp != NULL, i.e. for attach) with malloc'd arrays and
 * *np with the count.  Returns 0, or -1 with errno set. */
static int select_targets (const char *ranks_str,
                           const struct local_task *tasks,
                           size_t ntasks,
                           int **ranksp,
                           pid_t **pidsp,
                           size_t *np)
{
    struct idset *ids = NULL;
    int *ranks = NULL;
    pid_t *pids = NULL;
    size_t n = 0;
    size_t i;
    bool all = streq (ranks_str, "all");

    if (!all && !(ids = idset_decode (ranks_str)))
        return -1;
    if (ntasks > 0) {
        if (!(ranks = calloc (ntasks, sizeof (*ranks)))
            || (pidsp && !(pids = calloc (ntasks, sizeof (*pids)))))
            goto error;
    }
    for (i = 0; i < ntasks; i++) {
        if (all || idset_test (ids, (unsigned int)tasks[i].rank)) {
            ranks[n] = tasks[i].rank;
            if (pids)
                pids[n] = tasks[i].pid;
            n++;
        }
    }
    idset_destroy (ids);
    *ranksp = ranks;
    if (pidsp)
        *pidsp = pids;
    *np = n;
    return 0;
error:
    idset_destroy (ids);
    free (ranks);
    free (pids);
    return -1;
}

static void debug_rpc_destroy (struct debug_rpc *rpc)
{
    if (rpc) {
        int saved_errno = errno;
        flux_shell_remove_completion_ref (rpc->shell, "debug-local");
        flux_msg_decref (rpc->msg);
        free (rpc);
        errno = saved_errno;
    }
}

static struct debug_rpc *debug_rpc_create (flux_shell_t *shell,
                                           const flux_msg_t *msg,
                                           const char *key)
{
    struct debug_rpc *rpc;

    if (!(rpc = calloc (1, sizeof (*rpc))))
        return NULL;
    rpc->shell = shell;
    rpc->h = flux_shell_get_flux (shell);
    rpc->msg = flux_msg_incref (msg);
    rpc->key = key;
    flux_shell_add_completion_ref (shell, "debug-local");
    return rpc;
}

/* debug_session group callback for an async op: respond with the per-rank
 * array under the op's response key and release the per-RPC ref. */
static void debug_respond (struct debug_session *s, json_t *result, void *arg)
{
    struct debug_rpc *rpc = arg;

    if (flux_respond_pack (rpc->h, rpc->msg, "{s:O}", rpc->key, result) < 0)
        shell_log_errno ("debug: flux_respond_pack");
    debug_rpc_destroy (rpc);
}

static void debug_attach_cb (flux_t *h,
                            flux_msg_handler_t *mh,
                            const flux_msg_t *msg,
                            void *arg)
{
    flux_shell_t *shell = arg;
    struct debug_session *s = get_session (shell);
    const char *ranks_str;
    struct local_task *tasks = NULL;
    size_t ntasks = 0;
    int *ranks = NULL;
    pid_t *pids = NULL;
    size_t n = 0;
    struct debug_rpc *rpc = NULL;

    if (!s) {
        errno = ENOTSUP;
        goto error;
    }
    if (flux_request_unpack (msg, NULL, "{s:s}", "ranks", &ranks_str) < 0
        || local_tasks (shell, &tasks, &ntasks) < 0
        || select_targets (ranks_str, tasks, ntasks, &ranks, &pids, &n) < 0)
        goto error;
    if (!(rpc = debug_rpc_create (shell, msg, "results")))
        goto error;
    if (debug_session_attach (s, ranks, pids, n, debug_respond, rpc) < 0) {
        debug_rpc_destroy (rpc);
        goto error;
    }
    free (tasks);
    free (ranks);
    free (pids);
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("debug: flux_respond_error");
    free (tasks);
    free (ranks);
    free (pids);
}

static void debug_command_cb (flux_t *h,
                             flux_msg_handler_t *mh,
                             const flux_msg_t *msg,
                             void *arg)
{
    flux_shell_t *shell = arg;
    struct debug_session *s = get_session (shell);
    const char *ranks_str;
    const char *mi;
    double timeout = 0.;
    struct local_task *tasks = NULL;
    size_t ntasks = 0;
    int *ranks = NULL;
    size_t n = 0;
    struct debug_rpc *rpc = NULL;

    if (!s) {
        errno = ENOTSUP;
        goto error;
    }
    if (flux_request_unpack (msg,
                             NULL,
                             "{s:s s:s s?F}",
                             "ranks", &ranks_str,
                             "mi", &mi,
                             "timeout", &timeout) < 0
        || local_tasks (shell, &tasks, &ntasks) < 0
        || select_targets (ranks_str, tasks, ntasks, &ranks, NULL, &n) < 0)
        goto error;
    if (!(rpc = debug_rpc_create (shell, msg, "results")))
        goto error;
    if (debug_session_command (s, ranks, n, mi, timeout,
                               debug_respond, rpc) < 0) {
        debug_rpc_destroy (rpc);
        goto error;
    }
    free (tasks);
    free (ranks);
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("debug: flux_respond_error");
    free (tasks);
    free (ranks);
}

static void debug_interrupt_cb (flux_t *h,
                               flux_msg_handler_t *mh,
                               const flux_msg_t *msg,
                               void *arg)
{
    flux_shell_t *shell = arg;
    struct debug_session *s = get_session (shell);
    const char *ranks_str;
    struct local_task *tasks = NULL;
    size_t ntasks = 0;
    int *ranks = NULL;
    size_t n = 0;
    struct debug_rpc *rpc = NULL;

    if (!s) {
        errno = ENOTSUP;
        goto error;
    }
    if (flux_request_unpack (msg, NULL, "{s:s}", "ranks", &ranks_str) < 0
        || local_tasks (shell, &tasks, &ntasks) < 0
        || select_targets (ranks_str, tasks, ntasks, &ranks, NULL, &n) < 0)
        goto error;
    if (!(rpc = debug_rpc_create (shell, msg, "results")))
        goto error;
    if (debug_session_interrupt (s, ranks, n, debug_respond, rpc) < 0) {
        debug_rpc_destroy (rpc);
        goto error;
    }
    free (tasks);
    free (ranks);
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("debug: flux_respond_error");
    free (tasks);
    free (ranks);
}

static void debug_detach_cb (flux_t *h,
                            flux_msg_handler_t *mh,
                            const flux_msg_t *msg,
                            void *arg)
{
    flux_shell_t *shell = arg;
    struct debug_session *s = get_session (shell);
    const char *ranks_str;
    struct local_task *tasks = NULL;
    size_t ntasks = 0;
    int *ranks = NULL;
    size_t n = 0;
    struct debug_rpc *rpc = NULL;

    if (!s) {
        errno = ENOTSUP;
        goto error;
    }
    if (flux_request_unpack (msg, NULL, "{s:s}", "ranks", &ranks_str) < 0
        || local_tasks (shell, &tasks, &ntasks) < 0
        || select_targets (ranks_str, tasks, ntasks, &ranks, NULL, &n) < 0)
        goto error;
    if (!(rpc = debug_rpc_create (shell, msg, "results")))
        goto error;
    if (debug_session_detach (s, ranks, n, debug_respond, rpc) < 0) {
        debug_rpc_destroy (rpc);
        goto error;
    }
    free (tasks);
    free (ranks);
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("debug: flux_respond_error");
    free (tasks);
    free (ranks);
}

static void debug_status_cb (flux_t *h,
                            flux_msg_handler_t *mh,
                            const flux_msg_t *msg,
                            void *arg)
{
    flux_shell_t *shell = arg;
    struct debug_session *s = get_session (shell);
    const char *ranks_str;
    struct local_task *tasks = NULL;
    size_t ntasks = 0;
    int *ranks = NULL;
    size_t n = 0;
    json_t *targets = NULL;

    if (!s) {
        errno = ENOTSUP;
        goto error;
    }
    if (flux_request_unpack (msg, NULL, "{s:s}", "ranks", &ranks_str) < 0
        || local_tasks (shell, &tasks, &ntasks) < 0
        || select_targets (ranks_str, tasks, ntasks, &ranks, NULL, &n) < 0)
        goto error;
    /* status is synchronous: build the snapshot and respond now. */
    if (!(targets = debug_session_status (s, ranks, n)))
        goto error;
    if (flux_respond_pack (h, msg, "{s:O}", "targets", targets) < 0)
        shell_log_errno ("debug: flux_respond_pack");
    json_decref (targets);
    free (tasks);
    free (ranks);
    return;
error:
    if (flux_respond_error (h, msg, errno, NULL) < 0)
        shell_log_errno ("debug: flux_respond_error");
    free (tasks);
    free (ranks);
}

static int debug_init (flux_plugin_t *p,
                      const char *topic,
                      flux_plugin_arg_t *args,
                      void *data)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);
    flux_reactor_t *r;
    struct debug_session *s;

    if (!shell)
        return -1;
    if (!(r = flux_get_reactor (flux_shell_get_flux (shell)))) {
        shell_log_errno ("debug: flux_get_reactor");
        return -1;
    }
    if (!(s = debug_session_create (r))) {
        shell_log_errno ("debug: debug_session_create");
        return -1;
    }
    /* No aux destructor: the session is torn down explicitly in debug_exit. */
    if (flux_shell_aux_set (shell, "debug::session", s, NULL) < 0) {
        debug_session_destroy (s);
        shell_log_errno ("debug: flux_shell_aux_set");
        return -1;
    }
    if (flux_shell_service_register (shell,
                                     "debug-local.attach",
                                     debug_attach_cb,
                                     shell) < 0
        || flux_shell_service_register (shell,
                                        "debug-local.command",
                                        debug_command_cb,
                                        shell) < 0
        || flux_shell_service_register (shell,
                                        "debug-local.status",
                                        debug_status_cb,
                                        shell) < 0
        || flux_shell_service_register (shell,
                                        "debug-local.detach",
                                        debug_detach_cb,
                                        shell) < 0
        || flux_shell_service_register (shell,
                                        "debug-local.interrupt",
                                        debug_interrupt_cb,
                                        shell) < 0)
        shell_die (1, "debug: flux_shell_service_register");
    return 0;
}

static int debug_exit (flux_plugin_t *p,
                      const char *topic,
                      flux_plugin_arg_t *args,
                      void *data)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);

    if (shell)
        debug_session_destroy (get_session (shell));    /* tears down drivers */
    return 0;
}

struct shell_builtin builtin_debug = {
    .name = FLUX_SHELL_PLUGIN_NAME,
    .init = debug_init,
    .exit = debug_exit,
};

/*
 * vi:ts=4 sw=4 expandtab
 */
