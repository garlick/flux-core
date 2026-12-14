/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* parse - parse one line of gdb/MI output
 *
 * See RFC 55 Result Conversion for the mapping of MI values to JSON.
 */

#ifndef HAVE_GDBMI_PARSE_H
#define HAVE_GDBMI_PARSE_H

#include <jansson.h>

enum gdbmi_record_type {
    GDBMI_RECORD_RESULT,   // ^class
    GDBMI_RECORD_EXEC,     // *class
    GDBMI_RECORD_STATUS,   // +class
    GDBMI_RECORD_NOTIFY,   // =class
    GDBMI_RECORD_CONSOLE,  // ~"text"
    GDBMI_RECORD_TARGET,   // @"text"
    GDBMI_RECORD_LOG,      // &"text"
    GDBMI_RECORD_PROMPT,   // (gdb)
};

struct gdbmi_record;

/* Parse one line, with or without its trailing newline.
 * Returns NULL with errno set to EPROTO if the line is malformed.
 */
struct gdbmi_record *gdbmi_parse (const char *line);

void gdbmi_record_destroy (struct gdbmi_record *rec);

enum gdbmi_record_type gdbmi_record_type (const struct gdbmi_record *rec);

// returns -1 if the record has no token
long gdbmi_record_token (const struct gdbmi_record *rec);

// RESULT/EXEC/STATUS/NOTIFY only, else NULL
const char *gdbmi_record_class (const struct gdbmi_record *rec);
json_t *gdbmi_record_results (const struct gdbmi_record *rec);

// CONSOLE/TARGET/LOG only, else NULL
const char *gdbmi_record_stream (const struct gdbmi_record *rec);

#endif /* !HAVE_GDBMI_PARSE_H */

// vi:ts=4 sw=4 expandtab
