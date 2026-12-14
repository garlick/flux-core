/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* parse.c - parse one line of gdb/MI output
 *
 * Grammar (gdb manual, "GDB/MI Output Syntax"):
 *   record        := [token] (result-record | async-record | stream-record)
 *                  | "(gdb)"
 *   result-record := "^" class ("," result)*
 *   async-record  := ("*" | "+" | "=") class ("," result)*
 *   stream-record := ("~" | "@" | "&") c-string
 *   result        := variable "=" value
 *   value         := c-string | tuple | list
 *   tuple         := "{}" | "{" result ("," result)* "}"
 *   list          := "[]" | "[" value ("," value)* "]"
 *                  | "[" result ("," result)* "]"
 */

#if HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <jansson.h>

#include "parse.h"

struct gdbmi_record {
    enum gdbmi_record_type type;
    long token;
    char *class_name;
    json_t *results;
    char *stream;
};

static json_t *parse_value (const char **pp);

static int is_name_char (int c)
{
    return isalnum (c) || c == '-' || c == '_';
}

/* Return the length of the valid UTF-8 sequence at s, or 0 if invalid.
 * Overlong forms, surrogates, and values above U+10FFFF are invalid.
 */
static size_t utf8_seqlen (const unsigned char *s)
{
    size_t len;
    size_t i;
    unsigned char lo = 0x80;
    unsigned char hi = 0xbf;

    if (s[0] < 0x80)
        return 1;
    if (s[0] >= 0xc2 && s[0] <= 0xdf)
        len = 2;
    else if (s[0] >= 0xe0 && s[0] <= 0xef) {
        len = 3;
        if (s[0] == 0xe0)
            lo = 0xa0;
        else if (s[0] == 0xed)
            hi = 0x9f;
    }
    else if (s[0] >= 0xf0 && s[0] <= 0xf4) {
        len = 4;
        if (s[0] == 0xf0)
            lo = 0x90;
        else if (s[0] == 0xf4)
            hi = 0x8f;
    }
    else
        return 0;
    if (s[1] < lo || s[1] > hi)
        return 0;
    for (i = 2; i < len; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
    }
    return len;
}

/* Replace each byte that is not in a valid UTF-8 sequence with U+FFFD.
 * See RFC 55 Result Conversion.
 */
static json_t *string_from_bytes (const char *s, size_t len)
{
    json_t *o;
    char *buf;
    size_t i = 0;
    size_t n = 0;

    if ((o = json_stringn (s, len)))
        return o;
    if (!(buf = malloc (len * 3 + 1))) {
        errno = ENOMEM;
        return NULL;
    }
    while (i < len) {
        size_t seqlen = utf8_seqlen ((const unsigned char *)s + i);
        if (seqlen == 0 || i + seqlen > len) {
            memcpy (buf + n, "\xef\xbf\xbd", 3);
            n += 3;
            i++;
        }
        else {
            memcpy (buf + n, s + i, seqlen);
            n += seqlen;
            i += seqlen;
        }
    }
    o = json_stringn (buf, n);
    free (buf);
    return o;
}

/* Parse a c-string at *pp, decoding C escapes including \ooo octal.
 * Returns a malloc'd buffer and sets *lenp, since \000 may appear.
 */
static char *parse_cstring (const char **pp, size_t *lenp)
{
    const char *p = *pp;
    char *out;
    size_t o = 0;

    if (*p++ != '"')
        goto inval;
    if (!(out = malloc (strlen (p) + 1))) {
        errno = ENOMEM;
        return NULL;
    }
    while (*p != '"') {
        if (*p == '\0')
            goto error;
        if (*p != '\\') {
            out[o++] = *p++;
            continue;
        }
        p++;
        if (*p >= '0' && *p <= '7') {
            int val = 0;
            int i;
            for (i = 0; i < 3 && *p >= '0' && *p <= '7'; i++)
                val = val * 8 + (*p++ - '0');
            out[o++] = (char)val;
            continue;
        }
        switch (*p) {
            case '\0':
                goto error;
            case 'n':
                out[o++] = '\n';
                break;
            case 't':
                out[o++] = '\t';
                break;
            case 'r':
                out[o++] = '\r';
                break;
            case 'f':
                out[o++] = '\f';
                break;
            case 'b':
                out[o++] = '\b';
                break;
            case 'a':
                out[o++] = '\a';
                break;
            case 'v':
                out[o++] = '\v';
                break;
            case 'e':
                out[o++] = '\033';
                break;
            default:
                out[o++] = *p;
                break;
        }
        p++;
    }
    out[o] = '\0';
    *pp = p + 1;
    *lenp = o;
    return out;
error:
    free (out);
inval:
    errno = EPROTO;
    return NULL;
}

static char *parse_name (const char **pp)
{
    const char *p = *pp;
    char *out;
    size_t len;

    while (is_name_char ((unsigned char)*p))
        p++;
    if ((len = p - *pp) == 0) {
        errno = EPROTO;
        return NULL;
    }
    if (!(out = strndup (*pp, len))) {
        errno = ENOMEM;
        return NULL;
    }
    *pp = p;
    return out;
}

/* Parse name=value and set it in obj.
 */
static int parse_result (const char **pp, json_t *obj)
{
    char *name;
    json_t *val = NULL;

    if (!(name = parse_name (pp)))
        return -1;
    if (**pp != '=') {
        errno = EPROTO;
        goto error;
    }
    (*pp)++;
    if (!(val = parse_value (pp)))
        goto error;
    if (json_object_set_new (obj, name, val) < 0) {
        errno = ENOMEM;
        goto error;
    }
    free (name);
    return 0;
error:
    free (name);
    return -1;
}

