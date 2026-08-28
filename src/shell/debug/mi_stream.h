/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef HAVE_SHELL_DEBUG_MI_STREAM_H
#define HAVE_SHELL_DEBUG_MI_STREAM_H

#include "mi_parse.h"

/* Incremental reader that splits a raw gdb/MI byte stream into records.
 * The driver feeds bytes as they arrive from gdb's stdout (from a shell
 * reactor subprocess output callback) with mi_stream_push(), then drains
 * complete records with mi_stream_next() until it returns NULL. The reader
 * owns an internal byte buffer and carries partial lines across pushes; it
 * performs no I/O and launches no subprocess. Each returned record is
 * produced by mi_parse() on one complete logical line.
 */

struct mi_stream *mi_stream_create (void);
void mi_stream_destroy (struct mi_stream *s);

/* Append len bytes of raw MI output to the internal buffer. Does not parse.
 * Returns 0 on success, -1 with errno set (ENOMEM) on allocation failure.
 * buf may contain zero, one, or many newlines and may split a line.
 */
int mi_stream_push (struct mi_stream *s, const char *buf, size_t len);

/* Pop the next complete record (one newline-terminated logical line, parsed
 * by mi_parse). Returns a record the caller must free with
 * mi_record_destroy(), or NULL:
 *   errno == 0      -> no complete line is buffered yet (normal; the driver
 *                      returns to the reactor to await more bytes)
 *   errno == EPROTO -> the next complete line was malformed; it has been
 *                      consumed so the next call makes progress
 *   errno == EINVAL -> s is NULL
 * Empty lines (a bare newline) are skipped, not returned and not an error.
 */
struct mi_record *mi_stream_next (struct mi_stream *s);

#endif /* !HAVE_SHELL_DEBUG_MI_STREAM_H */

/*
 * vi:ts=4 sw=4 expandtab
 */
