/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#ifndef HAVE_SHELL_DEBUG_DEBUG_REDUCE_H
#define HAVE_SHELL_DEBUG_DEBUG_REDUCE_H

#include <jansson.h>

/* Equivalence-class reduction for the debugger protocol (design §5.1).
 *
 * debug_reduce() merges an array of per-rank result entries into equivalence
 * classes: entries whose fields are identical except for their rank identity
 * are collapsed into a single entry keyed by an idset of the ranks that
 * produced it.  This is the reduction primitive reused at every level of the
 * eventual reduction tree (P4/P5); the node-local tier is its leaf.
 *
 * Input: a JSON array of objects.  Each object carries a rank identity as
 * either "rank" (an integer) or "ranks" (an RFC 22 idset string), plus any
 * number of other "key" fields (e.g. state, class, result, msg, attached).
 * Two entries belong to the same class when they are equal in every field
 * other than "rank"/"ranks".
 *
 * Output: a new JSON array (caller owns; json_decref) of objects
 * [{ "ranks": "<idset>", <key fields...> }], one per class, ordered by lowest
 * rank.  Because each output entry carries "ranks" as an idset, the result is
 * itself valid input to debug_reduce(): the merge is composable, so
 *   debug_reduce(debug_reduce(A) ++ debug_reduce(B)) == debug_reduce(A ++ B),
 * which is what lets a tree reduce partial results up level by level.
 *
 * Equivalence here is *exact*: the class key is the entry's canonical JSON
 * with the rank identity removed.  This collapses identical status, error, and
 * value replies, but NOT backtraces, whose per-process addresses differ across
 * ranks; an address-normalized backtrace reduction (§5.2) is a separate,
 * future key function.
 *
 * Returns the reduced array, or NULL with errno set (EINVAL if entries is NULL
 * or not an array, or an entry lacks a rank identity; ENOMEM).
 */
json_t *debug_reduce (json_t *entries);

#endif /* !HAVE_SHELL_DEBUG_DEBUG_REDUCE_H */

/*
 * vi:ts=4 sw=4 expandtab
 */
