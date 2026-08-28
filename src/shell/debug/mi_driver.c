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
 * This slice spawns `gdb --interpreter=mi3 -nx` on a reactor, drains its
 * stdout through mi_stream/mi_parse without ever blocking (design §3.3/§7.1),
 * reads the gdb version and enforces the 9.1 minimum, and tears the subprocess
 * down cleanly.  The attach sequence, per-target stopped/running state, async
 * delivery, and the token-correlated command API are added in later slices.
 * See mi_driver.h for the API.
 *
 * MI version: this driver pins mi3 (gdb >= 9.1).  mi3 emits well-formed
 * multi-location breakpoint output natively, so the mi2-era
 * fix-multi-location-breakpoint-output workaround (§3.7) is not needed and is
 * not used; that maintenance setting has also been removed in current gdb.
 *
 * Startup state machine (this slice):
 *
 *   STARTUP: gdb spawned; the driver has written "-gdb-version" to gdb's
 *            stdin.  gdb streams its version banner as ~console records
 *            (the version is latched from the "GNU gdb ... X.Y" line) and
 *            terminates the reply with a ^result record.  On that first
 *            ^result the driver decides the version gate and fires on_ready:
 *            READY (err == 0) if the version is >= 9.1, else FAILED.
 *   READY:   on_ready(0) fired; an unexpected gdb exit now fires on_exit.
 *   FAILED:  on_ready(err) fired; the driver is inert.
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

#include <flux/core.h>

#include "mi_driver.h"
#include "mi_stream.h"

extern char **environ;

/* gdb minimum version: mi3 (the pinned MI dialect) first appeared in gdb 9.1. */
#define MI_DRIVER_GDB_VERSION_MAJOR 9
#define MI_DRIVER_GDB_VERSION_MINOR 1

enum mi_driver_state {
    MI_DRIVER_STARTUP,      /* awaiting the -gdb-version ^result           */
    MI_DRIVER_READY,        /* on_ready(0) fired                           */
    MI_DRIVER_FAILED,       /* on_ready(err != 0) fired, or gdb died early */
};

struct mi_driver {
    flux_reactor_t *r;
    pid_t pid;                      /* target pid (attach is a later slice) */
    mi_driver_ops_t ops;
    void *arg;
    flux_cmd_t *cmd;
    flux_subprocess_t *gdb;
    struct mi_stream *stream;
    enum mi_driver_state state;
    unsigned version_major;
    unsigned version_minor;
    bool have_version;
    bool exit_notified;             /* on_exit has fired (fire at most once) */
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

/* Decide the version gate on the first ^result following -gdb-version. */
static void gate_version (struct mi_driver *d)
{
    if (!d->have_version) {
        fprintf (stderr, "mi_driver: could not determine gdb version\n");
        finish_startup (d, EPROTO);
    }
    else if (!version_ok (d->version_major, d->version_minor)) {
        fprintf (stderr,
                 "mi_driver: gdb >= %d.%d required, found %u.%u\n",
                 MI_DRIVER_GDB_VERSION_MAJOR,
                 MI_DRIVER_GDB_VERSION_MINOR,
                 d->version_major,
                 d->version_minor);
        finish_startup (d, ENOTSUP);
    }
    else
        finish_startup (d, 0);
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
            /* First ^result terminates the -gdb-version reply. */
            if (d->state == MI_DRIVER_STARTUP)
                gate_version (d);
            break;
        default:
            /* EXEC/STATUS/NOTIFY/other stream/prompt records are not acted on
             * in this slice (no attach yet, so none of interest occur). */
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
    const char *version_cmd = "-gdb-version\n";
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
    if (!(d->stream = mi_stream_create ()))
        goto error;
    if (!(d->cmd = flux_cmd_create (3, av, environ)))
        goto error;
    if (!(d->gdb = flux_local_exec (r, 0, d->cmd, &subops)))
        goto error;
    if (flux_subprocess_aux_set (d->gdb, "mi_driver", d, NULL) < 0)
        goto error;
    /* Ask gdb its version; its ^result terminates the reply and drives the
     * version gate.  Writing now is safe: a local subprocess is RUNNING on
     * return from flux_local_exec() and the write buffers into the reactor. */
    if (flux_subprocess_write (d->gdb,
                               "stdin",
                               version_cmd,
                               strlen (version_cmd)) < 0)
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
        if (d->gdb) {
            flux_future_t *f = flux_subprocess_kill (d->gdb, SIGKILL);
            flux_future_destroy (f);
            flux_subprocess_destroy (d->gdb);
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

/*
 * vi:ts=4 sw=4 expandtab
 */
