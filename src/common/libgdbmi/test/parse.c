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
#include <jansson.h>

#include "src/common/libtap/tap.h"
#include "ccan/str/str.h"
#include "src/common/libgdbmi/parse.h"

/* Return the string value of results[key], or NULL. */
static const char *result_str (struct gdbmi_record *rec, const char *key)
{
    json_t *v = json_object_get (gdbmi_record_results (rec), key);
    return json_string_value (v);
}

static void test_result_records (void)
{
    struct gdbmi_record *rec;

    ok ((rec = gdbmi_parse ("^done")) != NULL,
        "gdbmi_parse ^done");
    ok (rec && gdbmi_record_type (rec) == GDBMI_RECORD_RESULT,
        "^done is a RESULT record");
    is (rec ? gdbmi_record_class (rec) : NULL, "done",
        "^done class is 'done'");
    ok (rec && json_object_size (gdbmi_record_results (rec)) == 0,
        "^done has empty results");
    gdbmi_record_destroy (rec);

    ok ((rec = gdbmi_parse ("^running")) != NULL
        && gdbmi_record_class (rec) != NULL
        && streq (gdbmi_record_class (rec), "running"),
        "^running class is 'running'");
    gdbmi_record_destroy (rec);

    ok ((rec = gdbmi_parse ("^exit")) != NULL
        && streq (gdbmi_record_class (rec), "exit"),
        "^exit class is 'exit'");
    gdbmi_record_destroy (rec);

    ok ((rec = gdbmi_parse ("^connected")) != NULL
        && streq (gdbmi_record_class (rec), "connected"),
        "^connected class is 'connected'");
    gdbmi_record_destroy (rec);

    /* ^error with an escaped-quote message. */
    rec = gdbmi_parse (
        "^error,msg=\"No symbol \\\"foo\\\" in current context.\"");
    ok (rec != NULL,
        "gdbmi_parse ^error,msg=...");
    is (rec ? gdbmi_record_class (rec) : NULL, "error",
        "^error class is 'error'");
    is (result_str (rec, "msg"), "No symbol \"foo\" in current context.",
        "^error msg decodes escaped quotes");
    gdbmi_record_destroy (rec);
}

static void test_token (void)
{
    struct gdbmi_record *rec;

    ok ((rec = gdbmi_parse ("1234^done")) != NULL
        && gdbmi_record_token (rec) == 1234,
        "token prefix 1234 parsed");
    gdbmi_record_destroy (rec);

    ok ((rec = gdbmi_parse ("007^done")) != NULL
        && gdbmi_record_token (rec) == 7,
        "token prefix 007 parsed as 7");
    gdbmi_record_destroy (rec);

    ok ((rec = gdbmi_parse ("^done")) != NULL
        && gdbmi_record_token (rec) == -1,
        "no token prefix yields -1");
    gdbmi_record_destroy (rec);
}

static void test_exec (void)
{
    struct gdbmi_record *rec;
    json_t *st;

    rec = gdbmi_parse ("*stopped,reason=\"breakpoint-hit\","
                       "thread-id=\"1\",stopped-threads=[\"1\"]");
    ok (rec != NULL,
        "gdbmi_parse *stopped");
    ok (rec && gdbmi_record_type (rec) == GDBMI_RECORD_EXEC,
        "*stopped is an EXEC record");
    is (rec ? gdbmi_record_class (rec) : NULL, "stopped",
        "*stopped class is 'stopped'");
    is (result_str (rec, "reason"), "breakpoint-hit",
        "*stopped reason is 'breakpoint-hit'");
    is (result_str (rec, "thread-id"), "1",
        "*stopped thread-id is '1'");
    st = rec ? json_object_get (gdbmi_record_results (rec), "stopped-threads")
             : NULL;
    ok (st && json_is_array (st) && json_array_size (st) == 1,
        "*stopped stopped-threads is a 1-element array");
    ok (st && streq (json_string_value (json_array_get (st, 0)), "1"),
        "*stopped stopped-threads[0] is '1'");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("*running,thread-id=\"all\"");
    ok (rec != NULL
        && gdbmi_record_type (rec) == GDBMI_RECORD_EXEC
        && streq (gdbmi_record_class (rec), "running"),
        "*running is an EXEC record with class 'running'");
    is (result_str (rec, "thread-id"), "all",
        "*running thread-id is 'all'");
    gdbmi_record_destroy (rec);
}

