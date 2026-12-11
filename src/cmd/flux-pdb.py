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

import argparse
import cmd
import fnmatch
import json
import logging
import os
import readline
import signal
import sys
import threading

import flux
import flux.util
from flux.cli.argparse import FluxArgumentParser
from flux.eventlog import EventLogEvent
from flux.idset import IDset
from flux.job import JobID, event_wait, job_kvs_lookup
from flux.resource import ResourceSet

LOGGER = logging.getLogger("flux-pdb")


def waitstatus(status):
    if os.WIFSIGNALED(status):
        return f"killed by {signal.Signals(os.WTERMSIG(status)).name}"
    return f"exit code {os.WEXITSTATUS(status)}"


class JobShells:
    """Send debug requests to every shell of a job and gather the results"""

    def __init__(self, handle, jobid):
        self.handle = handle
        self.jobid = jobid
        event = event_wait(handle, jobid, "shell.init", eventlog="guest.exec.eventlog")
        self.service = event.context["service"]
        R = job_kvs_lookup(handle, jobid, keys=["R"])["R"]
        self.ranks = list(ResourceSet(R).ranks)

    def job_status(self):
        """Describe why the job is ending, or return None if it is not"""
        data = job_kvs_lookup(self.handle, self.jobid, keys=["eventlog"])
        lines = data["eventlog"].splitlines()
        note = None
        for event in map(EventLogEvent, lines):
            if event.name == "exception" and event.context["severity"] == 0:
                note = f"job exception: {event.context['type']}"
                if event.context.get("note"):
                    note += f": {event.context['note']}"
                break
            if event.name == "finish":
                note = f"job finished: {waitstatus(event.context['status'])}"
        return note

    def rpc(self, method, payload):
        topic = f"{self.service}.debug.{method}"
        futures = [self.handle.rpc(topic, payload, nodeid=rank) for rank in self.ranks]
        results = []
        errors = []
        for rank, future in zip(self.ranks, futures):
            try:
                results.extend(future.get()["results"])
            except OSError as exc:
                errors.append((rank, exc))
        if errors:
            note = self.job_status()
            if note and not results:
                raise ValueError(note)
            for rank, exc in errors:
                LOGGER.warning("broker rank %d: %s", rank, exc.strerror)
        return sorted(results, key=lambda x: x["rank"])

    def attach(self, ranks):
        return self.rpc("attach", {"ranks": ranks})

    def detach(self, ranks):
        return self.rpc("detach", {"ranks": ranks})

    def status(self, ranks):
        return self.rpc("status", {"ranks": ranks})

    def command(self, ranks, mi, timeout=0.0):
        return self.rpc("command", {"ranks": ranks, "mi": mi, "timeout": timeout})


def sort_key(entry):
    if "ranks" in entry:
        rank = IDset(entry["ranks"]).first()
    else:
        rank = entry["rank"]
    return (rank, entry.get("thread", ""))


def reduce(results):
    """Combine results that differ only in rank"""
    groups = {}
    for entry in results:
        fields = {k: v for k, v in entry.items() if k != "rank"}
        key = json.dumps(fields, sort_keys=True)
        if key not in groups:
            groups[key] = (IDset(), fields)
        groups[key][0].set(entry["rank"])
    out = [{"ranks": str(ids), **fields} for ids, fields in groups.values()]
    return sorted(out, key=sort_key)


def ident(entry):
    if "ranks" in entry:
        return entry["ranks"]
    return str(entry["rank"])


def print_states(results):
    for entry in results:
        line = f"{ident(entry)}: {entry['state']}"
        if "error" in entry:
            line += f": {entry['error']}"
        elif "reason" in entry:
            line += f": {entry['reason']}"
        print(line)


def print_results(results):
    for entry in results:
        line = f"{ident(entry)}: {entry['state']}"
        if "error" in entry:
            line += f": {entry['error']}"
        elif entry["class"] == "error":
            line += f": {entry['result'].get('msg', 'error')}"
        elif entry["result"]:
            line += f": {json.dumps(entry['result'])}"
        print(line)
        if "console" in entry:
            print_console(entry["console"])


