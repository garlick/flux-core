/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mi_driver.c - drive one gdb process attached to one target pid
 *
 * gdb runs in all-stop mode with mi-async on, so execution commands
 * return ^running immediately, and the *stopped and *running records
 * apply to every thread.
 * gdb processes commands in the order written, so a detach written while
 * commands are outstanding completes after they do.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <jansson.h>
#include <flux/core.h>

#include "ccan/str/str.h"
#include "mi_driver.h"

#define CONSOLE_MAX (1024 * 1024)
#define DETACH_TIMEOUT 10.

extern char **environ;

struct mi_command {
    long token;
    mi_driver_result_f cb;
    void *arg;
    flux_watcher_t *timer;
    struct mi_driver *d;
    struct mi_command *next;
};

struct mi_driver {
    flux_reactor_t *r;
    pid_t pid;
    struct mi_driver_ops ops;
    void *arg;
    flux_subprocess_t *gdb;
    flux_watcher_t *kill_timer;
    enum mi_driver_state state;
    char error[256];
    char stderr_line[256];
    char reason[256];
    char *console;          // console output since the last result record
    size_t console_len;
    bool attach_done;
    bool stopped;
    long next_token;
    struct mi_command *commands;
    int refcount;
    bool destroyed;
};

static const char *statestr[] = {
    [MI_DRIVER_ATTACHING] = "attaching",
    [MI_DRIVER_STOPPED] = "stopped",
    [MI_DRIVER_RUNNING] = "running",
    [MI_DRIVER_EXITED] = "exited",
    [MI_DRIVER_DETACHING] = "detaching",
    [MI_DRIVER_DETACHED] = "detached",
    [MI_DRIVER_FAILED] = "failed",
};

static void driver_free (struct mi_driver *d);

/* Callbacks may destroy the driver, so hold a reference across each one.
 */
static void driver_incref (struct mi_driver *d)
{
    d->refcount++;
}

static void driver_decref (struct mi_driver *d)
{
    if (--d->refcount == 0)
        driver_free (d);
}

static bool is_terminal (enum mi_driver_state state)
{
    return state == MI_DRIVER_DETACHED || state == MI_DRIVER_FAILED;
}

static void set_state (struct mi_driver *d, enum mi_driver_state state)
{
    if (d->state == state || is_terminal (d->state))
        return;
    d->state = state;
    if (d->ops.on_state && !d->destroyed) {
        driver_incref (d);
        d->ops.on_state (d, d->arg);
        driver_decref (d);
    }
}

static void command_free (struct mi_command *cmd)
{
    if (cmd) {
        int saved_errno = errno;
        flux_watcher_destroy (cmd->timer);
        free (cmd);
        errno = saved_errno;
    }
}

static void command_unlink (struct mi_driver *d, struct mi_command *cmd)
{
    struct mi_command **pp;

    for (pp = &d->commands; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == cmd) {
            *pp = cmd->next;
            return;
        }
    }
}

static void command_finish (struct mi_driver *d,
                            struct mi_command *cmd,
                            const struct mi_record *rec,
                            int errnum)
{
    command_unlink (d, cmd);
    if (cmd->cb && !d->destroyed) {
        driver_incref (d);
        errno = errnum;
        cmd->cb (d, rec, cmd->arg);
        driver_decref (d);
    }
    command_free (cmd);
}

/* gdb is gone: fail every outstanding command.
 */
static void commands_abort (struct mi_driver *d)
{
    driver_incref (d);
    while (d->commands && !d->destroyed)
        command_finish (d, d->commands, NULL, ECONNRESET);
    driver_decref (d);
}

static void fail (struct mi_driver *d, const char *msg)
{
    if (is_terminal (d->state))
        return;
    snprintf (d->error, sizeof (d->error), "%s", msg);
    driver_incref (d);
    commands_abort (d);
    set_state (d, MI_DRIVER_FAILED);
    driver_decref (d);
}

static int gdb_write (struct mi_driver *d, long token, const char *mi)
{
    char *line;
    int rc;

    if (!d->gdb || !flux_subprocess_active (d->gdb)) {
        errno = ENOTCONN;
        return -1;
    }
    if (asprintf (&line, "%ld%s\n", token, mi) < 0)
        return -1;
    rc = flux_subprocess_write (d->gdb, "stdin", line, strlen (line));
    free (line);
    return rc < 0 ? -1 : 0;
}

static void command_timeout_cb (flux_reactor_t *r,
                                flux_watcher_t *w,
                                int revents,
                                void *arg)
{
    struct mi_command *cmd = arg;
    struct mi_driver *d = cmd->d;

    driver_incref (d);
    command_finish (d, cmd, NULL, ETIMEDOUT);
    fail (d, "gdb command timed out");
    driver_decref (d);
}

