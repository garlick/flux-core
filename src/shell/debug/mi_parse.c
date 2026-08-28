/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* mi_parse.c - parse one GDB/MI output record into a struct mi_record
 *
 * Recursive-descent parser for the GDB/MI *output* grammar (GDB manual,
 * "GDB/MI Output Syntax").  See mi_parse.h for the value model and the
 * MI-version notes.  This file is pure: no I/O, no gdb subprocess, no
 * global state.
 *
 * Grammar (summarized):
 *   record   := [token] ( result-record | async-record | stream-record )
 *             | "(gdb)"
 *   result-record := "^" class ( "," result )*
 *   async-record  := ("*"|"+"|"=") class ( "," result )*
 *   stream-record := ("~"|"@"|"&") c-string
 *   result   := variable "=" value
 *   value    := c-string | tuple | list
 *   tuple    := "{}" | "{" result ( "," result )* "}"
 *   list     := "[]" | "[" value ( "," value )* "]"
 *                    | "[" result ( "," result )* "]"
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <jansson.h>

#include "mi_parse.h"

struct mi_record {
    enum mi_record_type type;
    long token;             /* -1 if absent */
    char *class_name;       /* NULL for stream/prompt records */
    json_t *results;        /* NULL for stream/prompt records */
    char *stream;           /* decoded text; NULL unless a stream record */
};

/* Mutually recursive value parsers. */
static json_t *parse_value (const char **pp);
static json_t *parse_tuple (const char **pp);
static json_t *parse_list (const char **pp);

static int is_name_char (int c)
{
    return isalnum (c) || c == '-' || c == '_';
}

/* Parse a c-string starting at **pp (which must point at the opening
 * '"').  Decode C escapes: \" \\ \n \t \r \f \b are translated; any other
 * \x is passed through as the literal char x.  On success advance *pp past
 * the closing '"' and return a newly allocated decoded string.  On
 * malformed input set errno = EPROTO and return NULL.
 */
static char *parse_cstring (const char **pp)
{
    const char *p = *pp;
    char *out;
    size_t o = 0;

    if (*p != '"') {
        errno = EPROTO;
        return NULL;
    }
    p++;
    /* Decoded length never exceeds the remaining input length. */
    if (!(out = malloc (strlen (p) + 1)))
        return NULL;
    while (*p != '"') {
        if (*p == '\0')
            goto error;             /* unterminated string */
        if (*p == '\\') {
            p++;
            switch (*p) {
                case '\0':
                    goto error;     /* dangling backslash */
                case 'n': out[o++] = '\n'; break;
                case 't': out[o++] = '\t'; break;
                case 'r': out[o++] = '\r'; break;
                case 'f': out[o++] = '\f'; break;
                case 'b': out[o++] = '\b'; break;
                case '"': out[o++] = '"'; break;
                case '\\': out[o++] = '\\'; break;
                default: out[o++] = *p; break;  /* pass \x through as x */
            }
            p++;
        }
        else
            out[o++] = *p++;
    }
    p++;                            /* skip closing quote */
    out[o] = '\0';
    *pp = p;
    return out;
error:
    free (out);
    errno = EPROTO;
    return NULL;
}

/* Parse a bareword (a class or variable name: [A-Za-z0-9_-]+).  On success
 * advance *pp and return a newly allocated string; on empty/malformed input
 * set errno = EPROTO and return NULL.
 */
static char *parse_bareword (const char **pp)
{
    const char *start = *pp;
    const char *p = start;
    char *out;
    size_t len;

    while (is_name_char ((unsigned char)*p))
        p++;
    if ((len = p - start) == 0) {
        errno = EPROTO;
        return NULL;
    }
    if (!(out = malloc (len + 1)))
        return NULL;
    memcpy (out, start, len);
    out[len] = '\0';
    *pp = p;
    return out;
}