def print_console(text):
    for line in text.rstrip("\n").split("\n"):
        print(f"  {line}")


def print_stacks(results):
    for entry in results:
        label = ident(entry)
        if "thread" in entry:
            label += f"/{entry['thread']}"
        print(f"{label}:")
        if "error" in entry:
            print(f"  {entry['error']}")
            continue
        for frame in entry["stack"]:
            line = f"  #{frame['level']} {frame.get('func', '??')}"
            if "file" in frame and "line" in frame:
                line += f" at {frame['file']}:{frame['line']}"
            elif "file" in frame:
                line += f" in {frame['file']}"
            elif "from" in frame:
                line += f" from {frame['from']}"
            print(line)


def stack_entry(entry, thread=None):
    """Convert a -stack-list-frames result to a stack entry.
    Frame addresses are dropped so that identical stacks can be reduced.
    """
    out = {"rank": entry["rank"]}
    if thread is not None:
        out["thread"] = thread
    out["state"] = entry["state"]
    if "error" in entry:
        out["error"] = entry["error"]
    elif entry["class"] != "done":
        out["error"] = entry["result"].get("msg", "error")
    else:
        keys = ("level", "func", "file", "line", "from")
        out["stack"] = [
            {k: v for k, v in item["frame"].items() if k in keys}
            for item in entry["result"]["stack"]
        ]
    return out


def reduce_stacks(results):
    """Combine stacks with the same sequence of functions.  A frame's line
    is kept only if it is the same for all members of the group.
    """
    groups = {}
    for entry in results:
        fields = {k: v for k, v in entry.items() if k not in ("rank", "stack")}
        if "stack" in entry:
            fields["stack"] = [
                {k: v for k, v in frame.items() if k != "line"}
                for frame in entry["stack"]
            ]
        key = json.dumps(fields, sort_keys=True)
        if key not in groups:
            groups[key] = (IDset(), fields, entry.get("stack"))
        ids, fields, stack = groups[key]
        ids.set(entry["rank"])
        for merged, frame in zip(stack or [], entry.get("stack", [])):
            if merged.get("line") != frame.get("line"):
                merged.pop("line", None)
    out = []
    for ids, fields, stack in groups.values():
        if stack is not None:
            fields["stack"] = stack
        out.append({"ranks": str(ids), **fields})
    return sorted(out, key=sort_key)


def output(shells, args, results, printer):
    explain(shells, results)
    if args.reduce and printer == print_stacks:
        results = reduce_stacks(results)
    elif args.reduce:
        results = reduce(results)
    if args.json:
        print(json.dumps(results))
    else:
        printer(results)


def explain(shells, results):
    """If some tasks are not attached, say why the job is ending, if it is"""
    attached = ("stopped", "running", "attaching")
    if not results or any(x["state"] not in attached for x in results):
        note = shells.job_status()
        if note:
            LOGGER.warning(note)


def cmd_status(shells, args):
    output(shells, args, shells.status(args.ranks), print_states)


def thread_stacks(shells, args):
    """Get the stack of each thread whose name matches args.threads"""
    patterns = args.threads.split(",")
    results = []
    threads = {}  # thread id -> {rank: thread name}
    for entry in shells.command(args.ranks, "-thread-info", args.timeout):
        if "error" in entry or entry["class"] != "done":
            results.append(stack_entry(entry))
            continue
        tlist = entry["result"]["threads"]
        names = [x.get("name", x["id"]) for x in tlist]
        for thread, name in zip(tlist, names):
            if not any(fnmatch.fnmatchcase(name, p) for p in patterns):
                continue
            if names.count(name) > 1:
                name += f"[{thread['id']}]"
            threads.setdefault(thread["id"], {})[entry["rank"]] = name
    for tid, names in threads.items():
        ranks = str(IDset(list(names)))
        mi = f"-stack-list-frames --thread {tid}"
        for entry in shells.command(ranks, mi, args.timeout):
            results.append(stack_entry(entry, names[entry["rank"]]))
    return results