static int command_send (struct mi_driver *d,
                         const char *mi,
                         double timeout,
                         mi_driver_result_f cb,
                         void *arg)
{
    struct mi_command *cmd;

    if (!(cmd = calloc (1, sizeof (*cmd))))
        return -1;
    cmd->token = d->next_token++;
    cmd->cb = cb;
    cmd->arg = arg;
    cmd->d = d;
    if (timeout > 0.) {
        if (!(cmd->timer = flux_timer_watcher_create (d->r,
                                                      timeout,
                                                      0.,
                                                      command_timeout_cb,
                                                      cmd)))
            goto error;
    }
    if (gdb_write (d, cmd->token, mi) < 0)
        goto error;
    flux_watcher_start (cmd->timer);
    cmd->next = d->commands;
    d->commands = cmd;
    return 0;
error:
    command_free (cmd);
    return -1;
}

static void attach_settle (struct mi_driver *d)
{
    if (d->state == MI_DRIVER_ATTACHING && d->attach_done && d->stopped)
        set_state (d, MI_DRIVER_STOPPED);
}

static void attach_result_cb (struct mi_driver *d,
                              const struct mi_record *rec,
                              void *arg)
{
    const char *msg = "gdb failed to attach";

    if (d->state != MI_DRIVER_ATTACHING)
        return;
    if (!rec) {
        fail (d, strerror (errno));
        return;
    }
    if (!streq (mi_record_class (rec), "done")) {
        (void)json_unpack (mi_record_results (rec), "{s:s}", "msg", &msg);
        fail (d, msg);
        return;
    }
    d->attach_done = true;
    attach_settle (d);
}

static bool is_exit_reason (const char *reason)
{
    return reason && strstarts (reason, "exited");
}

/* Summarize a *stopped record, e.g. "SIGSEGV in foo () at x.c:42".
 * A stop that only reflects attach or interrupt yields an empty string.
 */
static void set_reason (struct mi_driver *d, json_t *results)
{
    const char *reason = NULL;
    const char *signame = NULL;
    const char *func = NULL;
    const char *file = NULL;
    const char *line = NULL;
    const char *code = NULL;
    const char *what = NULL;
    char where[160] = "";

    (void)json_unpack (results,
                       "{s?s s?s s?s s?{s?s s?s s?s}}",
                       "reason", &reason,
                       "signal-name", &signame,
                       "exit-code", &code,
                       "frame",
                         "func", &func,
                         "file", &file,
                         "line", &line);
    if (func) {
        if (file && line)
            snprintf (where, sizeof (where), " in %s () at %s:%s",
                      func, file, line);
        else
            snprintf (where, sizeof (where), " in %s ()", func);
    }
    if (!reason)
        what = NULL;
    else if (streq (reason, "signal-received"))
        what = signame && !streq (signame, "SIGINT") ? signame : NULL;
    else if (streq (reason, "breakpoint-hit"))
        what = "breakpoint";
    else if (streq (reason, "end-stepping-range")
             || streq (reason, "function-finished")
             || streq (reason, "location-reached"))
        what = "step";
    else if (streq (reason, "watchpoint-trigger")
             || streq (reason, "read-watchpoint-trigger")
             || streq (reason, "access-watchpoint-trigger"))
        what = "watchpoint";
    else if (streq (reason, "exited-signalled")) {
        snprintf (d->reason, sizeof (d->reason), "killed by %s",
                  signame ? signame : "signal");
        return;
    }
    else if (streq (reason, "exited")) {
        snprintf (d->reason, sizeof (d->reason), "exit code %ld",
                  code ? strtol (code, NULL, 8) : 0);
        return;
    }
    else if (streq (reason, "exited-normally")) {
        snprintf (d->reason, sizeof (d->reason), "exit code 0");
        return;
    }
    if (what)
        snprintf (d->reason, sizeof (d->reason), "%s%s", what, where);
    else
        d->reason[0] = '\0';
}

static void handle_exec (struct mi_driver *d, const struct mi_record *rec)
{
    const char *cls = mi_record_class (rec);
    const char *reason = NULL;

    if (streq (cls, "running")) {
        d->stopped = false;
        d->reason[0] = '\0';
        if (d->state == MI_DRIVER_STOPPED)
            set_state (d, MI_DRIVER_RUNNING);
    }
    else if (streq (cls, "stopped")) {
        (void)json_unpack (mi_record_results (rec), "{s?s}", "reason", &reason);
        set_reason (d, mi_record_results (rec));
        d->stopped = true;
        if (is_exit_reason (reason)) {
            if (d->state != MI_DRIVER_DETACHING)
                set_state (d, MI_DRIVER_EXITED);
        }
        else if (d->state == MI_DRIVER_RUNNING)
            set_state (d, MI_DRIVER_STOPPED);
        else
            attach_settle (d);
    }
}

