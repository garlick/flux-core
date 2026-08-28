/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mi_stream.c - split a raw gdb/MI byte stream into records
 *
 * A thin push/pull layer over mi_parse().  The driver pushes bytes as they
 * arrive from gdb's stdout (inside one shell reactor subprocess output
 * callback), then drains complete records with mi_stream_next().  This file
 * owns a growable byte buffer that carries a partial line across pushes; it
 * performs no I/O and launches no subprocess.  Lines are split on '\n' only;
 * a trailing '\r' is left in place for mi_parse() (which tolerates CR/LF).
 * See mi_stream.h for the API and per-call semantics.
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "mi_stream.h"

struct mi_stream {
    char *buf;              /* growable byte buffer                     */
    size_t size;            /* allocated capacity of buf               */
    size_t len;             /* number of valid bytes in buf            */
    size_t pos;             /* offset of the first unconsumed byte     */
};

struct mi_stream *mi_stream_create (void)
{
    return calloc (1, sizeof (struct mi_stream));
}

void mi_stream_destroy (struct mi_stream *s)
{
    if (s) {
        int saved_errno = errno;
        free (s->buf);
        free (s);
        errno = saved_errno;
    }
}

int mi_stream_push (struct mi_stream *s, const char *buf, size_t len)
{
    if (!s || (!buf && len > 0)) {
        errno = EINVAL;
        return -1;
    }
    if (len == 0)
        return 0;
    /* Drop the already-consumed prefix so the buffer does not grow without
     * bound across pushes; unconsumed bytes (a partial line) move to the
     * front and stay buffered until their terminating '\n' arrives. */
    if (s->pos > 0) {
        memmove (s->buf, s->buf + s->pos, s->len - s->pos);
        s->len -= s->pos;
        s->pos = 0;
    }
    if (s->len + len > s->size) {
        size_t newsize = s->size > 0 ? s->size : 256;
        char *newbuf;
        while (newsize < s->len + len)
            newsize *= 2;
        if (!(newbuf = realloc (s->buf, newsize)))
            return -1;              /* errno == ENOMEM from realloc */
        s->buf = newbuf;
        s->size = newsize;
    }
    memcpy (s->buf + s->len, buf, len);
    s->len += len;
    return 0;
}

struct mi_record *mi_stream_next (struct mi_stream *s)
{
    if (!s) {
        errno = EINVAL;
        return NULL;
    }
    for (;;) {
        char *start = s->buf + s->pos;
        size_t avail = s->len - s->pos;
        char *nl;
        size_t linelen;
        struct mi_record *rec;

        /* No complete line buffered yet: normal, await more bytes. */
        if (avail == 0 || !(nl = memchr (start, '\n', avail))) {
            errno = 0;
            return NULL;
        }
        /* The logical line is start .. nl, inclusive of the '\n'. Consume
         * it now, regardless of the parse outcome, so the next call always
         * makes progress. */
        linelen = (size_t)(nl - start) + 1;
        s->pos += linelen;
        /* Skip a bare newline (empty logical line): gdb emits these and
         * mi_parse() would reject "" as malformed. */
        if (linelen == 1)
            continue;
        /* mi_parse() takes a NUL-terminated line; temporarily terminate at
         * the '\n' (mi_parse tolerates a missing trailing newline and any
         * '\r' left before it), then restore the buffer byte. */
        *nl = '\0';
        rec = mi_parse (start);
        *nl = '\n';
        if (!rec) {
            errno = EPROTO;         /* line consumed; caller may log + retry */
            return NULL;
        }
        return rec;
    }
}

/*
 * vi:ts=4 sw=4 expandtab
 */
