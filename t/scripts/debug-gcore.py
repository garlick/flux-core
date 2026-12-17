###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

# flux job gcore, written with flux.debug, to test its classes.  Write a
# core of one task per group of tasks with the same stacks, or of every
# task with --all.
#
# Usage: debug-gcore.py [--all] [-o TEMPLATE] JOBID

import argparse
import sys

from flux.debug import Session
from flux.debug.results import mi_quote
from flux.debug.stacks import label_stacks, reduce_stacks, stack_groups
from flux.idset import IDset
from flux.job import JobID

parser = argparse.ArgumentParser()
parser.add_argument("--all", action="store_true")
parser.add_argument("-o", "--output", default="core.{{id}}.{{rank}}")
parser.add_argument("-t", "--timeout", type=float)
parser.add_argument("jobid", type=JobID)
args = parser.parse_args()

errors = 0
with Session(args.jobid, args.timeout, wait=True) as session:
    attached = [x["rank"] for x in session.attach() if "error" not in x]
    if args.all:
        groups = [IDset(str(r)) for r in attached]
    else:
        entries = reduce_stacks(label_stacks(session.backtrace()))
        groups, failed = stack_groups(entries)
        for entry in failed:
            print(f"{entry['ranks']}: {entry['error']}", file=sys.stderr)
            errors += 1
    for ranks in groups:
        rank = ranks.first()
        path = args.output.replace("{{id}}", args.jobid.f58)
        path = path.replace("{{rank}}", str(rank))
        mi = f"-interpreter-exec console {mi_quote('gcore ' + path)}"
        (result,) = session.command(mi, ranks=str(rank))
        _, host = session.shell_rank(rank)
        if "error" in result or result.get("class") != "done":
            print(f"{rank}: gcore failed", file=sys.stderr)
            errors += 1
            continue
        noun = "ranks" if ranks.count() > 1 else "rank"
        print(f"wrote: {host}:{path} ({noun} {ranks})")
sys.exit(1 if errors else 0)