static void console_clear (struct mi_driver *d)
{
    free (d->console);
    d->console = NULL;
    d->console_len = 0;
}

static void console_append (struct mi_driver *d, const char *text)
{
    size_t len = strlen (text);
    char *buf;

    if (d->console_len + len > CONSOLE_MAX)
        return;
    if (!(buf = realloc (d->console, d->console_len + len + 1)))
        return;
    memcpy (buf + d->console_len, text, len + 1);
    d->console = buf;
    d->console_len += len;
}

/* gdb handles commands in order, so console output that precedes a
 * result record belongs to the command that the result completes.
 */
static void handle_result (struct mi_driver *d, const struct mi_record *rec)
{
    long token = mi_record_token (rec);
    struct mi_command *cmd;

    for (cmd = d->commands; cmd != NULL; cmd = cmd->next) {
        if (cmd->token == token) {
            command_finish (d, cmd, rec, 0);
            break;
        }
    }
    console_clear (d);
}

static void handle_record (struct mi_driver *d, const struct mi_record *rec)
{
    switch (mi_record_type (rec)) {
        case MI_RECORD_RESULT:
            handle_result (d, rec);
            break;
        case MI_RECORD_EXEC:
            console_clear (d); // output that preceded an async event
            handle_exec (d, rec);
            // fall through
        case MI_RECORD_STATUS:
        case MI_RECORD_NOTIFY:
            if (d->ops.on_async && !d->destroyed)
                d->ops.on_async (d, rec, d->arg);
            break;
        case MI_RECORD_CONSOLE:
            console_append (d, mi_record_stream (rec));
            break;
        default:
            break;
    }
}

static void gdb_stdout_cb (flux_subprocess_t *p, const char *stream)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");
    const char *line;
    int len;

    if (!d)
        return;
    driver_incref (d);
    while (!d->destroyed
           && (len = flux_subprocess_read_line (p, stream, &line)) > 0) {
        struct mi_record *rec;

        if (!(rec = mi_parse (line)))
            continue;
        handle_record (d, rec);
        mi_record_destroy (rec);
    }
    driver_decref (d);
}

/* Keep the last line of stderr to explain an unexpected exit.
 */
static void gdb_stderr_cb (flux_subprocess_t *p, const char *stream)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");
    const char *line;
    int len;

    if (!d)
        return;
    while ((len = flux_subprocess_read_trimmed_line (p, stream, &line)) > 0)
        snprintf (d->stderr_line, sizeof (d->stderr_line), "%s", line);
}

static void gdb_gone (struct mi_driver *d, const char *msg)
{
    driver_incref (d);
    flux_watcher_stop (d->kill_timer);
    commands_abort (d);
    if (d->state == MI_DRIVER_DETACHING)
        set_state (d, MI_DRIVER_DETACHED);
    else if (d->stderr_line[0] != '\0')
        fail (d, d->stderr_line);
    else
        fail (d, msg);
    driver_decref (d);
}

static void gdb_state_cb (flux_subprocess_t *p, flux_subprocess_state_t state)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");
    char msg[128];

    if (d && state == FLUX_SUBPROCESS_FAILED) {
        snprintf (msg,
                  sizeof (msg),
                  "gdb: %s",
                  strerror (flux_subprocess_fail_errno (p)));
        gdb_gone (d, msg);
    }
}

static void gdb_completion_cb (flux_subprocess_t *p)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");

    if (d)
        gdb_gone (d, "gdb exited unexpectedly");
}

static void kill_timer_cb (flux_reactor_t *r,
                           flux_watcher_t *w,
                           int revents,
                           void *arg)
{
    struct mi_driver *d = arg;
    flux_future_t *f;

    if ((f = flux_subprocess_kill (d->gdb, SIGKILL)))
        flux_future_destroy (f);
}

