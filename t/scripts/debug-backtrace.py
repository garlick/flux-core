###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

# flux job backtrace, written with flux.debug, to test its classes.
#
# Usage: debug-backtrace.py [--tree] [--threads=LIST] JOBID

import argparse
import sys

from flux.debug import Session
from flux.debug.stacks import (
    Painter,
    label_stacks,
    print_stacks,
    print_tree,
    reduce_stacks,
    stack_tree,
)
from flux.job import JobID

parser = argparse.ArgumentParser()
parser.add_argument("--tree", action="store_true")
parser.add_argument("--threads")
parser.add_argument("-t", "--timeout", type=float)
parser.add_argument("jobid", type=JobID)
args = parser.parse_args()

with Session(args.jobid, args.timeout, wait=True) as session:
    session.attach()
    result = session.backtrace(threads=args.threads)
entries = reduce_stacks(label_stacks(result))
if args.tree:
    print_tree(stack_tree(entries), Painter(False))
else:
    print_stacks(entries, Painter(False))
sys.exit(1 if any("error" in x for x in entries) else 0)