def cmd_stackdump(shells, args):
    attached = {x["rank"] for x in shells.status(args.ranks)}
    shells.attach(args.ranks)
    try:
        if args.threads:
            results = thread_stacks(shells, args)
        else:
            results = shells.command(args.ranks, "-stack-list-frames", args.timeout)
            results = [stack_entry(entry) for entry in results]
        output(shells, args, results, print_stacks)
    finally:
        new = [x["rank"] for x in shells.status(args.ranks)]
        new = [rank for rank in new if rank not in attached]
        if new:
            shells.detach(str(IDset(new)))


COMMANDS = ("status", "stackdump")


def mi_quote(text):
    """Quote text as an MI c-string"""
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def brief(entry):
    """Reduce a command result to rank, state, and a short message"""
    out = {"rank": entry["rank"], "state": entry["state"]}
    if entry.get("class") == "running":
        out["state"] = "running"
    if "error" in entry:
        out["text"] = entry["error"]
    elif entry["class"] == "error":
        out["text"] = entry["result"].get("msg", "error")
    return out


class Watcher(threading.Thread):
    """Report stops sent by debug.watch while the prompt is idle"""

    def __init__(self, shells, notify):
        super().__init__(daemon=True)
        self.shells = shells
        self.notify = notify

    def watch_cb(self, future, first):
        try:
            results = future.get()["results"]
        except OSError:
            return
        if not first[0]:
            for entry in results:
                if entry["state"] in ("exited", "failed") or (
                    entry["state"] == "stopped" and "reason" in entry
                ):
                    self.notify(entry)
        first[0] = False
        future.reset()

    def run(self):
        handle = flux.Flux()
        topic = f"{self.shells.service}.debug.watch"
        futures = []
        for rank in self.shells.ranks:
            future = handle.rpc(
                topic, {}, nodeid=rank, flags=flux.constants.FLUX_RPC_STREAMING
            )
            future.then(self.watch_cb, [True])
            futures.append(future)
        handle.reactor_run()