/* value := c-string | tuple | list */
static json_t *parse_value (const char **pp)
{
    switch (**pp) {
        case '"': {
            char *s;
            json_t *v;
            if (!(s = parse_cstring (pp)))
                return NULL;
            if (!(v = json_string (s))) {
                free (s);
                errno = EPROTO;
                return NULL;
            }
            free (s);
            return v;
        }
        case '{':
            return parse_tuple (pp);
        case '[':
            return parse_list (pp);
        default:
            errno = EPROTO;
            return NULL;
    }
}

/* tuple := "{}" | "{" result ( "," result )* "}"  ->  JSON object.
 * Duplicate result names: last value wins (see mi_parse.h).
 */
static json_t *parse_tuple (const char **pp)
{
    const char *p = *pp + 1;        /* consume '{' (caller verified) */
    json_t *obj;

    if (!(obj = json_object ()))
        return NULL;
    if (*p == '}') {
        *pp = p + 1;
        return obj;
    }
    for (;;) {
        char *name;
        json_t *val;

        if (!(name = parse_bareword (&p)))
            goto error;
        if (*p != '=') {
            free (name);
            errno = EPROTO;
            goto error;
        }
        p++;
        if (!(val = parse_value (&p))) {
            free (name);
            goto error;
        }
        if (json_object_set_new (obj, name, val) < 0) {
            free (name);           /* val reference stolen even on error */
            errno = EPROTO;
            goto error;
        }
        free (name);
        if (*p != ',')
            break;
        p++;
    }
    if (*p != '}') {
        errno = EPROTO;
        goto error;
    }
    *pp = p + 1;
    return obj;
error:
    json_decref (obj);
    return NULL;
}

/* list := "[]" | "[" value ( "," value )* "]"
 *              | "[" result ( "," result )* "]"
 * A value-list maps to a JSON array of values; a result-list maps to a
 * JSON array of single-key objects (see mi_parse.h).  The two forms are
 * distinguished by the first element's leading character.
 */
static json_t *parse_list (const char **pp)
{
    const char *p = *pp + 1;        /* consume '[' (caller verified) */
    json_t *arr;
    int result_list;

    if (!(arr = json_array ()))
        return NULL;
    if (*p == ']') {
        *pp = p + 1;
        return arr;
    }
    /* A value begins with '"', '{' or '['; a result begins with a
     * bareword.  Commit to one form based on the first element. */
    result_list = (*p != '"' && *p != '{' && *p != '[');
    for (;;) {
        json_t *val;

        if (result_list) {
            char *name;
            json_t *elem;

            if (!(name = parse_bareword (&p)))
                goto error;
            if (*p != '=') {
                free (name);
                errno = EPROTO;
                goto error;
            }
            p++;
            if (!(val = parse_value (&p))) {
                free (name);
                goto error;
            }
            if (!(elem = json_object ())) {
                free (name);
                json_decref (val);
                goto error;
            }
            if (json_object_set_new (elem, name, val) < 0) {
                free (name);       /* val reference stolen even on error */
                json_decref (elem);
                errno = EPROTO;
                goto error;
            }
            free (name);
            if (json_array_append_new (arr, elem) < 0) {
                errno = EPROTO;    /* elem reference stolen even on error */
                goto error;
            }
        }
        else {
            if (!(val = parse_value (&p)))
                goto error;
            if (json_array_append_new (arr, val) < 0) {
                errno = EPROTO;    /* val reference stolen even on error */
                goto error;
            }
        }
        if (*p != ',')
            break;
        p++;
    }
    if (*p != ']') {
        errno = EPROTO;
        goto error;
    }
    *pp = p + 1;
    return arr;
error:
    json_decref (arr);
    return NULL;
}

/* Parse the ( "," result )* tail of a result/async record into the results
 * object.  In addition to the grammar's name=value results, tolerate a bare
 * tuple after a comma (e.g. gdb's "+download,{section=...}"): its members are
 * merged into the results object.  Returns 0 on success, -1 with errno set.
 */
