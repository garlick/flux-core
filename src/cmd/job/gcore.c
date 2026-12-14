/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* flux-job gcore */

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <jansson.h>

#include <flux/core.h>
#include <flux/optparse.h>
#include <flux/idset.h>

#include "src/common/libutil/log.h"
#include "ccan/str/str.h"

#include "common.h"
#include "src/common/libgdbmi/client.h"
#include "src/common/libgdbmi/stack.h"
#include "src/common/libgdbmi/backtrace.h"

#define DEFAULT_OUTPUT "core.{{id}}.{{rank}}"

struct optparse_option gcore_opts[] = {
    { .name = "ranks",
      .key = 'r',
      .has_arg = 1,
      .arginfo = "IDSET",
      .usage = "Include only task ranks in IDSET",
    },
    { .name = "all",
      .key = 'a',
      .has_arg = 0,
      .usage = "Dump every task, not one task per group of tasks with the"
               " same stacks",
    },
    { .name = "output",
      .key = 'o',
      .has_arg = 1,
      .arginfo = "TEMPLATE",
      .usage = "Write each core to TEMPLATE, where {{id}} is the job id and"
               " {{rank}} is the task rank (default: " DEFAULT_OUTPUT ")",
    },
    { .name = "dry-run",
      .key = 'n',
      .has_arg = 0,
      .usage = "List the cores that would be written, and write none",
    },
    { .name = "force",
      .key = 'f',
      .has_arg = 0,
      .usage = "Do not ask for confirmation",
    },
    { .name = "threshold",
      .has_arg = 1,
      .arginfo = "N",
      .usage = "Ask for confirmation to write more than N cores"
               " (default: 16)",
    },
    { .name = "max-active",
      .has_arg = 1,
      .arginfo = "N",
      .usage = "Write at most N cores at once (default: 4)",
    },
    { .name = "timeout",
      .key = 't',
      .has_arg = 1,
      .arginfo = "DURATION",
      .usage = "Fail if tasks have not started, or the job shells have not"
               " responded to a request, within DURATION (default: no limit)",
    },
    OPTPARSE_TABLE_END
};

struct core {
    int rank;               // task that is dumped
    struct idset *ranks;    // tasks it stands for
    char *path;
    flux_future_t *f;
};

struct gcore {
    flux_t *h;
    struct gdbmi_client *c;
    struct idset *ranks;
    flux_future_t *start;
    flux_future_t *attach;
    flux_future_t *backtrace;
    json_t *attach_results;
    bool all;
    bool dry_run;
    bool force;
    int threshold;
    const char *output;
    char idstr[32];
    double timeout;
    struct core *cores;
    int ncores;
    int next;               // next core to start
    int active;
    int max_active;
    int errors;
};

/* Replace {{id}} and {{rank}} in 'template'.
 */
static char *expand (const char *template, const char *id, int rank)
{
    char rankstr[32];
    size_t size = 1;
    char *s;
    const char *p;
    char *q;

    snprintf (rankstr, sizeof (rankstr), "%d", rank);
    for (p = template; *p; p++) {
        if (strstarts (p, "{{id}}"))
            size += strlen (id);
        else if (strstarts (p, "{{rank}}"))
            size += strlen (rankstr);
        size++;
    }
    if (!(s = calloc (1, size)))
        return NULL;
    for (p = template, q = s; *p;) {
        if (strstarts (p, "{{id}}")) {
            q = stpcpy (q, id);
            p += strlen ("{{id}}");
        }
        else if (strstarts (p, "{{rank}}")) {
            q = stpcpy (q, rankstr);
            p += strlen ("{{rank}}");
        }
        else
            *q++ = *p++;
    }
    return s;
}

/* Quote 'path' for the argument of gcore as an MI c-string.
 */
static char *gcore_mi (const char *path)
{
    const char *prefix = "-interpreter-exec console \"gcore ";
    char *s;
    char *q;

    if (!(s = malloc (strlen (prefix) + strlen (path) * 2 + 2)))
        return NULL;
    q = stpcpy (s, prefix);
    for (const char *p = path; *p; p++) {
        if (*p == '"' || *p == '\\')
            *q++ = '\\';
        *q++ = *p;
    }
    *q++ = '"';
    *q = '\0';
    return s;
}

