#!/bin/false
##############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
##############################################################
#
# flux-debug: reference front end for the node-local debug-local.* protocol.
#
# This is the minimal reference client that talks directly to the tier-2
# per-shell gdb service (src/shell/debug/debug.c) of a running job, per the
# working spec PROTOCOL-debug-local.md.  It discovers a job's shell service and
# fans requests out to the shell(s), rendering the unreduced per-rank results.
#
# The fan-out is deliberately a swappable transport: today it is a client-side
# loop over the job's shell ranks (serviceable for small jobs / small rank
# subsets); when the tier-3 fabric tree lands it can be replaced by a single
# leader RPC without changing the CLI or the JSON.

import json
import logging
import sys

import flux
import flux.util
from flux.cli.argparse import FluxArgumentParser
from flux.idset import IDset
from flux.job import JobID, event_wait, job_kvs_lookup
from flux.resource import Rv1Set

LOGGER = logging.getLogger("flux-debug")


class DebugSession:
    """Client to a job's node-local ``debug-local.*`` services.

    Discovers the shell service name and the broker ranks hosting the job's
    shells, then fans a request out to each shell and concatenates the
    per-rank result arrays (each shell only acts on its own local tasks).
    """

    def __init__(self, handle, jobid):
        self.handle = handle
        self.jobid = jobid
        self.service, self.leader_rank, self.shell_ranks = self._discover()

    def _discover(self):
        # The shell.init exec event carries the service name and leader rank;
        # the job's R gives the broker ranks the shells run on.
        event = event_wait(
            self.handle, self.jobid, "shell.init", eventlog="guest.exec.eventlog"
        )
        service = event.context["service"]
        leader_rank = event.context["leader-rank"]
        resource_set = job_kvs_lookup(self.handle, self.jobid, keys=["R"], decode=True)[
            "R"
        ]
        shell_ranks = list(Rv1Set(resource_set).ranks())
        return service, leader_rank, shell_ranks

    def fanout(self, op, payload, key):
        """Send debug-local.<op> to every shell rank; concat resp[key]."""
        topic = f"{self.service}.debug-local.{op}"
        futures = {
            rank: self.handle.rpc(topic, payload, nodeid=int(rank))
            for rank in self.shell_ranks
        }
        results = []
        for rank, future in futures.items():
            try:
                results.extend(future.get().get(key, []))
            except OSError as exc:
                # A shell may have exited, or (multi-node, open question) not
                # be reachable by nodeid; report, but do not fail the whole op.
                LOGGER.warning("shell rank %d: %s", rank, exc.strerror or str(exc))
        return results

    def attach(self, ranks):
        return self.fanout("attach", {"ranks": ranks}, "results")

    def detach(self, ranks):
        return self.fanout("detach", {"ranks": ranks}, "results")

    def interrupt(self, ranks):
        return self.fanout("interrupt", {"ranks": ranks}, "results")

    def status(self, ranks):
        return self.fanout("status", {"ranks": ranks}, "targets")

    def command(self, ranks, mi, timeout=0.0):
        payload = {"ranks": ranks, "mi": mi, "timeout": timeout}
        return self.fanout("command", payload, "results")


def _entry_idset(entry):
    """The rank identity of an entry as an IDset: 'ranks' set or 'rank'."""
    if "ranks" in entry:
        return IDset(str(entry["ranks"]))
    if "rank" in entry:
        return IDset(int(entry["rank"]))
    return IDset()


def _first_rank(entry):
    ids = list(_entry_idset(entry))
    return ids[0] if ids else -1


def _by_rank(entries):
    return sorted(entries, key=_first_rank)


def _ident(entry):
    """Label an entry by its rank (unreduced) or ranks idset (reduced)."""
    if "ranks" in entry:
        return f"ranks {entry['ranks']}"
    return f"rank {entry.get('rank', '?')}"


def reduce_entries(entries):
    """Client-side equivalence-class merge (mirrors the C debug_reduce).

    Group entries that are identical except for their rank identity, union
    their ranks into an idset, and emit [{ranks, <fields>}] ordered by lowest
    rank.  This also merges identical results *across* shells, so it is what
    reduces a multi-shell fan-out; being idset-keyed, it is re-reducible.
    """
    classes = {}
    for entry in entries:
        ids = _entry_idset(entry)
        fields = {k: v for k, v in entry.items() if k not in ("rank", "ranks")}
        key = json.dumps(fields, sort_keys=True)
        if key in classes:
            classes[key] = (classes[key][0] | ids, fields)
        else:
            classes[key] = (ids, fields)
    out = []
    for ids, fields in classes.values():
        out.append({**fields, "ranks": str(ids)})
    return sorted(out, key=_first_rank)


def render_status(targets):
    if not targets:
        print("No tasks are attached.")
        return
    print(f"{'RANK(S)':>8}  {'ATTACHED':>8}  STATE")
    for target in _by_rank(targets):
        ident = target["ranks"] if "ranks" in target else str(target["rank"])
        print(f"{ident:>8}  {str(target['attached']):>8}  {target['state']}")


