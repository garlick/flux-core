/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mi_parse - parse one line of gdb/MI output
 *
 * See doc/guide/pdb.rst for the mapping of MI values to JSON.
 */

#ifndef HAVE_SHELL_DEBUG_MI_PARSE_H
#define HAVE_SHELL_DEBUG_MI_PARSE_H

#include <jansson.h>

enum mi_record_type {
    MI_RECORD_RESULT,   // ^class
    MI_RECORD_EXEC,     // *class
    MI_RECORD_STATUS,   // +class
    MI_RECORD_NOTIFY,   // =class
    MI_RECORD_CONSOLE,  // ~"text"
    MI_RECORD_TARGET,   // @"text"
    MI_RECORD_LOG,      // &"text"
    MI_RECORD_PROMPT,   // (gdb)
};

struct mi_record;

/* Parse one line, with or without its trailing newline.
 * Returns NULL with errno set to EPROTO if the line is malformed.
 */
struct mi_record *mi_parse (const char *line);

void mi_record_destroy (struct mi_record *rec);

enum mi_record_type mi_record_type (const struct mi_record *rec);

// returns -1 if the record has no token
long mi_record_token (const struct mi_record *rec);

// RESULT/EXEC/STATUS/NOTIFY only, else NULL
const char *mi_record_class (const struct mi_record *rec);
json_t *mi_record_results (const struct mi_record *rec);

// CONSOLE/TARGET/LOG only, else NULL
const char *mi_record_stream (const struct mi_record *rec);

#endif /* !HAVE_SHELL_DEBUG_MI_PARSE_H */

// vi:ts=4 sw=4 expandtab
