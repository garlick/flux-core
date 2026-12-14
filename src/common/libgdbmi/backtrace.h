/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* backtrace - get and merge the stacks of the threads of session targets
 *
 * A backtrace result is the RFC 55 gdbmi.backtrace response object: a
 * "stacks" array of stack entries (see stack.h), each with a "threads" id
 * and the thread's "name" if it is unique in its task.  A task that could
 * not be traced has an error entry.  Results from disjoint sets of tasks
 * may be merged in any order and grouping.
 */

#ifndef HAVE_GDBMI_BACKTRACE_H
#define HAVE_GDBMI_BACKTRACE_H

#include <stdbool.h>
#include <jansson.h>

#include "session.h"

/* result is NULL on failure, with errno set.  It is valid only for the
 * duration of the callback.
 */
typedef void (*gdbmi_backtrace_f)(json_t *result, void *arg);

/* Get the stack of each selected thread of each target in 'ranks' that
 * 'match' accepts.  A rank that is not such a target gets an error entry.
 * 'threads' is a comma-separated list of gdb thread ids, id ranges, and
 * fnmatch(3) name patterns, or NULL for all threads.  Commands on one
 * target run in order, and targets run in parallel.  cb may be called
 * before this function returns.
 */
int gdbmi_backtrace (struct gdbmi_session *s,
                     gdbmi_session_match_f match,
                     void *match_arg,
                     const int *ranks,
                     size_t n,
                     const char *threads,
                     gdbmi_backtrace_f cb,
                     void *arg);

// Create an empty result.
json_t *gdbmi_backtrace_result_create (void);

// Merge result 'src' into result 'dst'.
int gdbmi_backtrace_merge (json_t *dst, json_t *src);

/* Return the stack entries of a result, labeled for gdbmi_stack_reduce()
 * and gdbmi_stack_tree().  Threads are labeled by name if every stack has
 * a thread name, and otherwise by id.
 */
json_t *gdbmi_backtrace_stacks (json_t *result);

// Return true if the result has a stack of some thread.
bool gdbmi_backtrace_selected (json_t *result);

// Return true if the result has an error entry.
bool gdbmi_backtrace_has_error (json_t *result);

#endif /* !HAVE_GDBMI_BACKTRACE_H */

// vi:ts=4 sw=4 expandtab
