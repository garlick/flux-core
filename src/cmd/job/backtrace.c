/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* flux-job backtrace */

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

struct optparse_option backtrace_opts[] = {
    { .name = "ranks",
      .key = 'r',
      .has_arg = 1,
      .arginfo = "IDSET",
      .usage = "Include only task ranks in IDSET",
    },
    { .name = "threads",
      .key = 'T',
      .has_arg = 1,
      .arginfo = "LIST",
      .usage = "Include only threads in LIST of gdb thread ids (main thread"
               " is 1) and name patterns",
    },
    { .name = "no-reduce",
      .has_arg = 0,
      .usage = "Print each task and thread separately",
    },
    { .name = "tree",
      .has_arg = 0,
      .usage = "Merge the stacks of all tasks and threads into a call tree",
    },
    { .name = "json",
      .has_arg = 0,
      .usage = "Print stacks as JSON",
    },
    { .name = "color",
      .key = 'L',
      .has_arg = 2,
      .arginfo = "WHEN",
      .flags = OPTPARSE_OPT_SHORTOPT_OPTIONAL_ARG,
      .usage = "Colorize output; WHEN can be 'always' (default if"
               " omitted), 'never', or 'auto' (default)",
    },
    { .name = "timeout",
      .key = 't',
      .has_arg = 1,
      .arginfo = "DURATION",
      .usage = "Fail if tasks have not started, or the job shells have not"
               " responded, within DURATION (default: no limit)",
    },
    OPTPARSE_TABLE_END
};

void attach_progress (int done, int total, void *arg)
{
    if (done < total)
        fprintf (stderr, "\rflux-job: attached %d of %d tasks", done, total);
    else if (total > 0)
        fprintf (stderr, "\r\033[K");
    fflush (stderr);
}

struct backtrace {
    struct gdbmi_client *c;
    const char *threads;
    double timeout;
    struct idset *ranks;
    flux_future_t *start;
    flux_future_t *attach;
    flux_future_t *backtrace;
    json_t *result;
    flux_error_t error;     // why there is no result
};

static void backtrace_continuation (flux_future_t *f, void *arg)
{
    struct backtrace *bt = arg;

    if (gdbmi_client_backtrace_get (f, &bt->result, &bt->error) < 0)
        bt->result = NULL;
    if (gdbmi_client_detach (bt->c) < 0)
        log_err ("detach");
    flux_reactor_stop (flux_future_get_reactor (f));
}

static void attach_continuation (flux_future_t *f, void *arg)
{
    struct backtrace *bt = arg;

    if (gdbmi_client_attach_get (f, NULL, &bt->error) < 0)
        log_msg_exit ("%s", bt->error.text);
    if (!(bt->backtrace = gdbmi_client_backtrace (bt->c, bt->threads))
        || flux_future_then (bt->backtrace,
                             bt->timeout,
                             backtrace_continuation,
                             bt) < 0)
        log_err_exit ("backtrace");
}

static void start_continuation (flux_future_t *f, void *arg)
{
    struct backtrace *bt = arg;
    bool started;

    if (gdbmi_client_start_get (bt->c, f, &started, &bt->error) < 0) {
        if (bt->attach && errno == ENODATA) { // the canceled watch ended
            flux_future_destroy (f);
            bt->start = NULL;
            return;
        }
        log_msg_exit ("%s", bt->error.text);
    }
    if (!started || bt->attach) {
        flux_future_reset (f);
        return;
    }
    flux_future_reset (f); // for the end of the watch
    if (!(bt->attach = gdbmi_client_attach (bt->c,
                                            bt->ranks,
                                            isatty (STDERR_FILENO)
                                                ? attach_progress
                                                : NULL,
                                            NULL))
        || flux_future_then (bt->attach,
                             bt->timeout,
                             attach_continuation,
                             bt) < 0)
        log_err_exit ("attach");
}

int cmd_backtrace (optparse_t *p, int argc, char **argv)
{
    int optindex = optparse_option_index (p);
    const char *ranks = optparse_get_str (p, "ranks", "all");
    double timeout = optparse_get_duration (p, "timeout", -1.);
    int flags = optparse_get_color (p, "color") ? GDBMI_STACK_PRINT_COLOR : 0;
    struct backtrace bt = { 0 };
    idset_error_t idset_error;
    flux_jobid_t id;
    flux_t *h;
    int rc = 0;
    json_t *entries;
    json_t *e;

    if (argc - optindex != 1) {
        optparse_print_usage (p);
        exit (1);
    }
    if (!streq (ranks, "all")
        && !(bt.ranks = idset_decode_ex (ranks, -1, -1, 0, &idset_error)))
        log_msg_exit ("--ranks=%s: %s", ranks, idset_error.text);
    if (optparse_hasopt (p, "tree") && optparse_hasopt (p, "no-reduce"))
        log_msg_exit ("--tree and --no-reduce cannot be used together");
    id = parse_jobid (argv[optindex]);
    bt.threads = optparse_get_str (p, "threads", NULL);
    bt.timeout = timeout;

    if (!(h = flux_open (NULL, 0)))
        log_err_exit ("flux_open");
    if (!(bt.c = gdbmi_client_create (h, id))
        || !(bt.start = gdbmi_client_start (bt.c))
        || flux_future_then (bt.start, timeout, start_continuation, &bt) < 0)
        log_err_exit ("start");
    if (flux_reactor_run (flux_get_reactor (h), 0) < 0)
        log_err_exit ("flux_reactor_run");
    if (!bt.result)
        log_msg_exit ("%s", bt.error.text);
    if (bt.threads && !gdbmi_backtrace_selected (bt.result))
        log_msg_exit ("--threads=%s: no threads were selected", bt.threads);
    if (!(entries = gdbmi_backtrace_stacks (bt.result)))
        log_msg_exit ("error reading stacks");
    if (optparse_hasopt (p, "tree")) {
        json_t *reduced;
        if (!(reduced = gdbmi_stack_reduce (entries))
            || !(e = gdbmi_stack_tree (reduced)))
            log_msg_exit ("error building call tree");
        json_decref (reduced);
        json_decref (entries);
        entries = e;
    }
    else if (!optparse_hasopt (p, "no-reduce")) {
        if (!(e = gdbmi_stack_reduce (entries)))
            log_msg_exit ("error combining stacks");
        json_decref (entries);
        entries = e;
    }
    else {
        if (!(e = gdbmi_stack_expand (entries)))
            log_msg_exit ("error splitting stacks");
        json_decref (entries);
        entries = e;
    }
    if (optparse_hasopt (p, "json")) {
        if (json_dumpf (entries, stdout, JSON_COMPACT) < 0)
            log_msg_exit ("error writing JSON");
        printf ("\n");
    }
    else if (optparse_hasopt (p, "tree"))
        gdbmi_stack_tree_print (stdout, entries, flags);
    else
        gdbmi_stack_print (stdout, entries, flags);

    if (gdbmi_backtrace_has_error (bt.result))
        rc = 1;
    json_decref (entries);
    flux_future_destroy (bt.backtrace);
    flux_future_destroy (bt.attach);
    flux_future_destroy (bt.start);
    gdbmi_client_destroy (bt.c);
    idset_destroy (bt.ranks);
    flux_close (h);
    return rc;
}

/* vi: ts=4 sw=4 expandtab
 */