static int add_core (struct gcore *g, int rank, struct idset *ranks)
{
    struct core *cores;

    if (!(cores = realloc (g->cores, (g->ncores + 1) * sizeof (cores[0]))))
        return -1;
    g->cores = cores;
    memset (&g->cores[g->ncores], 0, sizeof (g->cores[0]));
    g->cores[g->ncores].rank = rank;
    g->cores[g->ncores].ranks = ranks;
    g->ncores++;
    return 0;
}

static void cores_destroy (struct gcore *g)
{
    for (int i = 0; i < g->ncores; i++) {
        idset_destroy (g->cores[i].ranks);
        free (g->cores[i].path);
        flux_future_destroy (g->cores[i].f);
    }
    free (g->cores);
}

/* Dump each attached task in 'attach_results'.
 */
static void select_all (struct gcore *g, json_t *attach_results)
{
    size_t index;
    json_t *entry;
    int rank;
    struct idset *ranks;

    json_array_foreach (attach_results, index, entry) {
        const char *errstr = NULL;

        if (json_unpack (entry, "{s:i s?s}", "rank", &rank, "error", &errstr)
            < 0)
            log_msg_exit ("error decoding attach result");
        if (errstr) {
            log_msg ("%d: %s", rank, errstr);
            g->errors++;
            continue;
        }
        if (!(ranks = idset_create (0, IDSET_FLAG_AUTOGROW))
            || idset_set (ranks, rank) < 0
            || add_core (g, rank, ranks) < 0)
            log_msg_exit ("out of memory");
    }
}

/* Group tasks that belong to the same stack entries after reduction, so
 * that each thread of every task in a group has the same stack, and dump
 * the lowest rank of each group.
 */
static void select_groups (struct gcore *g, json_t *result)
{
    json_t *entries;
    json_t *reduced;
    json_t *groups;
    json_t *bykey;
    size_t index;
    json_t *entry;
    const char *key;
    json_t *val;

    if (!(entries = gdbmi_backtrace_stacks (result)))
        log_msg_exit ("error reading stacks");
    if (!(reduced = gdbmi_stack_reduce (entries)))
        log_msg_exit ("error combining stacks");
    if (!(groups = json_object ()))
        log_msg_exit ("out of memory");
    // map each rank to the list of entries it belongs to
    json_array_foreach (reduced, index, entry) {
        const char *s;
        struct idset *ids;
        unsigned int rank;

        if (json_unpack (entry, "{s:s}", "ranks", &s) < 0
            || !(ids = idset_decode (s)))
            log_msg_exit ("error decoding stack entry");
        if (json_object_get (entry, "error")) {
            log_msg ("%s: %s",
                     s,
                     json_string_value (json_object_get (entry, "error")));
            g->errors++;
            idset_destroy (ids);
            continue;
        }
        rank = idset_first (ids);
        while (rank != IDSET_INVALID_ID) {
            char rankstr[32];
            json_t *a;

            snprintf (rankstr, sizeof (rankstr), "%u", rank);
            if (!(a = json_object_get (groups, rankstr))) {
                if (!(a = json_array ())
                    || json_object_set_new (groups, rankstr, a) < 0)
                    log_msg_exit ("out of memory");
            }
            if (json_array_append_new (a, json_integer (index)) < 0)
                log_msg_exit ("out of memory");
            rank = idset_next (ids, rank);
        }
        idset_destroy (ids);
    }
    // ranks with the same list of entries form a group
    if (!(bykey = json_object ()))
        log_msg_exit ("out of memory");
    json_object_foreach (groups, key, val) {
        char *s;
        json_t *a;

        if (!(s = json_dumps (val, JSON_COMPACT)))
            log_msg_exit ("out of memory");
        if (!(a = json_object_get (bykey, s))) {
            if (!(a = json_array ()) || json_object_set_new (bykey, s, a) < 0)
                log_msg_exit ("out of memory");
        }
        if (json_array_append_new (a, json_integer (strtol (key, NULL, 10)))
            < 0)
            log_msg_exit ("out of memory");
        free (s);
    }
    json_object_foreach (bykey, key, val) {
        struct idset *ranks;
        json_t *rank;

        if (!(ranks = idset_create (0, IDSET_FLAG_AUTOGROW)))
            log_msg_exit ("out of memory");
        json_array_foreach (val, index, rank) {
            if (idset_set (ranks, json_integer_value (rank)) < 0)
                log_msg_exit ("out of memory");
        }
        if (add_core (g, idset_first (ranks), ranks) < 0)
            log_msg_exit ("out of memory");
    }
    json_decref (bykey);
    json_decref (groups);
    json_decref (reduced);
    json_decref (entries);
}