static void test_notify (void)
{
    struct gdbmi_record *rec;
    json_t *bkpt;

    rec = gdbmi_parse ("=thread-created,id=\"1\",group-id=\"i1\"");
    ok (rec != NULL,
        "gdbmi_parse =thread-created");
    ok (rec && gdbmi_record_type (rec) == GDBMI_RECORD_NOTIFY,
        "=thread-created is a NOTIFY record");
    is (rec ? gdbmi_record_class (rec) : NULL, "thread-created",
        "=thread-created class is 'thread-created'");
    is (result_str (rec, "id"), "1",
        "=thread-created id is '1'");
    is (result_str (rec, "group-id"), "i1",
        "=thread-created group-id is 'i1'");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("=breakpoint-created,"
                       "bkpt={number=\"1\",type=\"breakpoint\"}");
    ok (rec != NULL
        && gdbmi_record_type (rec) == GDBMI_RECORD_NOTIFY
        && streq (gdbmi_record_class (rec), "breakpoint-created"),
        "=breakpoint-created is a NOTIFY record");
    bkpt = rec ? json_object_get (gdbmi_record_results (rec), "bkpt") : NULL;
    ok (bkpt && json_is_object (bkpt),
        "=breakpoint-created bkpt is a nested object");
    ok (bkpt
        && streq (json_string_value (json_object_get (bkpt, "number")), "1")
        && streq (json_string_value (json_object_get (bkpt, "type")),
                  "breakpoint"),
        "=breakpoint-created bkpt has number and type");
    gdbmi_record_destroy (rec);
}

static void test_status (void)
{
    struct gdbmi_record *rec;

    /* Real gdb emits a bare tuple after the class here; its members are
     * merged into the results object. */
    rec = gdbmi_parse ("+download,{section=\".text\",section-size=\"6668\"}");
    ok (rec != NULL,
        "gdbmi_parse +download");
    ok (rec && gdbmi_record_type (rec) == GDBMI_RECORD_STATUS,
        "+download is a STATUS record");
    is (rec ? gdbmi_record_class (rec) : NULL, "download",
        "+download class is 'download'");
    is (result_str (rec, "section"), ".text",
        "+download section is '.text'");
    is (result_str (rec, "section-size"), "6668",
        "+download section-size is '6668'");
    gdbmi_record_destroy (rec);
}

static void test_stream (void)
{
    struct gdbmi_record *rec;

    rec = gdbmi_parse ("~\"hello\\nworld\\n\"");
    ok (rec != NULL,
        "gdbmi_parse ~console stream");
    ok (rec && gdbmi_record_type (rec) == GDBMI_RECORD_CONSOLE,
        "~ is a CONSOLE record");
    is (rec ? gdbmi_record_stream (rec) : NULL, "hello\nworld\n",
        "console text decodes \\n to real newlines");
    ok (rec && gdbmi_record_class (rec) == NULL
        && gdbmi_record_results (rec) == NULL,
        "console record has no class or results");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("@\"target output\"");
    ok (rec != NULL
        && gdbmi_record_type (rec) == GDBMI_RECORD_TARGET
        && streq (gdbmi_record_stream (rec), "target output"),
        "@ is a TARGET record with decoded text");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("&\"log line\"");
    ok (rec != NULL
        && gdbmi_record_type (rec) == GDBMI_RECORD_LOG
        && streq (gdbmi_record_stream (rec), "log line"),
        "& is a LOG record with decoded text");
    gdbmi_record_destroy (rec);
}

static void test_prompt (void)
{
    struct gdbmi_record *rec;

    ok ((rec = gdbmi_parse ("(gdb)")) != NULL
        && gdbmi_record_type (rec) == GDBMI_RECORD_PROMPT,
        "(gdb) is a PROMPT record");
    gdbmi_record_destroy (rec);

    ok ((rec = gdbmi_parse ("(gdb) ")) != NULL
        && gdbmi_record_type (rec) == GDBMI_RECORD_PROMPT,
        "(gdb) with trailing space is a PROMPT record");
    gdbmi_record_destroy (rec);
}

static void test_nesting (void)
{
    struct gdbmi_record *rec;
    json_t *frame, *args, *arg0;

    rec = gdbmi_parse ("^done,frame={level=\"0\",func=\"main\","
                       "args=[{name=\"argc\",value=\"1\"}]}");
    ok (rec != NULL,
        "gdbmi_parse nested frame record");
    frame = rec ? json_object_get (gdbmi_record_results (rec), "frame") : NULL;
    ok (frame && json_is_object (frame),
        "frame is a nested object");
    ok (frame
        && streq (json_string_value (json_object_get (frame, "func")),
                  "main"),
        "frame func is 'main'");
    args = frame ? json_object_get (frame, "args") : NULL;
    ok (args && json_is_array (args) && json_array_size (args) == 1,
        "frame args is a 1-element array (value-list of tuples)");
    arg0 = args ? json_array_get (args, 0) : NULL;
    ok (arg0 && json_is_object (arg0)
        && streq (json_string_value (json_object_get (arg0, "name")), "argc")
        && streq (json_string_value (json_object_get (arg0, "value")), "1"),
        "args[0] is an object with name=argc value=1");
    gdbmi_record_destroy (rec);
}

