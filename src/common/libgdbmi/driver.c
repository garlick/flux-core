/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* driver.c - drive one gdb process attached to one target pid
 *
 * See RFC 55 Debugger Requirements and Target States.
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
#include "src/common/libutil/errno_safe.h"
#include "driver.h"

enum {
    OUTPUT_MAX = 1024 * 1024,   // output kept per target
};
#define DETACH_TIMEOUT 10.
#define OUTPUT_DELAY 0.1

extern char **environ;

struct gdbmi_command {
    long token;
    gdbmi_driver_result_f cb;
    void *arg;
    flux_watcher_t *timer;
    struct gdbmi_driver *d;
    struct gdbmi_command *next;
};

struct gdbmi_driver {
    flux_reactor_t *r;
    pid_t pid;
    struct gdbmi_driver_ops ops;
    void *arg;
    flux_subprocess_t *gdb;
    flux_watcher_t *kill_timer;
    enum gdbmi_driver_state state;
    char error[256];
    char stderr_line[256];
    char reason[288];       // fits bkpt (128) + where (160) in set_reason()
    char *output;           // console and log output of the pending command
    size_t output_len;
    char *idle;             // console and log output while no command is
    size_t idle_len;        //   pending
    flux_watcher_t *output_timer;
    bool in_output_cb;
    bool attach_done;
    bool stopped;
    long next_token;
    struct gdbmi_command *commands;
    int refcount;
    bool destroyed;
};

static const char *statestr[] = {
    [GDBMI_DRIVER_ATTACHING] = "attaching",
    [GDBMI_DRIVER_STOPPED] = "stopped",
    [GDBMI_DRIVER_RUNNING] = "running",
    [GDBMI_DRIVER_EXITED] = "exited",
    [GDBMI_DRIVER_DETACHING] = "detaching",
    [GDBMI_DRIVER_DETACHED] = "detached",
    [GDBMI_DRIVER_FAILED] = "failed",
};

static void driver_free (struct gdbmi_driver *d);
static void output_flush (struct gdbmi_driver *d);

/* Callbacks may destroy the driver, so hold a reference across each one.
 */
static void driver_incref (struct gdbmi_driver *d)
{
    d->refcount++;
}

static void driver_decref (struct gdbmi_driver *d)
{
    if (--d->refcount == 0)
        driver_free (d);
}

static bool is_terminal (enum gdbmi_driver_state state)
{
    return state == GDBMI_DRIVER_DETACHED || state == GDBMI_DRIVER_FAILED;
}

static void set_state (struct gdbmi_driver *d, enum gdbmi_driver_state state)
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

static void command_free (struct gdbmi_command *cmd)
{
    if (cmd) {
        int saved_errno = errno;
        flux_watcher_destroy (cmd->timer);
        free (cmd);
        errno = saved_errno;
    }
}

static void command_unlink (struct gdbmi_driver *d, struct gdbmi_command *cmd)
{
    struct gdbmi_command **pp;

    for (pp = &d->commands; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == cmd) {
            *pp = cmd->next;
            return;
        }
    }
}

static void command_finish (struct gdbmi_driver *d,
                            struct gdbmi_command *cmd,
                            const struct gdbmi_record *rec,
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
static void commands_abort (struct gdbmi_driver *d)
{
    driver_incref (d);
    while (d->commands && !d->destroyed)
        command_finish (d, d->commands, NULL, ECONNRESET);
    driver_decref (d);
}

static void fail (struct gdbmi_driver *d, const char *msg)
{
    if (is_terminal (d->state))
        return;
    snprintf (d->error, sizeof (d->error), "%s", msg);
    driver_incref (d);
    commands_abort (d);
    set_state (d, GDBMI_DRIVER_FAILED);
    driver_decref (d);
}

static int gdb_write (struct gdbmi_driver *d, long token, const char *mi)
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
    struct gdbmi_command *cmd = arg;
    struct gdbmi_driver *d = cmd->d;

    driver_incref (d);
    command_finish (d, cmd, NULL, ETIMEDOUT);
    fail (d, "gdb command timed out");
    driver_decref (d);
}