static int core_cmp (const void *a, const void *b)
{
    const struct core *c1 = a;
    const struct core *c2 = b;

    return c1->rank - c2->rank;
}

static const char *core_host (struct gcore *g, struct core *core)
{
    uint32_t broker_rank;

    if (gdbmi_client_broker_rank (g->c, core->rank, &broker_rank) < 0)
        return "unknown";
    return flux_get_hostbyrank (g->h, broker_rank);
}

static void print_core (struct gcore *g, struct core *core, const char *msg)
{
    char *ranks = idset_encode (core->ranks, IDSET_FLAG_RANGE);

    printf ("%s: %s:%s (%s %s)\n",
            msg,
            core_host (g, core),
            core->path,
            idset_count (core->ranks) > 1 ? "ranks" : "rank",
            ranks ? ranks : "?");
    free (ranks);
}

static bool confirm (int count)
{
    char buf[16];

    if (!isatty (STDIN_FILENO))
        return false;
    fprintf (stderr, "flux-job: write %d core files? [y/N] ", count);
    if (!fgets (buf, sizeof (buf), stdin))
        return false;
    return buf[0] == 'y' || buf[0] == 'Y';
}

static void start_next (struct gcore *g);

static void detach (struct gcore *g)
{
    if (gdbmi_client_detach (g->c) < 0)
        log_err ("detach");
    flux_reactor_stop (flux_get_reactor (g->h));
}

static void gcore_continuation (flux_future_t *f, void *arg)
{
    struct gcore *g = arg;
    struct core *core = NULL;
    flux_error_t error;
    json_t *result;
    const char *class = NULL;
    const char *errstr = NULL;
    const char *output = NULL;

    for (int i = 0; i < g->ncores; i++) {
        if (g->cores[i].f == f)
            core = &g->cores[i];
    }
    if (gdbmi_client_command_rank_get (f, &result, &error) < 0) {
        log_msg ("%d: %s", core->rank, error.text);
        g->errors++;
        goto done;
    }
    (void)json_unpack (result,
                       "{s?s s?s s?{s?s} s?s}",
                       "class", &class,
                       "error", &errstr,
                       "result", "msg", &errstr,
                       "output", &output);
    if (errstr || !class || !streq (class, "done")) {
        log_msg ("%d: %s", core->rank, errstr ? errstr : "gcore failed");
        g->errors++;
    }
    else if (output && strstr (output, "Failed to write corefile")) {
        print_core (g, core, "truncated");
        g->errors++;
    }
    else
        print_core (g, core, "wrote");
done:
    fflush (stdout);
    g->active--;
    start_next (g);
    if (g->active == 0)
        detach (g);
}

static void start_next (struct gcore *g)
{
    while (g->active < g->max_active && g->next < g->ncores) {
        struct core *core = &g->cores[g->next++];
        char *mi;

        if (!(mi = gcore_mi (core->path))
            || !(core->f = gdbmi_client_command_rank (g->c, core->rank, mi))
            || flux_future_then (core->f,
                                 g->timeout,
                                 gcore_continuation,
                                 g) < 0)
            log_err_exit ("%d: gcore", core->rank);
        free (mi);
        g->active++;
    }
}

/* The tasks to dump are known.  Write their cores, or say what would be
 * written.
 */
static void dump (struct gcore *g)
{
    qsort (g->cores, g->ncores, sizeof (g->cores[0]), core_cmp);
    if (g->ncores > 1 && !strstr (g->output, "{{rank}}"))
        log_msg_exit ("--output must contain {{rank}} to write more than"
                      " one core");
    for (int i = 0; i < g->ncores; i++) {
        if (!(g->cores[i].path = expand (g->output,
                                         g->idstr,
                                         g->cores[i].rank)))
            log_msg_exit ("out of memory");
    }
    if (g->dry_run) {
        for (int i = 0; i < g->ncores; i++)
            print_core (g, &g->cores[i], "would write");
    }
    else if (g->ncores > g->threshold
             && !g->force
             && !confirm (g->ncores)) {
        log_msg ("not writing %d core files (-f to confirm)", g->ncores);
        g->errors++;
    }
    else {
        start_next (g);
        if (g->active > 0)
            return;
    }
    detach (g);
}

