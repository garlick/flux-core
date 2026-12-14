/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* stack - group and print task stacks from GDB/MI results
 *
 * Stack entries are those of RFC 55 gdbmi.backtrace.
 *
 * A stack entry is a JSON object with a "ranks" idset string, and either a
 * "stack" array of frames or an "error" string.  An entry may have a
 * "threads" idset string of gdb thread ids, and either a "name" string or
 * a "names" array of thread names.  If it has "names", threads are grouped
 * and labeled by name.  Each frame may have "level", "func", "file",
 * "line", and "from" keys.
 */

#ifndef HAVE_GDBMI_STACK_H
#define HAVE_GDBMI_STACK_H

#include <stdio.h>
#include <jansson.h>

/* Convert gdbmi.command results of -stack-list-frames, or results with an
 * error, to stack entries, one per rank.  Frame addresses are dropped.
 */
json_t *gdbmi_stack_from_results (json_t *results);

/* Combine entries that are the same except for their ranks and line
 * numbers.  Unlike gdbmi_stack_reduce(), this may be applied to any subset
 * of a job's entries, and again to the combined results of several
 * subsets.  The result is not sorted.
 */
json_t *gdbmi_stack_combine (json_t *entries);

/* Split entries into one per rank, sorted.
 */
json_t *gdbmi_stack_expand (json_t *entries);

/* Combine entries with the same functions in the same order.  Each entry
 * then stands for every pair of its ranks and threads.  A frame's line is
 * kept only if it is the same in every member of a group.  The result is
 * sorted.
 */
json_t *gdbmi_stack_reduce (json_t *entries);

// Sort entries by their first rank, then their first thread.
void gdbmi_stack_sort (json_t *entries);

enum gdbmi_stack_print_b {
    GDBMI_STACK_PRINT_NONE = 0,
    GDBMI_STACK_PRINT_COLOR = 1,    // colorize with ANSI escape sequences
};

/* Print 'entries', each a line of ranks and thread labels followed by
 * its frames or error.  'flags' is a mask of enum gdbmi_stack_print_b.
 */
void gdbmi_stack_print (FILE *fp, json_t *entries, int flags);

/* Merge the stacks of 'entries' into a call tree, as STAT does.  Each node
 * has a "ranks" idset string of the tasks with a thread that passes through
 * it, and an optional "children" array of nodes.  The root has no function.
 * Every other node has either a "func" string, for one function at the same
 * depth from the outermost frame of a stack, or an "error" string for the
 * tasks of an error entry, which are children of the root.  A function
 * gdb does not know is named by its library, e.g. "?? (libzmq.so.5)".  A
 * node where stacks end has a "threads" array of the distinct thread labels
 * of those entries, as gdbmi_stack_print() prints them, so 'entries'
 * should be reduced first with gdbmi_stack_reduce().  Children are
 * sorted by their first rank, then by function.
 */
json_t *gdbmi_stack_tree (json_t *entries);

/* Print a call tree, indenting only where it branches.  A node's ranks are
 * printed if they differ from its parent's, followed by its thread labels.
 * 'flags' is a mask of enum gdbmi_stack_print_b.
 */
void gdbmi_stack_tree_print (FILE *fp, json_t *tree, int flags);

#endif /* !HAVE_GDBMI_STACK_H */

// vi:ts=4 sw=4 expandtab
