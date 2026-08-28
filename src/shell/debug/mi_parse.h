/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef HAVE_SHELL_DEBUG_MI_PARSE_H
#define HAVE_SHELL_DEBUG_MI_PARSE_H

#include <jansson.h>

/* Parser for the GDB/MI *output* grammar (GDB manual, "GDB/MI Output
 * Syntax").  This is a pure, deterministic function: one MI output record
 * (one logical line, trailing newline optional) in, one parsed record out.
 * It performs no I/O, launches no subprocess, and holds no state between
 * calls.  Splitting a byte stream into records and detecting the "(gdb)"
 * prompt boundary is the driver's job, not the parser's.
 *
 * MI value model (see mi_record_results()):
 *   - MI c-string        -> JSON string (C escapes decoded)
 *   - MI tuple {...}      -> JSON object
 *   - MI value-list [...] -> JSON array of those values
 *   - MI result-list      -> JSON array of single-key objects, e.g.
 *     [bkpt={...},bkpt={...}] -> [{"bkpt":{...}},{"bkpt":{...}}].  This
 *     preserves repeated result names without duplicate JSON object keys.
 *   - empty {} -> empty object; empty [] -> empty array.
 *   A tuple with duplicate result names keeps the last value (last wins);
 *   this is pathological and not produced by well-formed mi2/mi3 output.
 *
 * MI version: the parser targets the mi2/mi3 output *envelope*, which is
 * identical across those versions, and ignores unknown fields so it is
 * forward-compatible.  It does not attempt to parse the raw malformed mi2
 * multi-location-breakpoint output; the driver avoids that by enabling
 * gdb's mi3-correct output, so the parser targets the well-formed shape.
 */

enum mi_record_type {
    MI_RECORD_RESULT,   /* ^class  e.g. ^done ^running ^error ^exit  */
    MI_RECORD_EXEC,     /* *class  (async) e.g. *stopped *running    */
    MI_RECORD_STATUS,   /* +class  (async) e.g. +download            */
    MI_RECORD_NOTIFY,   /* =class  (async) e.g. =thread-created      */
    MI_RECORD_CONSOLE,  /* ~"..."  stream                            */
    MI_RECORD_TARGET,   /* @"..."  stream                            */
    MI_RECORD_LOG,      /* &"..."  stream                            */
    MI_RECORD_PROMPT,   /* (gdb)   terminator                        */
};

struct mi_record;

/* Parse one MI output line (trailing newline optional) into a record.
 * Returns a record (destroy with mi_record_destroy()) or NULL with errno
 * set on malformed input:
 *   EINVAL - line is NULL
 *   EPROTO - line does not conform to the MI output grammar
 */
struct mi_record *mi_parse (const char *line);

void mi_record_destroy (struct mi_record *rec);

enum mi_record_type mi_record_type (const struct mi_record *rec);

/* Token prefix (the optional leading decimal digits), or -1 if absent. */
long mi_record_token (const struct mi_record *rec);

/* Class string for RESULT/EXEC/STATUS/NOTIFY records ("done", "running",
 * "error", "stopped", "thread-created", ...); NULL for stream and prompt
 * records.  Borrowed pointer, owned by the record.
 */
const char *mi_record_class (const struct mi_record *rec);

/* Results payload as a JSON object (may be empty {}) for
 * RESULT/EXEC/STATUS/NOTIFY records; NULL for stream and prompt records.
 * Borrowed reference, owned by the record.
 */
json_t *mi_record_results (const struct mi_record *rec);

/* Decoded text for CONSOLE/TARGET/LOG stream records; NULL otherwise.
 * Borrowed pointer, owned by the record.
 */
const char *mi_record_stream (const struct mi_record *rec);

#endif /* !HAVE_SHELL_DEBUG_MI_PARSE_H */

/*
 * vi:ts=4 sw=4 expandtab
 */