static int parse_record_results (const char **pp, json_t *results)
{
    const char *p = *pp;

    while (*p == ',') {
        p++;
        if (*p == '{') {
            json_t *t;
            if (!(t = parse_tuple (&p)))
                return -1;
            if (json_object_update (results, t) < 0) {
                json_decref (t);
                errno = EPROTO;
                return -1;
            }
            json_decref (t);
        }
        else {
            char *name;
            json_t *val;

            if (!(name = parse_bareword (&p)))
                return -1;
            if (*p != '=') {
                free (name);
                errno = EPROTO;
                return -1;
            }
            p++;
            if (!(val = parse_value (&p))) {
                free (name);
                return -1;
            }
            if (json_object_set_new (results, name, val) < 0) {
                free (name);       /* val reference stolen even on error */
                errno = EPROTO;
                return -1;
            }
            free (name);
        }
    }
    *pp = p;
    return 0;
}

struct mi_record *mi_parse (const char *line)
{
    struct mi_record *rec;
    const char *p = line;
    char type_char;

    if (!line) {
        errno = EINVAL;
        return NULL;
    }
    if (!(rec = calloc (1, sizeof (*rec))))
        return NULL;
    rec->token = -1;

    /* Prompt record: "(gdb)" with optional trailing space/newline. */
    if (strncmp (p, "(gdb)", 5) == 0) {
        p += 5;
        rec->type = MI_RECORD_PROMPT;
        goto eol;
    }

    /* Optional leading token (decimal digits; leading zeros allowed). */
    if (isdigit ((unsigned char)*p)) {
        char *end;
        errno = 0;
        rec->token = strtol (p, &end, 10);
        if (errno != 0 || end == p) {
            errno = EPROTO;
            goto error;
        }
        p = end;
    }

    type_char = *p++;
    switch (type_char) {
        case '^': rec->type = MI_RECORD_RESULT; break;
        case '*': rec->type = MI_RECORD_EXEC; break;
        case '+': rec->type = MI_RECORD_STATUS; break;
        case '=': rec->type = MI_RECORD_NOTIFY; break;
        case '~': rec->type = MI_RECORD_CONSOLE; break;
        case '@': rec->type = MI_RECORD_TARGET; break;
        case '&': rec->type = MI_RECORD_LOG; break;
        default:
            errno = EPROTO;
            goto error;
    }

    if (rec->type == MI_RECORD_CONSOLE
        || rec->type == MI_RECORD_TARGET
        || rec->type == MI_RECORD_LOG) {
        if (!(rec->stream = parse_cstring (&p)))
            goto error;
    }
    else {
        if (!(rec->class_name = parse_bareword (&p)))
            goto error;
        if (!(rec->results = json_object ()))
            goto error;
        if (parse_record_results (&p, rec->results) < 0)
            goto error;
    }

eol:
    /* Tolerate trailing spaces and a single optional newline (CR/LF);
     * any other leftover input is malformed. */
    while (*p == ' ')
        p++;
    if (*p == '\r')
        p++;
    if (*p == '\n')
        p++;
    if (*p != '\0') {
        errno = EPROTO;
        goto error;
    }
    return rec;
error:
    mi_record_destroy (rec);
    return NULL;
}

void mi_record_destroy (struct mi_record *rec)
{
    if (rec) {
        int saved_errno = errno;
        free (rec->class_name);
        free (rec->stream);
        json_decref (rec->results);
        free (rec);
        errno = saved_errno;
    }
}

enum mi_record_type mi_record_type (const struct mi_record *rec)
{
    return rec->type;
}

long mi_record_token (const struct mi_record *rec)
{
    return rec->token;
}

const char *mi_record_class (const struct mi_record *rec)
{
    return rec->class_name;
}

json_t *mi_record_results (const struct mi_record *rec)
{
    return rec->results;
}

const char *mi_record_stream (const struct mi_record *rec)
{
    return rec->stream;
}

/*
 * vi:ts=4 sw=4 expandtab
 */