class Interactive(cmd.Cmd):
    """Read pdb commands from stdin and apply them to the focused tasks"""

    def __init__(self, shells):
        super().__init__()
        self.shells = shells
        self.focus = "all"
        self.thread = None  # thread name or gdb thread id
        self.frame = None
        self.attached = set()  # ranks attached by this session
        self.tty = sys.stdin.isatty()
        self.use_rawinput = self.tty
        self.update_prompt()

    def run(self):
        if self.tty:
            Watcher(self.shells, self.notify).start()
        while True:
            try:
                self.cmdloop()
                break
            except KeyboardInterrupt:
                print()
                self.do_interrupt("")
        self.release()

    def update_prompt(self):
        self.prompt = f"pdb[{self.focus}]> " if self.tty else ""

    def notify(self, entry):
        line = f"{entry['rank']}: {entry['state']}"
        if "error" in entry:
            line += f": {entry['error']}"
        elif "reason" in entry:
            line += f": {entry['reason']}"
        text = readline.get_line_buffer()
        sys.stdout.write(f"\r\033[K{line}\n{self.prompt}{text}")
        sys.stdout.flush()

    def release(self):
        """Detach the tasks attached by this session"""
        if self.attached:
            self.shells.detach(str(IDset(sorted(self.attached))))
            self.attached.clear()

    def get_names(self):
        """Hide aliases and EOF from help"""
        hidden = ("do_c", "do_bt", "do_p", "do_q", "do_EOF")
        return [x for x in super().get_names() if x not in hidden]

    def emptyline(self):
        pass

    def default(self, line):
        print(f"unknown command: {line.split()[0]}.  Try 'help'.")

    def onecmd(self, line):
        try:
            return super().onecmd(line)
        except (OSError, ValueError) as exc:
            print(f"error: {getattr(exc, 'strerror', None) or exc}")
        return False

    def show_text(self, results, key):
        """Print entries that have text under 'key', grouped by rank"""
        values = []
        for entry in results:
            out = {"rank": entry["rank"]}
            if "error" in entry:
                out["text"] = entry["error"]
            elif entry["class"] != "done":
                out["text"] = entry["result"].get("msg", "error")
            else:
                out["text"] = key(entry)
            values.append(out)
        for entry in reduce(values):
            text = entry["text"].rstrip("\n")
            if "\n" in text:
                print(f"{ident(entry)}:")
                print_console(text)
            else:
                print(f"{ident(entry)}: {text}")

    def resolve(self):
        """Map the selected thread to a gdb thread id on each focused task.
        Return a list of (ranks, options) pairs.
        """
        if self.thread is None and self.frame is None:
            return [(self.focus, "")]
        groups = {}
        for entry in self.shells.command(self.focus, "-thread-info"):
            if "error" in entry or entry["class"] != "done":
                continue
            result = entry["result"]
            tid = None
            if self.thread is None:
                tid = result.get("current-thread-id")
            else:
                for thread in result["threads"]:
                    if self.thread in (thread["id"], thread.get("name")):
                        tid = thread["id"]
                        break
            if tid is None:
                print(f"{entry['rank']}: no thread {self.thread}")
                continue
            opts = f"--thread {tid}"
            if self.frame is not None:
                opts += f" --frame {self.frame}"
            groups.setdefault(opts, []).append(entry["rank"])
        return [(str(IDset(ranks)), opts) for opts, ranks in groups.items()]

    def command(self, mi, args=""):
        """Run 'mi OPTIONS args' on the focused tasks, where OPTIONS select
        the thread and frame.
        """
        results = []
        for ranks, opts in self.resolve():
            line = " ".join(x for x in (mi, opts, args) if x)
            results.extend(self.shells.command(ranks, line))
        return sorted(results, key=lambda x: x["rank"])

    def do_focus(self, arg):
        """focus [IDSET|all]: show or set the tasks that commands apply to"""
        if arg:
            if arg != "all":
                arg = str(IDset(arg))
            self.focus = arg
            self.update_prompt()
        print(f"focus: {self.focus}")

    def do_status(self, arg):
        """status: list attached tasks"""
        print_states(reduce(self.shells.status(self.focus)))

    def do_attach(self, arg):
        """attach: attach to the tasks and stop them"""
        before = {x["rank"] for x in self.shells.status(self.focus)}
        results = self.shells.attach(self.focus)
        for entry in results:
            if entry["state"] == "stopped" and entry["rank"] not in before:
                self.attached.add(entry["rank"])
        print_states(reduce(results))

    def do_detach(self, arg):
        """detach: detach from the tasks and resume them"""
        results = self.shells.detach(self.focus)
        for entry in results:
            self.attached.discard(entry["rank"])
        print_states(reduce(results))

    def do_continue(self, arg):
        """continue: continue the tasks"""
        results = self.shells.command(self.focus, "-exec-continue")
        print_states(reduce([brief(x) for x in results]))

    do_c = do_continue

    def do_interrupt(self, arg):
        """interrupt: stop the tasks (also Ctrl-C)"""
        results = self.shells.command(self.focus, "-exec-interrupt")
        print_states(reduce([brief(x) for x in results]))

    def do_thread(self, arg):
        """thread [NAME|ID|none]: show or select a thread by name or gdb id"""
        if arg:
            self.thread = None if arg == "none" else arg
            self.frame = None
        print(f"thread: {self.thread or 'current'}")

    def do_frame(self, arg):
        """frame [N]: show or select a stack frame of the selected thread"""
        if arg:
            self.frame = int(arg)
        print(f"frame: {self.frame or 0}")

    def do_stack(self, arg):
        """stack [PATTERNS]: print a backtrace of the selected thread, or of
        threads with names matching comma-separated glob patterns
        """
        if arg:
            args = argparse.Namespace(ranks=self.focus, threads=arg, timeout=0.0)
            results = thread_stacks(self.shells, args)
        else:
            results = self.command("-stack-list-frames")
            results = [stack_entry(entry) for entry in results]
        print_stacks(reduce_stacks(results))

    do_bt = do_stack

    def do_print(self, arg):
        """print EXPR: evaluate an expression in the selected thread and frame"""
        if not arg:
            raise ValueError("an expression is required")
        results = self.command("-data-evaluate-expression", mi_quote(arg))
        self.show_text(results, lambda x: x["result"]["value"])

    do_p = do_print

    def do_locals(self, arg):
        """locals: list local variables in the selected thread and frame"""
        results = self.command("-stack-list-variables", "--simple-values")
        self.show_text(
            results,
            lambda x: "\n".join(
                f"{v['name']} = {v.get('value', '...')}"
                for v in x["result"]["variables"]
            ),
        )

    def do_break(self, arg):
        """break LOCATION: set a breakpoint"""
        if not arg:
            raise ValueError("a location is required")
        results = self.shells.command(self.focus, f"-break-insert {arg}")
        self.show_text(results, lambda x: f"breakpoint {x['result']['bkpt']['number']}")

    def do_delete(self, arg):
        """delete [N...]: delete the given breakpoints, or all breakpoints"""
        results = self.shells.command(self.focus, f"-break-delete {arg}".strip())
        print_states(reduce([brief(x) for x in results]))

    def do_console(self, arg):
        """console COMMAND: run a gdb CLI command, e.g. 'info registers'"""
        if not arg:
            raise ValueError("a gdb command is required")
        results = self.command("-interpreter-exec", "console " + mi_quote(arg))
        self.show_text(results, lambda x: x.get("console", ""))

    def do_mi(self, arg):
        """mi COMMAND: run a gdb/MI command, e.g. '-thread-info'"""
        if not arg:
            raise ValueError("an MI command is required")
        print_results(reduce(self.shells.command(self.focus, arg)))

    def do_quit(self, arg):
        """quit: detach the tasks attached by this session, then exit"""
        return True

    do_q = do_quit

    def do_EOF(self, arg):
        if self.tty:
            print()
        return True