static void backtrace_continuation (flux_future_t *f, void *arg)
{
    struct gcore *g = arg;
    flux_error_t error;
    json_t *result;

    if (gdbmi_client_backtrace_get (f, &result, &error) < 0)
        log_msg_exit ("%s", error.text);
    select_groups (g, result);
    dump (g);
}

static void attach_continuation (flux_future_t *f, void *arg)
{
    struct gcore *g = arg;
    flux_error_t error;

    if (gdbmi_client_attach_get (f, &g->attach_results, &error) < 0)
        log_msg_exit ("%s", error.text);
    if (g->all) {
        select_all (g, g->attach_results);
        dump (g);
        return;
    }
    if (!(g->backtrace = gdbmi_client_backtrace (g->c, NULL))
        || flux_future_then (g->backtrace,
                             g->timeout,
                             backtrace_continuation,
                             g) < 0)
        log_err_exit ("backtrace");
}

static void start_continuation (flux_future_t *f, void *arg)
{
    struct gcore *g = arg;
    flux_error_t error;
    bool started;

    if (gdbmi_client_start_get (g->c, f, &started, &error) < 0) {
        if (g->attach && errno == ENODATA) { // the canceled watch ended
            flux_future_destroy (f);
            g->start = NULL;
            return;
        }
        log_msg_exit ("%s", error.text);
    }
    if (!started || g->attach) {
        flux_future_reset (f);
        return;
    }
    flux_future_reset (f); // for the end of the watch
    if (!(g->attach = gdbmi_client_attach (g->c,
                                           g->ranks,
                                           isatty (STDERR_FILENO)
                                               ? attach_progress
                                               : NULL,
                                           NULL))
        || flux_future_then (g->attach,
                             g->timeout,
                             attach_continuation,
                             g) < 0)
        log_err_exit ("attach");
}

int cmd_gcore (optparse_t *p, int argc, char **argv)
{
    int optindex = optparse_option_index (p);
    const char *ranks = optparse_get_str (p, "ranks", "all");
    double timeout = optparse_get_duration (p, "timeout", -1.);
    struct gcore g = { 0 };
    idset_error_t idset_error;
    flux_jobid_t id;

    if (argc - optindex != 1) {
        optparse_print_usage (p);
        exit (1);
    }
    if (!streq (ranks, "all")
        && !(g.ranks = idset_decode_ex (ranks, -1, -1, 0, &idset_error)))
        log_msg_exit ("--ranks=%s: %s", ranks, idset_error.text);
    if ((g.max_active = optparse_get_int (p, "max-active", 4)) < 1)
        log_msg_exit ("--max-active must be at least 1");
    if ((g.threshold = optparse_get_int (p, "threshold", 16)) < 0)
        log_msg_exit ("--threshold must not be negative");
    id = parse_jobid (argv[optindex]);
    if (flux_job_id_encode (id, "f58", g.idstr, sizeof (g.idstr)) < 0)
        log_err_exit ("error encoding job id");
    g.output = optparse_get_str (p, "output", DEFAULT_OUTPUT);
    g.all = optparse_hasopt (p, "all");
    g.dry_run = optparse_hasopt (p, "dry-run");
    g.force = optparse_hasopt (p, "force");
    g.timeout = timeout;

    if (!(g.h = flux_open (NULL, 0)))
        log_err_exit ("flux_open");
    if (!(g.c = gdbmi_client_create (g.h, id))
        || !(g.start = gdbmi_client_start (g.c))
        || flux_future_then (g.start, timeout, start_continuation, &g) < 0)
        log_err_exit ("start");
    if (flux_reactor_run (flux_get_reactor (g.h), 0) < 0)
        log_err_exit ("flux_reactor_run");

    cores_destroy (&g);
    flux_future_destroy (g.backtrace);
    flux_future_destroy (g.attach);
    flux_future_destroy (g.start);
    gdbmi_client_destroy (g.c);
    idset_destroy (g.ranks);
    flux_close (g.h);
    return g.errors > 0 ? 1 : 0;
}

/* vi: ts=4 sw=4 expandtab
 */