struct mi_driver *mi_driver_create (flux_reactor_t *r,
                                    pid_t pid,
                                    const struct mi_driver_ops *ops,
                                    void *arg)
{
    struct mi_driver *d;
    flux_cmd_t *cmd = NULL;
    char *av[] = {
        "gdb", "-q", "-nx", "--interpreter=mi3", "-iex", "set mi-async on",
        NULL
    };
    flux_subprocess_ops_t subops = {
        .on_stdout = gdb_stdout_cb,
        .on_stderr = gdb_stderr_cb,
        .on_state_change = gdb_state_cb,
        .on_completion = gdb_completion_cb,
    };
    char mi[64];

    if (!r || pid <= 0 || !ops || !ops->on_state) {
        errno = EINVAL;
        return NULL;
    }
    if (!(d = calloc (1, sizeof (*d))))
        return NULL;
    d->refcount = 1;
    d->r = r;
    d->pid = pid;
    d->ops = *ops;
    d->arg = arg;
    d->next_token = 1;
    d->state = MI_DRIVER_ATTACHING;
    if (!(d->kill_timer = flux_timer_watcher_create (r,
                                                     0.,
                                                     0.,
                                                     kill_timer_cb,
                                                     d))
        || !(cmd = flux_cmd_create (6, av, environ))
        || !(d->gdb = flux_local_exec (r, 0, cmd, &subops))
        || flux_subprocess_aux_set (d->gdb, "mi_driver", d, NULL) < 0)
        goto error;
    snprintf (mi, sizeof (mi), "-target-attach %ld", (long)pid);
    if (command_send (d, mi, 0., attach_result_cb, NULL) < 0)
        goto error;
    flux_cmd_destroy (cmd);
    return d;
error:
    flux_cmd_destroy (cmd);
    mi_driver_destroy (d);
    return NULL;
}

static void driver_free (struct mi_driver *d)
{
    int saved_errno = errno;
    struct mi_command *cmd;

    while ((cmd = d->commands)) {
        d->commands = cmd->next;
        command_free (cmd);
    }
    if (d->gdb) {
        flux_future_t *f;
        (void)flux_subprocess_aux_set (d->gdb, "mi_driver", NULL, NULL);
        if (flux_subprocess_active (d->gdb)
            && (f = flux_subprocess_kill (d->gdb, SIGKILL)))
            flux_future_destroy (f);
        flux_subprocess_destroy (d->gdb);
    }
    flux_watcher_destroy (d->kill_timer);
    free (d->console);
    free (d);
    errno = saved_errno;
}

void mi_driver_destroy (struct mi_driver *d)
{
    if (d && !d->destroyed) {
        d->destroyed = true;
        driver_decref (d);
    }
}

int mi_driver_command (struct mi_driver *d,
                       const char *mi,
                       double timeout,
                       mi_driver_result_f cb,
                       void *arg)
{
    if (!d || !mi) {
        errno = EINVAL;
        return -1;
    }
    switch (d->state) {
        case MI_DRIVER_STOPPED:
        case MI_DRIVER_RUNNING:
        case MI_DRIVER_EXITED:
            break;
        case MI_DRIVER_ATTACHING:
            errno = EAGAIN;
            return -1;
        default:
            errno = ENOTCONN;
            return -1;
    }
    return command_send (d, mi, timeout, cb, arg);
}

/* Ask gdb to detach and exit, which removes any breakpoints from the
 * target.  If gdb has not exited after DETACH_TIMEOUT, kill it.
 * The state becomes DETACHED once gdb is gone.
 */
int mi_driver_detach (struct mi_driver *d)
{
    if (!d) {
        errno = EINVAL;
        return -1;
    }
    if (d->state == MI_DRIVER_DETACHING || is_terminal (d->state))
        return 0;
    if (d->state != MI_DRIVER_EXITED)
        (void)command_send (d, "-target-detach", 0., NULL, NULL);
    (void)command_send (d, "-gdb-exit", 0., NULL, NULL);
    flux_timer_watcher_reset (d->kill_timer, DETACH_TIMEOUT, 0.);
    flux_watcher_start (d->kill_timer);
    set_state (d, MI_DRIVER_DETACHING);
    return 0;
}

enum mi_driver_state mi_driver_state (const struct mi_driver *d)
{
    return d->state;
}

const char *mi_driver_state_string (enum mi_driver_state state)
{
    if (state < 0 || state > MI_DRIVER_FAILED)
        return "unknown";
    return statestr[state];
}

const char *mi_driver_error (const struct mi_driver *d)
{
    return d->state == MI_DRIVER_FAILED ? d->error : NULL;
}

const char *mi_driver_console (const struct mi_driver *d)
{
    return d->console ? d->console : "";
}

const char *mi_driver_reason (const struct mi_driver *d)
{
    if ((d->state == MI_DRIVER_STOPPED || d->state == MI_DRIVER_EXITED)
        && d->reason[0] != '\0')
        return d->reason;
    return NULL;
}

pid_t mi_driver_pid (const struct mi_driver *d)
{
    return d->pid;
}

pid_t mi_driver_gdb_pid (const struct mi_driver *d)
{
    return d->gdb ? flux_subprocess_pid (d->gdb) : -1;
}

// vi:ts=4 sw=4 expandtab