static int command_send (struct gdbmi_driver *d,
                         const char *mi,
                         double timeout,
                         gdbmi_driver_result_f cb,
                         void *arg)
{
    struct gdbmi_command *cmd;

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
    driver_incref (d);
    output_flush (d);
    if (d->destroyed) {
        driver_decref (d);
        errno = ENOTCONN;
        goto error;
    }
    driver_decref (d);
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

static void attach_settle (struct gdbmi_driver *d)
{
    if (d->state == GDBMI_DRIVER_ATTACHING && d->attach_done && d->stopped)
        set_state (d, GDBMI_DRIVER_STOPPED);
}

static void attach_result_cb (struct gdbmi_driver *d,
                              const struct gdbmi_record *rec,
                              void *arg)
{
    const char *msg = "gdb failed to attach";

    if (d->state != GDBMI_DRIVER_ATTACHING)
        return;
    if (!rec) {
        fail (d, strerror (errno));
        return;
    }
    if (!streq (gdbmi_record_class (rec), "done")) {
        (void)json_unpack (gdbmi_record_results (rec), "{s:s}", "msg", &msg);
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

/* Return the watchpoint number of a *stopped record as a string.
 */
static const char *watchpoint_number (json_t *results)
{
    const char *keys[] = { "wpt", "hw-rwpt", "hw-awpt", NULL };
    const char *number = NULL;

    for (int i = 0; keys[i] && !number; i++)
        (void)json_unpack (results, "{s?{s?s}}", keys[i], "number", &number);
    return number;
}

/* Summarize a *stopped record, e.g. "SIGSEGV in foo () at x.c:42".
 * A stop that only reflects attach or interrupt yields an empty string.
 */
static void set_reason (struct gdbmi_driver *d, json_t *results)
{
    const char *reason = NULL;
    const char *signame = NULL;
    const char *func = NULL;
    const char *file = NULL;
    const char *line = NULL;
    const char *code = NULL;
    const char *bkptno = NULL;
    const char *wptno = NULL;
    const char *oldval = NULL;
    const char *newval = NULL;
    const char *what = NULL;
    char bkpt[128];
    char where[160] = "";

    (void)json_unpack (results,
                       "{s?s s?s s?s s?s s?{s?s s?s s?s}}",
                       "reason", &reason,
                       "signal-name", &signame,
                       "exit-code", &code,
                       "bkptno", &bkptno,
                       "frame",
                         "func", &func,
                         "file", &file,
                         "line", &line);
    wptno = watchpoint_number (results);
    (void)json_unpack (results,
                       "{s?{s?s s?s}}",
                       "value",
                         "old", &oldval,
                         "new", &newval);
    if (!newval) // a read watchpoint reports only "value"
        (void)json_unpack (results, "{s?{s?s}}", "value", "value", &newval);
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
    else if (streq (reason, "breakpoint-hit")) {
        if (bkptno) {
            snprintf (bkpt, sizeof (bkpt), "breakpoint %s", bkptno);
            what = bkpt;
        }
        else
            what = "breakpoint";
    }
    else if (streq (reason, "end-stepping-range")
             || streq (reason, "function-finished")
             || streq (reason, "location-reached"))
        what = "step";
    else if (streq (reason, "watchpoint-trigger")
             || streq (reason, "read-watchpoint-trigger")
             || streq (reason, "access-watchpoint-trigger")) {
        if (wptno && oldval && newval)
            snprintf (bkpt, sizeof (bkpt), "watchpoint %s (%s -> %s)",
                      wptno, oldval, newval);
        else if (wptno && newval)
            snprintf (bkpt, sizeof (bkpt), "watchpoint %s (%s)",
                      wptno, newval);
        else
            snprintf (bkpt, sizeof (bkpt), "watchpoint%s%s",
                      wptno ? " " : "", wptno ? wptno : "");
        what = bkpt;
    }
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

static void handle_exec (struct gdbmi_driver *d, const struct gdbmi_record *rec)
{
    const char *cls = gdbmi_record_class (rec);
    const char *reason = NULL;

    if (streq (cls, "running")) {
        d->stopped = false;
        d->reason[0] = '\0';
        if (d->state == GDBMI_DRIVER_STOPPED)
            set_state (d, GDBMI_DRIVER_RUNNING);
    }
    else if (streq (cls, "stopped")) {
        (void)json_unpack (gdbmi_record_results (rec),
                           "{s?s}",
                           "reason", &reason);
        set_reason (d, gdbmi_record_results (rec));
        d->stopped = true;
        if (is_exit_reason (reason)) {
            if (d->state != GDBMI_DRIVER_DETACHING)
                set_state (d, GDBMI_DRIVER_EXITED);
        }
        else if (d->state == GDBMI_DRIVER_RUNNING)
            set_state (d, GDBMI_DRIVER_STOPPED);
        else
            attach_settle (d);
    }
}

/* A thread-group-exited notify on a stopped target means it was killed.
 * A running target that exits is reported by the *stopped record that
 * follows.
 */
static void handle_notify (struct gdbmi_driver *d,
                           const struct gdbmi_record *rec)
{
    if (streq (gdbmi_record_class (rec), "thread-group-exited")
        && d->stopped
        && d->state == GDBMI_DRIVER_STOPPED) {
        snprintf (d->reason, sizeof (d->reason), "killed by SIGKILL");
        set_state (d, GDBMI_DRIVER_EXITED);
    }
}

static void stream_clear (char **bufp, size_t *lenp)
{
    free (*bufp);
    *bufp = NULL;
    *lenp = 0;
}

static void stream_append (char **bufp, size_t *lenp, const char *text)
{
    size_t len = strlen (text);
    char *buf;

    if (*lenp + len > OUTPUT_MAX)
        return;
    if (!(buf = realloc (*bufp, *lenp + len + 1)))
        return;
    memcpy (buf + *lenp, text, len + 1);
    *bufp = buf;
    *lenp += len;
}

/* Report console and log output written while no command was pending.
 * Output written while attaching or detaching is discarded.
 */
static void output_flush (struct gdbmi_driver *d)
{
    flux_watcher_stop (d->output_timer);
    if (!d->idle)
        return;
    if (d->state != GDBMI_DRIVER_ATTACHING
        && d->state != GDBMI_DRIVER_DETACHING
        && d->ops.on_output
        && !d->destroyed) {
        driver_incref (d);
        d->in_output_cb = true;
        d->ops.on_output (d, d->arg);
        d->in_output_cb = false;
        if (!d->destroyed)
            stream_clear (&d->idle, &d->idle_len);
        driver_decref (d);
        return;
    }
    stream_clear (&d->idle, &d->idle_len);
}

static void output_timer_cb (flux_reactor_t *r,
                             flux_watcher_t *w,
                             int revents,
                             void *arg)
{
    struct gdbmi_driver *d = arg;

    driver_incref (d);
    output_flush (d);
    driver_decref (d);
}

/* Output written while a command is pending belongs to it.  Other output
 * is batched for OUTPUT_DELAY.  See RFC 55 Debugger Output.
 */
static void output_append (struct gdbmi_driver *d,
                           const struct gdbmi_record *rec)
{
    const char *text = gdbmi_record_stream (rec);

    if (d->commands) {
        stream_append (&d->output, &d->output_len, text);
        return;
    }
    stream_append (&d->idle, &d->idle_len, text);
    if (!flux_watcher_is_active (d->output_timer)) {
        flux_timer_watcher_reset (d->output_timer, OUTPUT_DELAY, 0.);
        flux_watcher_start (d->output_timer);
    }
}

static void handle_result (struct gdbmi_driver *d,
                           const struct gdbmi_record *rec)
{
    long token = gdbmi_record_token (rec);
    struct gdbmi_command *cmd;

    for (cmd = d->commands; cmd != NULL; cmd = cmd->next) {
        if (cmd->token == token) {
            command_finish (d, cmd, rec, 0);
            break;
        }
    }
    stream_clear (&d->output, &d->output_len);
}

static void handle_record (struct gdbmi_driver *d,
                           const struct gdbmi_record *rec)
{
    switch (gdbmi_record_type (rec)) {
        case GDBMI_RECORD_RESULT:
            handle_result (d, rec);
            break;
        case GDBMI_RECORD_EXEC:
            output_flush (d); // report output before the state change
            handle_exec (d, rec);
            // fall through
        case GDBMI_RECORD_STATUS:
        case GDBMI_RECORD_NOTIFY:
            if (gdbmi_record_type (rec) == GDBMI_RECORD_NOTIFY)
                handle_notify (d, rec);
            if (d->ops.on_async && !d->destroyed)
                d->ops.on_async (d, rec, d->arg);
            break;
        case GDBMI_RECORD_CONSOLE:
        case GDBMI_RECORD_LOG:
            output_append (d, rec);
            break;
        default:
            break;
    }
}

static void gdb_stdout_cb (flux_subprocess_t *p, const char *stream)
{
    struct gdbmi_driver *d = flux_subprocess_aux_get (p, "gdbmi_driver");
    const char *line;
    int len;

    if (!d)
        return;
    driver_incref (d);
    while (!d->destroyed
           && (len = flux_subprocess_read_line (p, stream, &line)) > 0) {
        struct gdbmi_record *rec;

        if (!(rec = gdbmi_parse (line)))
            continue;
        handle_record (d, rec);
        gdbmi_record_destroy (rec);
    }
    driver_decref (d);
}

/* Keep the last line of stderr to explain an unexpected exit.
 */
static void gdb_stderr_cb (flux_subprocess_t *p, const char *stream)
{
    struct gdbmi_driver *d = flux_subprocess_aux_get (p, "gdbmi_driver");
    const char *line;
    int len;

    if (!d)
        return;
    while ((len = flux_subprocess_read_trimmed_line (p, stream, &line)) > 0)
        snprintf (d->stderr_line, sizeof (d->stderr_line), "%s", line);
}

static void gdb_gone (struct gdbmi_driver *d, const char *msg)
{
    driver_incref (d);
    flux_watcher_stop (d->kill_timer);
    output_flush (d);
    commands_abort (d);
    if (d->state == GDBMI_DRIVER_DETACHING) {
        // continue a task that may have a pending SIGSTOP from exec
        if (d->pid > 0)
            (void)kill (d->pid, SIGCONT);
        set_state (d, GDBMI_DRIVER_DETACHED);
    }
    else if (d->stderr_line[0] != '\0')
        fail (d, d->stderr_line);
    else
        fail (d, msg);
    driver_decref (d);
}

static void gdb_state_cb (flux_subprocess_t *p, flux_subprocess_state_t state)
{
    struct gdbmi_driver *d = flux_subprocess_aux_get (p, "gdbmi_driver");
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
    struct gdbmi_driver *d = flux_subprocess_aux_get (p, "gdbmi_driver");

    if (d)
        gdb_gone (d, "gdb exited unexpectedly");
}

static void kill_timer_cb (flux_reactor_t *r,
                           flux_watcher_t *w,
                           int revents,
                           void *arg)
{
    struct gdbmi_driver *d = arg;
    flux_future_t *f;

    if ((f = flux_subprocess_kill (d->gdb, SIGKILL)))
        flux_future_destroy (f);
}

struct gdbmi_driver *gdbmi_driver_create (flux_reactor_t *r,
                                          pid_t pid,
                                          const struct gdbmi_driver_ops *ops,
                                          void *arg)
{
    struct gdbmi_driver *d;
    flux_cmd_t *cmd = NULL;
    // See RFC 55 Debugger Requirements.
    char *av[] = {
        "gdb", "-q", "-nx", "--interpreter=mi3",
        "-iex", "set mi-async on",
        "-iex", "handle SIGSTOP nostop noprint nopass",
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
    d->state = GDBMI_DRIVER_ATTACHING;
    if (!(d->kill_timer = flux_timer_watcher_create (r,
                                                     0.,
                                                     0.,
                                                     kill_timer_cb,
                                                     d))
        || !(d->output_timer = flux_timer_watcher_create (r,
                                                          0.,
                                                          0.,
                                                          output_timer_cb,
                                                          d))
        || !(cmd = flux_cmd_create (sizeof (av) / sizeof (av[0]) - 1,
                                    av,
                                    environ))
        || !(d->gdb = flux_local_exec (r, 0, cmd, &subops))
        || flux_subprocess_aux_set (d->gdb, "gdbmi_driver", d, NULL) < 0)
        goto error;
    snprintf (mi, sizeof (mi), "-target-attach %ld", (long)pid);
    if (command_send (d, mi, 0., attach_result_cb, NULL) < 0)
        goto error;
    flux_cmd_destroy (cmd);
    return d;
error:
    ERRNO_SAFE_WRAP (flux_cmd_destroy, cmd);
    ERRNO_SAFE_WRAP (gdbmi_driver_destroy, d);
    return NULL;
}

static void driver_free (struct gdbmi_driver *d)
{
    int saved_errno = errno;
    struct gdbmi_command *cmd;

    while ((cmd = d->commands)) {
        d->commands = cmd->next;
        command_free (cmd);
    }
    if (d->gdb) {
        flux_future_t *f;
        (void)flux_subprocess_aux_set (d->gdb, "gdbmi_driver", NULL, NULL);
        if (flux_subprocess_active (d->gdb)
            && (f = flux_subprocess_kill (d->gdb, SIGKILL)))
            flux_future_destroy (f);
        flux_subprocess_destroy (d->gdb);
    }
    flux_watcher_destroy (d->kill_timer);
    flux_watcher_destroy (d->output_timer);
    free (d->output);
    free (d->idle);
    free (d);
    errno = saved_errno;
}

void gdbmi_driver_destroy (struct gdbmi_driver *d)
{
    if (d && !d->destroyed) {
        d->destroyed = true;
        driver_decref (d);
    }
}

int gdbmi_driver_command (struct gdbmi_driver *d,
                          const char *mi,
                          double timeout,
                          gdbmi_driver_result_f cb,
                          void *arg)
{
    if (!d || !mi) {
        errno = EINVAL;
        return -1;
    }
    switch (d->state) {
        case GDBMI_DRIVER_STOPPED:
        case GDBMI_DRIVER_RUNNING:
        case GDBMI_DRIVER_EXITED:
            break;
        case GDBMI_DRIVER_ATTACHING:
            errno = EAGAIN;
            return -1;
        default:
            errno = ENOTCONN;
            return -1;
    }
    return command_send (d, mi, timeout, cb, arg);
}

/* Detach and exit gdb as in RFC 55 gdbmi.detach.  If gdb has not exited
 * after DETACH_TIMEOUT, kill it.  The state becomes DETACHED once gdb is
 * gone.
 */
int gdbmi_driver_detach (struct gdbmi_driver *d)
{
    if (!d) {
        errno = EINVAL;
        return -1;
    }
    if (d->state == GDBMI_DRIVER_DETACHING || is_terminal (d->state))
        return 0;
    if (d->state != GDBMI_DRIVER_EXITED)
        (void)command_send (d, "-target-detach", 0., NULL, NULL);
    (void)command_send (d, "-gdb-exit", 0., NULL, NULL);
    flux_timer_watcher_reset (d->kill_timer, DETACH_TIMEOUT, 0.);
    flux_watcher_start (d->kill_timer);
    set_state (d, GDBMI_DRIVER_DETACHING);
    return 0;
}

enum gdbmi_driver_state gdbmi_driver_state (const struct gdbmi_driver *d)
{
    return d->state;
}

const char *gdbmi_driver_state_string (enum gdbmi_driver_state state)
{
    if (state < 0 || state > GDBMI_DRIVER_FAILED)
        return "unknown";
    return statestr[state];
}

const char *gdbmi_driver_error (const struct gdbmi_driver *d)
{
    return d->state == GDBMI_DRIVER_FAILED ? d->error : NULL;
}

const char *gdbmi_driver_output (const struct gdbmi_driver *d)
{
    const char *s = d->in_output_cb ? d->idle : d->output;
    return s ? s : "";
}

const char *gdbmi_driver_reason (const struct gdbmi_driver *d)
{
    if ((d->state == GDBMI_DRIVER_STOPPED || d->state == GDBMI_DRIVER_EXITED)
        && d->reason[0] != '\0')
        return d->reason;
    return NULL;
}

pid_t gdbmi_driver_pid (const struct gdbmi_driver *d)
{
    return d->pid;
}

pid_t gdbmi_driver_gdb_pid (const struct gdbmi_driver *d)
{
    return d->gdb ? flux_subprocess_pid (d->gdb) : -1;
}

// vi:ts=4 sw=4 expandtab