static void test_result_list (void)
{
    struct gdbmi_record *rec;
    json_t *table, *body, *e0, *e1, *b0, *b1;

    /* Result-list with repeated names -> array of single-key objects. */
    rec = gdbmi_parse ("^done,BreakpointTable={body=["
                       "bkpt={number=\"1\"},bkpt={number=\"2\"}]}");
    ok (rec != NULL,
        "gdbmi_parse result-list with repeated names");
    table = rec ? json_object_get (gdbmi_record_results (rec),
                                   "BreakpointTable")
                : NULL;
    body = table ? json_object_get (table, "body") : NULL;
    ok (body && json_is_array (body) && json_array_size (body) == 2,
        "body is a 2-element array");
    e0 = body ? json_array_get (body, 0) : NULL;
    e1 = body ? json_array_get (body, 1) : NULL;
    b0 = e0 ? json_object_get (e0, "bkpt") : NULL;
    b1 = e1 ? json_object_get (e1, "bkpt") : NULL;
    ok (b0 && streq (json_string_value (json_object_get (b0, "number")), "1"),
        "body[0] is {\"bkpt\":{number:1}}");
    ok (b1 && streq (json_string_value (json_object_get (b1, "number")), "2"),
        "body[1] is {\"bkpt\":{number:2}} (order preserved)");
    gdbmi_record_destroy (rec);
}

static void test_empty (void)
{
    struct gdbmi_record *rec;
    json_t *foo, *bar;

    rec = gdbmi_parse ("^done,foo={},bar=[]");
    ok (rec != NULL,
        "gdbmi_parse empty containers");
    foo = rec ? json_object_get (gdbmi_record_results (rec), "foo") : NULL;
    bar = rec ? json_object_get (gdbmi_record_results (rec), "bar") : NULL;
    ok (foo && json_is_object (foo) && json_object_size (foo) == 0,
        "foo is an empty object");
    ok (bar && json_is_array (bar) && json_array_size (bar) == 0,
        "bar is an empty array");
    gdbmi_record_destroy (rec);
}

static void test_escapes (void)
{
    struct gdbmi_record *rec;

    /* MI text: s="a\"b\\c\td"  ->  a"b\c<tab>d */
    rec = gdbmi_parse ("^done,s=\"a\\\"b\\\\c\\td\"");
    ok (rec != NULL,
        "gdbmi_parse c-string with \\\" \\\\ \\t escapes");
    is (result_str (rec, "s"), "a\"b\\c\td",
        "escapes decode to \" \\ and tab");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("~\"tab\\there\\001\\n\"");
    ok (rec != NULL,
        "gdbmi_parse c-string with octal escapes");
    is (rec ? gdbmi_record_stream (rec) : NULL, "tab\there\001\n",
        "octal escapes decode to the byte value");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("^done,s=\"na\\303\\257ve\"");
    is (result_str (rec, "s"), "na\xc3\xafve",
        "octal-escaped UTF-8 sequence is preserved");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("^done,s=\"na\\357ve\"");
    ok (rec != NULL,
        "gdbmi_parse accepts a string that is not valid UTF-8");
    is (result_str (rec, "s"), "na\xef\xbf\xbdve",
        "invalid UTF-8 byte is replaced with U+FFFD");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("^done,s=\"a\\340\\200\\200b\"");
    is (result_str (rec, "s"), "a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd" "b",
        "overlong UTF-8 sequence is replaced byte by byte");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("^done,s=\"a\\355\\240\\200b\"");
    is (result_str (rec, "s"), "a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd" "b",
        "UTF-16 surrogate is replaced byte by byte");
    gdbmi_record_destroy (rec);

    rec = gdbmi_parse ("^done,s=\"a\\364\\220\\200\\200b\"");
    is (result_str (rec, "s"),
        "a\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd" "b",
        "code point above U+10FFFF is replaced byte by byte");
    gdbmi_record_destroy (rec);
}

static void test_malformed (void)
{
    struct gdbmi_record *rec;

    errno = 0;
    ok ((rec = gdbmi_parse (NULL)) == NULL && errno == EINVAL,
        "NULL input returns NULL with EINVAL");

    errno = 0;
    ok ((rec = gdbmi_parse ("^done,x=\"ab")) == NULL && errno == EPROTO,
        "unterminated string returns NULL with EPROTO");

    errno = 0;
    ok ((rec = gdbmi_parse ("^done,x={a=\"1\"")) == NULL && errno == EPROTO,
        "unbalanced brace returns NULL with EPROTO");

    errno = 0;
    ok ((rec = gdbmi_parse ("!!!")) == NULL && errno == EPROTO,
        "garbage input returns NULL with EPROTO");

    errno = 0;
    ok ((rec = gdbmi_parse ("^done,x=\"1\" trailing")) == NULL,
        "trailing garbage after a record returns NULL");
}

int main (int argc, char **argv)
{
    plan (NO_PLAN);

    test_result_records ();
    test_token ();
    test_exec ();
    test_notify ();
    test_status ();
    test_stream ();
    test_prompt ();
    test_nesting ();
    test_result_list ();
    test_empty ();
    test_escapes ();
    test_malformed ();

    done_testing ();
    return 0;
}

// vi:ts=4 sw=4 expandtab