def parse_args():
    parser = FluxArgumentParser(
        prog="flux-pdb",
        usage="flux pdb [-h] JOBID | {status,stackdump} ...",
        description="With only JOBID, read debugger commands from stdin.",
    )
    subparsers = parser.add_subparsers(title="subcommands", dest="subcommand")
    subparsers.required = True

    def add_subcommand(name, func, help):
        sub = subparsers.add_parser(name, help=help, description=help)
        sub.add_argument(
            "-r",
            "--ranks",
            metavar="IDSET",
            default="all",
            help="target task ranks (default: all)",
        )
        sub.add_argument(
            "--reduce",
            action="store_true",
            help="combine ranks with identical results",
        )
        sub.add_argument("--json", action="store_true", help="print JSON")
        sub.add_argument("jobid", type=JobID, help="target job")
        sub.set_defaults(func=func)
        return sub

    add_subcommand("status", cmd_status, "list attached tasks")
    sub = add_subcommand(
        "stackdump",
        cmd_stackdump,
        "attach, print a backtrace of each task, then detach",
    )
    sub.add_argument(
        "-t",
        "--timeout",
        type=float,
        default=0.0,
        metavar="SECONDS",
        help="fail tasks that do not respond in time",
    )
    sub.add_argument(
        "-T",
        "--threads",
        metavar="PATTERNS",
        help="print the stacks of threads with names matching any of a "
        + "comma-separated list of glob patterns, e.g. '*' for all",
    )
    return parser.parse_args()


@flux.util.CLIMain(LOGGER)
def main():
    sys.stdout = open(sys.stdout.fileno(), "w", encoding="utf8")
    argv = sys.argv[1:]
    if len(argv) == 1 and argv[0][0] != "-" and argv[0] not in COMMANDS:
        shells = JobShells(flux.Flux(), JobID(argv[0]))
        Interactive(shells).run()
        return
    args = parse_args()
    shells = JobShells(flux.Flux(), args.jobid)
    args.func(shells, args)


if __name__ == "__main__":
    main()

# vi: ts=4 sw=4 expandtab
