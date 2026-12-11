/************************************************************\
 * Copyright 2026 Lawrence Livermore National Security, LLC
 * (c.f. AUTHORS, NOTICE.LLNS, COPYING)
 *
 * This file is part of the Flux resource manager framework.
 * For details, see https://github.com/flux-framework.
 *
 * SPDX-License-Identifier: LGPL-3.0
\************************************************************/

/* Log each shell.kill callback.  If the "fail" option is set,
 * the callback fails.
 */
#define FLUX_SHELL_PLUGIN_NAME "test-kill"

#if HAVE_CONFIG_H
#include "config.h"
#endif
#include <flux/core.h>
#include <flux/shell.h>

static int kill_cb (flux_plugin_t *p,
                    const char *topic,
                    flux_plugin_arg_t *args,
                    void *data)
{
    flux_shell_t *shell = data;
    int signum;
    int fail = 0;

    if (flux_plugin_arg_unpack (args,
                                FLUX_PLUGIN_ARG_IN,
                                "{s:i}",
                                "signum", &signum) < 0)
        return shell_log_errno ("shell.kill: %s",
                                flux_plugin_arg_strerror (args));
    if (flux_shell_getopt_unpack (shell, "test-kill-fail", "i", &fail) < 0)
        return -1;
    shell_log ("shell.kill signum=%d", signum);
    return fail ? -1 : 0;
}

int flux_plugin_init (flux_plugin_t *p)
{
    flux_shell_t *shell = flux_plugin_get_shell (p);

    return flux_plugin_add_handler (p, "shell.kill", kill_cb, shell);
}

// vi:ts=4 sw=4 expandtab
