###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""Find, wait for, and launch the jobs that a debugger attaches

wait_for_start() reads the shell.init and shell.start events of RFC 50,
as RFC 55 Implementation requires of a tool.
"""

import argparse
import errno
import os
import re
import time

import flux.constants
from flux.cli import base
from flux.job import JobException, cancel, event_wait, job_list_id
from flux.job._wrapper import _RAW as RAW
from flux.job.event import JobEventWatchFuture

STATE_PENDING = flux.constants.FLUX_JOB_STATE_PENDING
STATE_ENDED = (
    flux.constants.FLUX_JOB_STATE_CLEANUP | flux.constants.FLUX_JOB_STATE_INACTIVE
)


def wait_for_start(handle, jobid, timeout=None, report=print):
    """Wait until the tasks of jobid start, calling report with a message
    while the job is pending, and when it starts.  Return the shell.init
    and shell.start events.  Raise ValueError if the job ends first, or
    after timeout seconds.  Ctrl-C raises KeyboardInterrupt.
    """
    try:
        job = job_list_id(handle, jobid, attrs=["state"]).get_job()
    except FileNotFoundError:
        raise ValueError(f"job {jobid.f58} not found") from None
    if job["state"] & STATE_ENDED:
        raise ValueError(f"job {jobid.f58} has no running tasks")
    started = not job["state"] & STATE_PENDING
    init = None
    if not started:
        report(f"job {jobid.f58} is pending, waiting for it to start")
    future = JobEventWatchFuture(
        RAW.event_watch(
            handle,
            int(jobid),
            "guest.exec.eventlog",
            flux.constants.FLUX_JOB_EVENT_WATCH_WAITCREATE,
        )
    )
    deadline = time.time() + timeout if timeout else None
    try:
        while True:
            try:
                future.wait_for(0.5)
            except OSError as exc:
                if exc.errno != errno.ETIMEDOUT:
                    raise
                if deadline and time.time() > deadline:
                    raise ValueError(
                        f"timed out waiting for job {jobid.f58} to start"
                    ) from None
                continue
            event = future.get_event()
            if event is None or event.name == "complete":
                raise ValueError(f"job {jobid.f58} has no running tasks")
            if event.name == "init" and not started:
                report(f"job {jobid.f58} started, waiting for its tasks")
                started = True
            if event.name == "shell.init":
                init = event
            if event.name == "shell.start":
                if init is None:
                    raise ValueError("shell.start was not preceded by shell.init")
                return init, event
    finally:
        if future.needs_cancel:
            future.cancel(stop=True)


class Launcher(base.SubmitBaseCmd):
    """Submit jobs from flux run options and a command, with their tasks
    stopped in exec, so that a debugger attaches before they run.  prog
    names the command in usage messages.
    """

    def __init__(self, prog="flux thrip run"):
        usage = f"{prog} [OPTIONS...] COMMAND [ARGS...]"
        super().__init__("flux run", usage=usage)
        self.parser.prog = prog
        self.parser.add_argument(
            "command", nargs=argparse.REMAINDER, help="Job command and arguments"
        )
        for option in self.plugins.options:
            self.parser.add_argument(option.name, **option.kwargs)

    def parse(self, argv):
        """Parse options and a command.  Return (args, options), where
        options are the words of argv that precede the command.
        """
        try:
            args = self.parser.parse_args(argv)
        except SystemExit:
            raise ValueError("see 'flux run --help' for the options") from None
        if args.help is not None or args.list_plugins or args.dry_run:
            raise ValueError("--help, --list-plugins, and --dry-run are invalid")
        if not args.command:
            raise ValueError("a command is required")
        return args, argv[: len(argv) - len(args.command)]

    def jobspec_create(self, args):
        jobspec = super().jobspec_create(args)
        jobspec.setattr_shell_option("stop-tasks-in-exec", 1)
        jobspec.setattr_shell_option("exit-timeout", "none")
        return jobspec

    def launch(self, handle, args):
        """Submit a job, and wait until it starts.  Return its jobid."""
        self.flux_handle = handle
        jobid = self.submit(args)
        try:
            event_wait(handle, jobid, "start")
        except JobException as exc:
            raise ValueError(f"job {jobid.f58}: {exc}") from None
        except OSError:
            raise ValueError(f"job {jobid.f58} did not start") from None
        except KeyboardInterrupt:
            cancel(handle, jobid)
            raise
        return jobid


def find_executable(name, path):
    """Return the path of executable name, searching the directories of
    path if name has no '/'
    """
    if "/" in name:
        dirs = [""]
    else:
        dirs = path.replace("$PATH", os.environ.get("PATH", "")).split(":")
    for directory in dirs:
        full = os.path.join(directory or ".", name) if directory else name
        if os.path.isfile(full) and os.access(full, os.X_OK):
            return full if "/" in name else os.path.abspath(full)
    raise ValueError(f"{name}: executable not found")


REDIRECT = re.compile(r"^(<|>|2>)(.*)$")
REDIRECT_OPT = {"<": "--input", ">": "--output", "2>": "--error"}


def redirections(words):
    """Remove I/O redirections from words, e.g. '<in', '> out'.  Return the
    remaining words and the equivalent flux run options.
    """
    rest = []
    opts = []
    i = 0
    while i < len(words):
        m = REDIRECT.match(words[i])
        if not m:
            rest.append(words[i])
        else:
            path = m.group(2)
            if not path:
                i += 1
                if i == len(words):
                    raise ValueError(f"{m.group(1)} requires a file")
                path = words[i]
            opts.append(f"{REDIRECT_OPT[m.group(1)]}={path}")
        i += 1
    return rest, opts