/* A tuple maps to a JSON object.  If a name repeats, the last value wins.
 * See RFC 55 Result Conversion.
 */
static json_t *parse_tuple (const char **pp)
{
    const char *p = *pp + 1;
    json_t *obj;

    if (!(obj = json_object ())) {
        errno = ENOMEM;
        return NULL;
    }
    if (*p != '}') {
        for (;;) {
            if (parse_result (&p, obj) < 0)
                goto error;
            if (*p != ',')
                break;
            p++;
        }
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

/* A value list maps to a JSON array.  A result list maps to a JSON array
 * of single-key objects.  See RFC 55 Result Conversion.
 */
static json_t *parse_list (const char **pp)
{
    const char *p = *pp + 1;
    json_t *arr;
    bool is_result_list = is_name_char ((unsigned char)*p);

    if (!(arr = json_array ())) {
        errno = ENOMEM;
        return NULL;
    }
    if (*p != ']') {
        for (;;) {
            json_t *elem;

            if (is_result_list) {
                if (!(elem = json_object ())) {
                    errno = ENOMEM;
                    goto error;
                }
                if (parse_result (&p, elem) < 0) {
                    json_decref (elem);
                    goto error;
                }
            }
            else if (!(elem = parse_value (&p)))
                goto error;
            if (json_array_append_new (arr, elem) < 0) {
                errno = ENOMEM;
                goto error;
            }
            if (*p != ',')
                break;
            p++;
        }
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

static json_t *parse_value (const char **pp)
{
    switch (**pp) {
        case '"': {
            char *s;
            size_t len;
            json_t *o;

            if (!(s = parse_cstring (pp, &len)))
                return NULL;
            if (!(o = string_from_bytes (s, len)))
                errno = ENOMEM;
            free (s);
            return o;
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

/* Parse the ("," result)* tail of a result or async record.  gdb also emits
 * a bare tuple after a comma (e.g. "+download,{section=...}"); merge its
 * members into the results object.
 */
static int parse_record_results (const char **pp, json_t *results)
{
    while (**pp == ',') {
        (*pp)++;
        if (**pp == '{') {
            json_t *t;
            int rc;

            if (!(t = parse_tuple (pp)))
                return -1;
            rc = json_object_update (results, t);
            json_decref (t);
            if (rc < 0) {
                errno = ENOMEM;
                return -1;
            }
        }
        else if (parse_result (pp, results) < 0)
            return -1;
    }
    return 0;
}

struct gdbmi_record *gdbmi_parse (const char *line)
{
    struct gdbmi_record *rec;
    const char *p = line;
    size_t len;

    if (!line) {
        errno = EINVAL;
        return NULL;
    }
    if (!(rec = calloc (1, sizeof (*rec))))
        return NULL;
    rec->token = -1;

    if (strncmp (p, "(gdb)", 5) == 0) {
        p += 5;
        rec->type = GDBMI_RECORD_PROMPT;
        goto eol;
    }
    if (isdigit ((unsigned char)*p)) {
        char *end;
        errno = 0;
        rec->token = strtol (p, &end, 10);
        if (errno != 0)
            goto inval;
        p = end;
    }
    switch (*p++) {
        case '^':
            rec->type = GDBMI_RECORD_RESULT;
            break;
        case '*':
            rec->type = GDBMI_RECORD_EXEC;
            break;
        case '+':
            rec->type = GDBMI_RECORD_STATUS;
            break;
        case '=':
            rec->type = GDBMI_RECORD_NOTIFY;
            break;
        case '~':
            rec->type = GDBMI_RECORD_CONSOLE;
            break;
        case '@':
            rec->type = GDBMI_RECORD_TARGET;
            break;
        case '&':
            rec->type = GDBMI_RECORD_LOG;
            break;
        default:
            goto inval;
    }
    switch (rec->type) {
        case GDBMI_RECORD_CONSOLE:
        case GDBMI_RECORD_TARGET:
        case GDBMI_RECORD_LOG:
            if (!(rec->stream = parse_cstring (&p, &len)))
                goto error;
            break;
        default:
            if (!(rec->class_name = parse_name (&p)))
                goto error;
            if (!(rec->results = json_object ())) {
                errno = ENOMEM;
                goto error;
            }
            if (parse_record_results (&p, rec->results) < 0)
                goto error;
            break;
    }
eol:
    while (*p == ' ')
        p++;
    if (*p == '\r')
        p++;
    if (*p == '\n')
        p++;
    if (*p != '\0')
        goto inval;
    return rec;
inval:
    errno = EPROTO;
error:
    gdbmi_record_destroy (rec);
    return NULL;
}

void gdbmi_record_destroy (struct gdbmi_record *rec)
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

enum gdbmi_record_type gdbmi_record_type (const struct gdbmi_record *rec)
{
    return rec->type;
}

long gdbmi_record_token (const struct gdbmi_record *rec)
{
    return rec->token;
}

const char *gdbmi_record_class (const struct gdbmi_record *rec)
{
    return rec->class_name;
}

json_t *gdbmi_record_results (const struct gdbmi_record *rec)
{
    return rec->results;
}

const char *gdbmi_record_stream (const struct gdbmi_record *rec)
{
    return rec->stream;
}

// vi:ts=4 sw=4 expandtab