def render_states(results):
    """Render attach/detach {rank|ranks, state, err} entries."""
    for result in _by_rank(results):
        err = result.get("err", 0)
        suffix = "" if err == 0 else f" (err {err})"
        print(f"{_ident(result)}: {result['state']}{suffix}")


def render_results(results):
    """Render command/interrupt {rank|ranks, state, class, result|msg}."""
    for result in _by_rank(results):
        head = (
            f"{_ident(result)} [{result.get('state', '?')}] "
            f"^{result.get('class', '?')}"
        )
        if "msg" in result:
            print(f"{head}: {result['msg']}")
        elif "result" in result:
            print(f"{head}: {json.dumps(result['result'])}")
        else:
            print(head)


def render_stacks(results):
    """Render -stack-list-frames output as a per-rank backtrace."""
    for result in _by_rank(results):
        print(f"=== {_ident(result)} [{result.get('state', '?')}] ===")
        stack = None
        if result.get("class") == "done" and isinstance(result.get("result"), dict):
            stack = result["result"].get("stack")
        if stack:
            for entry in stack:
                # mi_parse renders a result-list as [{"frame": {...}}, ...].
                frame = entry.get("frame", entry) if isinstance(entry, dict) else {}
                level = frame.get("level", "?")
                addr = frame.get("addr", "")
                func = frame.get("func", "??")
                if "file" in frame and "line" in frame:
                    loc = f" at {frame['file']}:{frame['line']}"
                elif "from" in frame:
                    loc = f" from {frame['from']}"
                else:
                    loc = ""
                print(f"  #{level}  {addr} {func}{loc}")
        elif "msg" in result:
            print(f"  <error: {result['msg']}>")
        else:
            print(f"  <no stack: ^{result.get('class', '?')}>")


def parse_args():
    parser = FluxArgumentParser(
        prog="flux-debug",
        usage="flux debug COMMAND [OPTIONS] JOBID",
        description="Drive the node-local gdb debug service of a running job.",
    )
    subparsers = parser.add_subparsers(dest="subcommand")
    subparsers.required = True

    def add_common(sub):
        sub.add_argument("jobid", type=JobID, help="target job")
        sub.add_argument(
            "--ranks",
            metavar="IDSET",
            default="all",
            help="target task ranks: an idset or 'all' (default: all)",
        )
        sub.add_argument(
            "--json",
            action="store_true",
            help="print the raw JSON instead of a table",
        )
        sub.add_argument(
            "--reduce",
            action="store_true",
            help="merge ranks with identical results into idset-keyed classes",
        )

    add_common(subparsers.add_parser("status", help="show per-task debug state"))

    stackdump = subparsers.add_parser(
        "stackdump", help="attach, print a backtrace per task, then detach"
    )
    add_common(stackdump)
    stackdump.add_argument(
        "--keep",
        action="store_true",
        help="leave tasks attached (do not detach afterward)",
    )

    add_common(subparsers.add_parser("attach", help="attach a debugger per task"))
    add_common(subparsers.add_parser("detach", help="detach the debugger"))
    add_common(
        subparsers.add_parser("interrupt", help="stop running tasks (-exec-interrupt)")
    )
    add_common(
        subparsers.add_parser("cont", help="continue stopped tasks (-exec-continue)")
    )

    exec_cmd = subparsers.add_parser(
        "exec", help="issue a raw gdb/MI command to each task"
    )
    add_common(exec_cmd)
    exec_cmd.add_argument(
        "--mi",
        required=True,
        metavar="COMMAND",
        help="a gdb/MI command, e.g. '-break-insert main' or '-exec-continue'",
    )
    exec_cmd.add_argument(
        "--timeout",
        type=float,
        default=0.0,
        metavar="SEC",
        help="per-command timeout in seconds (0 = none)",
    )

    return parser.parse_args()


@flux.util.CLIMain(LOGGER)
def main():
    sys.stdout = open(
        sys.stdout.fileno(), "w", encoding="utf8", errors="surrogateescape"
    )
    sys.stderr = open(
        sys.stderr.fileno(), "w", encoding="utf8", errors="surrogateescape"
    )

    args = parse_args()
    session = DebugSession(flux.Flux(), args.jobid)

    def emit(data, render):
        if args.reduce:
            data = reduce_entries(data)
        if args.json:
            print(json.dumps(data, indent=2))
        else:
            render(data)

    if args.subcommand == "status":
        emit(session.status(args.ranks), render_status)
    elif args.subcommand == "attach":
        emit(session.attach(args.ranks), render_states)
    elif args.subcommand == "detach":
        emit(session.detach(args.ranks), render_states)
    elif args.subcommand == "interrupt":
        emit(session.interrupt(args.ranks), render_results)
    elif args.subcommand == "cont":
        emit(session.command(args.ranks, "-exec-continue"), render_results)
    elif args.subcommand == "exec":
        emit(session.command(args.ranks, args.mi, args.timeout), render_results)
    elif args.subcommand == "stackdump":
        session.attach(args.ranks)
        results = session.command(args.ranks, "-stack-list-frames")
        emit(results, render_stacks)
        if not args.keep:
            session.detach(args.ranks)


if __name__ == "__main__":
    main()

# vi: ts=4 sw=4 expandtab
