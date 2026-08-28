/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mi_driver.c - asynchronous gdb/MI driver object
 *
 * This driver spawns `gdb --interpreter=mi3 -nx` on a reactor, drains its
 * stdout through mi_stream/mi_parse without ever blocking (design §3.3/§7.1),
 * runs the async startup + attach sequence, tracks per-target stopped/running
 * state, delivers unsolicited async records, correlates command replies to
 * per-command callbacks by token (with per-command timeouts), and tears the
 * subprocess down cleanly.  See mi_driver.h for the API.
 *
 * MI version: this driver pins mi3 (gdb >= 9.1).  mi3 emits well-formed
 * multi-location breakpoint output natively, so the mi2-era
 * fix-multi-location-breakpoint-output workaround (§3.7) is not needed and is
 * not used; that maintenance setting has also been removed in current gdb.
 *
 * Startup state machine.  MI drives one command at a time: a command is
 * written to gdb's stdin and the *next* ^result record is its reply (async
 * *exec / =notify records interleave but never carry a ^ class), so a single
 * step index correlates replies without token bookkeeping (that is the next
 * slice's job).  While in STARTUP the driver walks:
 *
 *   -gdb-version      -> latch the version from the ~console banner, then gate
 *                        it (>= 9.1); a failure fires on_ready(err).
 *   -gdb-set mi-async 1  (execution commands return immediately; §3.1)
 *   -gdb-set non-stop on (examine one thread while others run; §3.1)
 *   -target-attach <pid> -> on ^done, fire on_ready(0) => READY.
 *
 * Any startup command answering ^error (e.g. attach denied by ptrace_scope)
 * fires on_ready(err).  After READY, unsolicited *stopped / *running update
 * the stopped flag (§3.3) and, with all =notify/+status records, are delivered
 * to on_async.  An unexpected gdb exit fires on_exit.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/types.h>
#include <jansson.h>

#include <flux/core.h>

#include "ccan/str/str.h"
#include "mi_driver.h"
#include "mi_stream.h"

extern char **environ;

/* gdb minimum version: mi3 (the pinned MI dialect) first appeared in gdb 9.1. */
#define MI_DRIVER_GDB_VERSION_MAJOR 9
#define MI_DRIVER_GDB_VERSION_MINOR 1

enum mi_driver_state {
    MI_DRIVER_STARTUP,      /* walking the startup + attach sequence       */
    MI_DRIVER_READY,        /* attached; on_ready(0) fired                 */
    MI_DRIVER_FAILED,       /* on_ready(err != 0) fired, or gdb died early */
};

/* Startup step: which command's ^result the driver is awaiting. */
enum mi_driver_step {
    STEP_VERSION,           /* -gdb-version        */
    STEP_MI_ASYNC,          /* -gdb-set mi-async 1 */
    STEP_NON_STOP,          /* -gdb-set non-stop on */
    STEP_ATTACH,            /* -target-attach <pid> */
    STEP_DONE,
};

/* One outstanding token-correlated command (§3.5). */
struct mi_command {
    long token;
    mi_driver_result_f cb;
    void *arg;
    flux_watcher_t *timer;          /* per-command timeout; NULL if none    */
    struct mi_driver *d;
    struct mi_command *next;        /* singly linked list of outstanding    */
};

struct mi_driver {
    flux_reactor_t *r;
    pid_t pid;                      /* target pid to attach to              */
    mi_driver_ops_t ops;
    void *arg;
    flux_cmd_t *cmd;
    flux_subprocess_t *gdb;
    struct mi_stream *stream;
    enum mi_driver_state state;
    enum mi_driver_step step;       /* startup step awaiting a ^result      */
    unsigned version_major;
    unsigned version_minor;
    bool have_version;
    bool stopped;                   /* target stopped (from *exec records)  */
    bool unresponsive;              /* a command timed out (§7.1)           */
    bool exit_notified;             /* on_exit has fired (fire at most once) */
    long next_token;                /* next command token to allocate       */
    struct mi_command *commands;    /* outstanding commands awaiting ^result */
};

/* Extract "major.minor" from a gdb version banner line.  The banner has the
 * form "GNU gdb (<pkg version>) <upstream version>"; the distro package
 * version in parentheses may itself contain digits (e.g. Ubuntu
 * "17.1-2ubuntu1"), so take the *last* "N.N" match on the line, which is the
 * upstream version on Debian/Ubuntu and the only "N.N" on RHEL-family banners
 * ("... Red Hat Enterprise Linux 8.2-...").  Returns 0 on success, -1 if no
 * "N.N" pattern is present.
 */
static int parse_version (const char *s, unsigned *major, unsigned *minor)
{
    const char *p;
    bool found = false;

    for (p = s; *p != '\0'; p++) {
        unsigned a, b;

        if (!isdigit ((unsigned char)*p))
            continue;
        if (p != s && isdigit ((unsigned char)p[-1]))
            continue;               /* interior of a longer number */
        if (sscanf (p, "%u.%u", &a, &b) == 2) {
            *major = a;
            *minor = b;
            found = true;           /* keep scanning; last match wins */
        }
    }
    return found ? 0 : -1;
}

static bool version_ok (unsigned major, unsigned minor)
{
    if (major != MI_DRIVER_GDB_VERSION_MAJOR)
        return major > MI_DRIVER_GDB_VERSION_MAJOR;
    return minor >= MI_DRIVER_GDB_VERSION_MINOR;
}

static void finish_startup (struct mi_driver *d, int err)
{
    if (d->state != MI_DRIVER_STARTUP)
        return;
    d->state = err ? MI_DRIVER_FAILED : MI_DRIVER_READY;
    if (d->ops.on_ready)
        d->ops.on_ready (d, err, d->arg);
}

static void notify_exit (struct mi_driver *d)
{
    if (d->state == MI_DRIVER_STARTUP) {
        finish_startup (d, ECHILD);     /* gdb exited before becoming ready */
        return;
    }
    if (d->state == MI_DRIVER_READY && !d->exit_notified) {
        d->exit_notified = true;
        if (d->ops.on_exit)
            d->ops.on_exit (d, d->arg);
    }
}

/* Check the gate on the ^result following -gdb-version.  On failure, fire
 * on_ready(err) and return false; on success return true. */
static bool version_gate_ok (struct mi_driver *d)
{
    if (!d->have_version) {
        fprintf (stderr, "mi_driver: could not determine gdb version\n");
        finish_startup (d, EPROTO);
        return false;
    }
    if (!version_ok (d->version_major, d->version_minor)) {
        fprintf (stderr,
                 "mi_driver: gdb >= %d.%d required, found %u.%u\n",
                 MI_DRIVER_GDB_VERSION_MAJOR,
                 MI_DRIVER_GDB_VERSION_MINOR,
                 d->version_major,
                 d->version_minor);
        finish_startup (d, ENOTSUP);
        return false;
    }
    return true;
}

/* If rec is a ^error, log gdb's message, fail startup, and return true. */
static bool result_is_error (struct mi_driver *d, const struct mi_record *rec)
{
    const char *cls = mi_record_class (rec);
    json_t *results;
    const char *msg = NULL;

    if (!cls || !streq (cls, "error"))
        return false;
    if ((results = mi_record_results (rec)))
        (void)json_unpack (results, "{s:s}", "msg", &msg);
    fprintf (stderr, "mi_driver: gdb: %s\n", msg ? msg : "command failed");
    finish_startup (d, EPROTO);
    return true;
}

/* Write one MI command (a newline is appended) to gdb's stdin. */
static int gdb_write (struct mi_driver *d, const char *cmd)
{
    if (flux_subprocess_write (d->gdb, "stdin", cmd, strlen (cmd)) < 0
        || flux_subprocess_write (d->gdb, "stdin", "\n", 1) < 0)
        return -1;
    return 0;
}

/* Issue the command for step `next` and record that we now await its reply.
 * On a write failure, fail startup. */
static void send_step (struct mi_driver *d,
                       const char *cmd,
                       enum mi_driver_step next)
{
    if (gdb_write (d, cmd) < 0) {
        finish_startup (d, errno);
        return;
    }
    d->step = next;
}

static void send_attach (struct mi_driver *d)
{
    char cmd[64];

    snprintf (cmd, sizeof (cmd), "-target-attach %ld", (long)d->pid);
    send_step (d, cmd, STEP_ATTACH);
}

/* Advance the startup sequence on a ^result record. */
static void startup_advance (struct mi_driver *d, const struct mi_record *rec)
{
    if (result_is_error (d, rec))       /* fired on_ready(err) already */
        return;
    switch (d->step) {
        case STEP_VERSION:
            if (version_gate_ok (d))
                send_step (d, "-gdb-set mi-async 1", STEP_MI_ASYNC);
            break;
        case STEP_MI_ASYNC:
            send_step (d, "-gdb-set non-stop on", STEP_NON_STOP);
            break;
        case STEP_NON_STOP:
            send_attach (d);
            break;
        case STEP_ATTACH:
            d->step = STEP_DONE;
            finish_startup (d, 0);      /* attached and ready */
            break;
        default:
            break;
    }
}

/* Update stopped/running state from an *exec record (§3.3). */
static void update_run_state (struct mi_driver *d, const struct mi_record *rec)
{
    const char *cls = mi_record_class (rec);

    if (cls) {
        if (streq (cls, "stopped"))
            d->stopped = true;
        else if (streq (cls, "running"))
            d->stopped = false;
    }
}

static void deliver_async (struct mi_driver *d, const struct mi_record *rec)
{
    if (d->ops.on_async)
        d->ops.on_async (d, rec, d->arg);
}

/* Unlink cmd from the outstanding list (no-op if not present). */
static void command_unlink (struct mi_driver *d, struct mi_command *cmd)
{
    struct mi_command **pp = &d->commands;

    while (*pp) {
        if (*pp == cmd) {
            *pp = cmd->next;
            cmd->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

/* Free an unlinked command, destroying its timeout watcher.  Safe to call from
 * within the command's own timeout callback (the fired one-shot timer is
 * already inactive). */
static void command_free (struct mi_command *cmd)
{
    if (cmd) {
        flux_watcher_destroy (cmd->timer);
        free (cmd);
    }
}

static struct mi_command *command_find (struct mi_driver *d, long token)
{
    struct mi_command *cmd;

    for (cmd = d->commands; cmd != NULL; cmd = cmd->next) {
        if (cmd->token == token)
            return cmd;
    }
    return NULL;
}

static void cmd_timeout_cb (flux_reactor_t *r,
                           flux_watcher_t *w,
                           int revents,
                           void *arg)
{
    struct mi_command *cmd = arg;
    struct mi_driver *d = cmd->d;

    d->unresponsive = true;             /* §7.1: report unresponsive */
    command_unlink (d, cmd);
    errno = ETIMEDOUT;
    if (cmd->cb)
        cmd->cb (d, cmd->token, NULL, cmd->arg);
    command_free (cmd);
}

/* Correlate a ^result (when READY) to its outstanding command by token.  A
 * result with no matching command (unknown or already-timed-out token) is
 * ignored. */
static void command_complete (struct mi_driver *d, const struct mi_record *rec)
{
    long token = mi_record_token (rec);
    struct mi_command *cmd;

    if (token < 0 || !(cmd = command_find (d, token)))
        return;
    command_unlink (d, cmd);
    if (cmd->cb)
        cmd->cb (d, token, rec, cmd->arg);
    command_free (cmd);
}

static void handle_record (struct mi_driver *d, const struct mi_record *rec)
{
    switch (mi_record_type (rec)) {
        case MI_RECORD_CONSOLE:
            /* Latch the gdb version from the startup/-gdb-version banner. */
            if (d->state == MI_DRIVER_STARTUP && !d->have_version) {
                const char *s = mi_record_stream (rec);
                unsigned major, minor;
                if (s
                    && strstr (s, "GNU gdb") != NULL
                    && parse_version (s, &major, &minor) == 0) {
                    d->version_major = major;
                    d->version_minor = minor;
                    d->have_version = true;
                }
            }
            break;
        case MI_RECORD_RESULT:
            /* A command reply: it drives the startup sequence, or once READY
             * correlates to an outstanding mi_driver_command() by token. */
            if (d->state == MI_DRIVER_STARTUP)
                startup_advance (d, rec);
            else
                command_complete (d, rec);
            break;
        case MI_RECORD_EXEC:
            update_run_state (d, rec);
            deliver_async (d, rec);
            break;
        case MI_RECORD_STATUS:
        case MI_RECORD_NOTIFY:
            deliver_async (d, rec);
            break;
        default:
            /* Console (handled above), target/log streams, and the prompt are
             * not acted on. */
            break;
    }
}

static void gdb_stdout_cb (flux_subprocess_t *p, const char *stream)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");
    const char *buf;
    int len;

    if (!d)
        return;
    if ((len = flux_subprocess_read (p, stream, &buf)) <= 0)
        return;                     /* len == 0 is EOF, handled by state cb */
    if (mi_stream_push (d->stream, buf, len) < 0) {
        finish_startup (d, errno);
        return;
    }
    for (;;) {
        struct mi_record *rec;

        errno = 0;
        if (!(rec = mi_stream_next (d->stream))) {
            if (errno == EPROTO)
                continue;           /* malformed line consumed; keep draining */
            break;                  /* errno == 0: await more bytes */
        }
        handle_record (d, rec);
        mi_record_destroy (rec);
    }
}

static void gdb_stderr_cb (flux_subprocess_t *p, const char *stream)
{
    const char *buf;

    /* Drain gdb's stderr so the callback does not spin.  This slice does not
     * act on the diagnostics; a later slice may surface them. */
    (void)flux_subprocess_read (p, stream, &buf);
}

static void gdb_state_cb (flux_subprocess_t *p, flux_subprocess_state_t state)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");

    if (!d)
        return;
    if (state == FLUX_SUBPROCESS_FAILED) {
        int err = flux_subprocess_fail_errno (p);
        if (d->state == MI_DRIVER_STARTUP)
            finish_startup (d, err ? err : ECHILD);
        else
            notify_exit (d);
    }
    else if (state == FLUX_SUBPROCESS_EXITED)
        notify_exit (d);
}

static void gdb_completion_cb (flux_subprocess_t *p)
{
    struct mi_driver *d = flux_subprocess_aux_get (p, "mi_driver");

    if (d)
        notify_exit (d);
}

struct mi_driver *mi_driver_create (flux_reactor_t *r,
                                    pid_t pid,
                                    const mi_driver_ops_t *ops,
                                    void *arg)
{
    struct mi_driver *d;
    char *av[] = { "gdb", "--interpreter=mi3", "-nx", NULL };
    flux_subprocess_ops_t subops = {
        .on_stdout = gdb_stdout_cb,
        .on_stderr = gdb_stderr_cb,
        .on_state_change = gdb_state_cb,
        .on_completion = gdb_completion_cb,
    };

    if (!r) {
        errno = EINVAL;
        return NULL;
    }
    if (!(d = calloc (1, sizeof (*d))))
        return NULL;
    d->r = r;
    d->pid = pid;
    if (ops)
        d->ops = *ops;
    d->arg = arg;
    d->state = MI_DRIVER_STARTUP;
    d->step = STEP_VERSION;
    d->next_token = 1;
    if (!(d->stream = mi_stream_create ()))
        goto error;
    if (!(d->cmd = flux_cmd_create (3, av, environ)))
        goto error;
    if (!(d->gdb = flux_local_exec (r, 0, d->cmd, &subops)))
        goto error;
    if (flux_subprocess_aux_set (d->gdb, "mi_driver", d, NULL) < 0)
        goto error;
    /* Kick off the startup sequence with -gdb-version; its ^result gates the
     * version and then walks mi-async -> non-stop -> attach.  Writing now is
     * safe: a local subprocess is RUNNING on return from flux_local_exec() and
     * the write buffers into the reactor. */
    if (gdb_write (d, "-gdb-version") < 0)
        goto error;
    return d;
error:
    mi_driver_destroy (d);
    return NULL;
}

void mi_driver_destroy (struct mi_driver *d)
{
    if (d) {
        int saved_errno = errno;
        struct mi_command *cmd;
        if (d->gdb) {
            flux_future_t *f = flux_subprocess_kill (d->gdb, SIGKILL);
            flux_future_destroy (f);
            flux_subprocess_destroy (d->gdb);
        }
        while ((cmd = d->commands)) {   /* cancel outstanding commands */
            d->commands = cmd->next;
            command_free (cmd);
        }
        flux_cmd_destroy (d->cmd);
        mi_stream_destroy (d->stream);
        free (d);
        errno = saved_errno;
    }
}

pid_t mi_driver_pid (const struct mi_driver *d)
{
    return d ? d->pid : -1;
}

pid_t mi_driver_gdb_pid (const struct mi_driver *d)
{
    return d && d->gdb ? flux_subprocess_pid (d->gdb) : -1;
}

bool mi_driver_is_stopped (const struct mi_driver *d)
{
    return d ? d->stopped : false;
}

long mi_driver_command (struct mi_driver *d,
                        const char *mi,
                        double timeout,
                        mi_driver_result_f cb,
                        void *arg)
{
    struct mi_command *cmd;
    char *line = NULL;
    size_t linesz;

    if (!d || !mi) {
        errno = EINVAL;
        return -1;
    }
    if (d->state != MI_DRIVER_READY) {
        errno = ENOTCONN;
        return -1;
    }
    if (d->unresponsive) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (!(cmd = calloc (1, sizeof (*cmd))))
        return -1;
    cmd->token = d->next_token++;
    cmd->cb = cb;
    cmd->arg = arg;
    cmd->d = d;
    if (timeout > 0) {
        cmd->timer = flux_timer_watcher_create (d->r,
                                                timeout,
                                                0.,
                                                cmd_timeout_cb,
                                                cmd);
        if (!cmd->timer)
            goto error;
    }
    /* Prefix the verb with the decimal token so gdb echoes it on the ^result. */
    linesz = strlen (mi) + 32;
    if (!(line = malloc (linesz)))
        goto error;
    snprintf (line, linesz, "%ld%s", cmd->token, mi);
    if (gdb_write (d, line) < 0)
        goto error;
    free (line);
    if (cmd->timer)
        flux_watcher_start (cmd->timer);
    cmd->next = d->commands;
    d->commands = cmd;
    return cmd->token;
error:
    {
        int saved_errno = errno;
        free (line);
        command_free (cmd);
        d->next_token--;            /* command not issued; reclaim the token */
        errno = saved_errno;
    }
    return -1;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
