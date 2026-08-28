/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <string.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "debug/mi_stream.h"

/* A small but realistic mi2 transcript: one notify, one console stream, a
 * result, an exec-async stop, and the terminating prompt. */
static const char *TRANSCRIPT =
    "=thread-group-added,id=\"i1\"\n"
    "~\"console text\\n\"\n"
    "^done\n"
    "*stopped,reason=\"breakpoint-hit\",thread-id=\"1\"\n"
    "(gdb) \n";

/* Expected record types in TRANSCRIPT order. */
static const enum mi_record_type EXPECT[] = {
    MI_RECORD_NOTIFY,
    MI_RECORD_CONSOLE,
    MI_RECORD_RESULT,
    MI_RECORD_EXEC,
    MI_RECORD_PROMPT,
};
static const size_t EXPECT_N = sizeof (EXPECT) / sizeof (EXPECT[0]);

/* Case 1: whole transcript in one push, drain all records in order. */
static void test_one_push (void)
{
    struct mi_stream *s;
    struct mi_record *rec;

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    ok (mi_stream_push (s, TRANSCRIPT, strlen (TRANSCRIPT)) == 0,
        "push whole transcript in one buffer");

    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_NOTIFY
        && streq (mi_record_class (rec), "thread-group-added"),
        "record 1 is =thread-group-added NOTIFY");
    mi_record_destroy (rec);

    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_CONSOLE
        && streq (mi_record_stream (rec), "console text\n"),
        "record 2 is ~console CONSOLE with \\n decoded");
    mi_record_destroy (rec);

    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_RESULT
        && streq (mi_record_class (rec), "done"),
        "record 3 is ^done RESULT");
    mi_record_destroy (rec);

    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_EXEC
        && streq (mi_record_class (rec), "stopped"),
        "record 4 is *stopped EXEC");
    mi_record_destroy (rec);

    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_PROMPT,
        "record 5 is (gdb) PROMPT");
    mi_record_destroy (rec);

    errno = 0;
    ok ((rec = mi_stream_next (s)) == NULL && errno == 0,
        "drain terminates: NULL with errno == 0");

    mi_stream_destroy (s);
}

/* Case 2: byte-at-a-time push yields the identical record sequence,
 * proving partial-line buffering across pushes. */
static void test_byte_at_a_time (void)
{
    struct mi_stream *s;
    struct mi_record *rec;
    size_t i, len = strlen (TRANSCRIPT);
    size_t got = 0;
    int order_ok = 1;

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    for (i = 0; i < len; i++) {
        if (mi_stream_push (s, &TRANSCRIPT[i], 1) < 0) {
            order_ok = 0;
            break;
        }
        while ((rec = mi_stream_next (s))) {
            if (got >= EXPECT_N || mi_record_type (rec) != EXPECT[got])
                order_ok = 0;
            got++;
            mi_record_destroy (rec);
        }
    }
    ok (got == EXPECT_N && order_ok,
        "byte-at-a-time yields the same records in the same order");
    mi_stream_destroy (s);
}

/* Case 3: a chunk that ends mid-record yields nothing until the rest
 * (including the newline) arrives. */
static void test_split_midline (void)
{
    struct mi_stream *s;
    struct mi_record *rec;

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    ok (mi_stream_push (s, "^do", 3) == 0,
        "push partial line '^do'");
    errno = 0;
    ok ((rec = mi_stream_next (s)) == NULL && errno == 0,
        "no complete line yet: NULL with errno == 0");
    ok (mi_stream_push (s, "ne\n", 3) == 0,
        "push remainder 'ne\\n'");
    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_RESULT
        && streq (mi_record_class (rec), "done"),
        "record now drains as ^done RESULT");
    mi_record_destroy (rec);
    errno = 0;
    ok ((rec = mi_stream_next (s)) == NULL && errno == 0,
        "nothing more buffered");
    mi_stream_destroy (s);
}

/* Case 4: a prompt line drains as MI_RECORD_PROMPT. */
static void test_prompt (void)
{
    struct mi_stream *s;
    struct mi_record *rec;

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    ok (mi_stream_push (s, "(gdb) \n", strlen ("(gdb) \n")) == 0,
        "push '(gdb) \\n'");
    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_PROMPT,
        "(gdb) line drains as PROMPT");
    mi_record_destroy (rec);
    mi_stream_destroy (s);
}

/* Case 5: bare-newline lines are skipped, not returned and not errors. */
static void test_blank_lines (void)
{
    struct mi_stream *s;
    struct mi_record *rec;
    const char *t = "\n^done\n\n\n*running,thread-id=\"all\"\n\n";

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    ok (mi_stream_push (s, t, strlen (t)) == 0,
        "push transcript with interspersed blank lines");
    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_RESULT
        && streq (mi_record_class (rec), "done"),
        "leading/interspersed blanks skipped; ^done drains");
    mi_record_destroy (rec);
    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_EXEC
        && streq (mi_record_class (rec), "running"),
        "*running drains after the blank lines");
    mi_record_destroy (rec);
    errno = 0;
    ok ((rec = mi_stream_next (s)) == NULL && errno == 0,
        "trailing blank line is neither a record nor an error");
    mi_stream_destroy (s);
}

/* Case 6: a malformed line returns EPROTO and is consumed, so a following
 * well-formed line still drains on the next call. */
static void test_malformed (void)
{
    struct mi_stream *s;
    struct mi_record *rec;
    const char *t = "%bogus\n^done\n";

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    ok (mi_stream_push (s, t, strlen (t)) == 0,
        "push a malformed line followed by a good one");
    errno = 0;
    ok ((rec = mi_stream_next (s)) == NULL && errno == EPROTO,
        "malformed line returns NULL with EPROTO");
    ok ((rec = mi_stream_next (s)) && mi_record_type (rec) == MI_RECORD_RESULT
        && streq (mi_record_class (rec), "done"),
        "following good line still drains (bad line was consumed)");
    mi_record_destroy (rec);
    mi_stream_destroy (s);
}

/* Case 7: teardown with a partial line buffered must not leak (verified by
 * the suite's standard leak/valgrind checks). */
static void test_teardown_partial (void)
{
    struct mi_stream *s;

    ok ((s = mi_stream_create ()) != NULL,
        "mi_stream_create");
    ok (mi_stream_push (s, "^done,x=\"incomplete", strlen ("^done,x=\"incomplete"))
        == 0,
        "push a partial line with no newline");
    mi_stream_destroy (s);
    pass ("destroy with a partial line buffered does not leak");
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    test_one_push ();
    test_byte_at_a_time ();
    test_split_midline ();
    test_prompt ();
    test_blank_lines ();
    test_malformed ();
    test_teardown_partial ();

    done_testing ();
    return 0;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
