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

"""flux thrip - debug the tasks of a job in parallel

A client of the RFC 55 job shell debug service, with the HPD Version 1
command interface.
"""

import argparse
import cmd
import errno
import json
import logging
import os
import re
import readline
import shlex
import sys
import threading

import flux
import flux.util
from flux.cli.argparse import FluxArgumentParser
from flux.debug.engine import Engine
from flux.debug.job import Launcher, find_executable, redirections, wait_for_start
from flux.debug.results import (
    brief,
    mi_quote,
    print_states,
    print_text,
    reduce,
    sort_key,
    state_line,
)
from flux.debug.sets import (
    EXEC_SET,
    SET_NAME,
    STATE_SETS,
    PTSet,
    in_spans,
    parse_ptlist,
    split_set,
    thread_groups,
)
from flux.debug.stacks import (
    Painter,
    label_stacks,
    merge_backtrace,
    print_stacks,
    print_tree,
    reduce_stacks,
    stack_tree,
)
from flux.idset import IDset
from flux.job import JobID, cancel, event_wait

LOGGER = logging.getLogger("flux-thrip")


def bkpt_list(entry):
    """Return the breakpoints in a -break-list result"""
    body = entry["result"]["BreakpointTable"]["body"]
    return [x.get("bkpt", x) for x in body]


# Commands that RFC 55 says a tool must not send, and the CLI forms
FORBIDDEN = (
    "-target-attach",
    "-target-detach",
    "-exec-run",
    "-gdb-exit",
    "attach",
    "detach",
    "run",
    "r",
    "start",
    "quit",
    "q",
    "kill",
    "k",
)


def check_gdb_command(text):
    """Raise ValueError if text is a command the job shell runs itself"""
    word = text.split(None, 1)[0]
    if word in FORBIDDEN:
        raise ValueError(f"{word} is run by the job shell; see detach and kill")


# Actionpoint kinds: the command that sets one, and its name in output
KINDS = {"break": "breakpoint", "watch": "watchpoint", "barrier": "barrier"}


class Actionpoint:
    """A breakpoint, watchpoint, or barrier set by the session.  Immutable:
    replace() returns a changed copy.
    """

    def __init__(self, number, kind, args, trigger, **kwargs):
        self.number = number
        self.kind = kind  # a key of KINDS
        self.args = args  # the arguments of the command that set it
        self.trigger = trigger  # the focus when it was set
        self.stop = kwargs.get("stop")  # stop set text, or None
        self.mi = kwargs.get("mi")  # the MI command that sets it
        self.key = kwargs.get("key")  # the result tuple of that command
        self.cond = kwargs.get("cond")  # a condition set after it
        self.gdb = kwargs.get("gdb", {})  # rank -> gdb breakpoint number
        self.where = kwargs.get("where", {})  # rank -> location text
        self.disabled = kwargs.get("disabled", frozenset())  # ranks

    @property
    def name(self):
        return KINDS[self.kind]

    def replace(self, **kwargs):
        args = dict(vars(self), **kwargs)
        return Actionpoint(
            args.pop("number"),
            args.pop("kind"),
            args.pop("args"),
            args.pop("trigger"),
            **args,
        )


def bkpt_location(bkpt):
    """Return the location of a breakpoint with func, file and line, or
    None
    """
    where = bkpt
    if "func" not in bkpt and bkpt.get("locations"):
        where = bkpt["locations"][0]
    if all(k in where for k in ("func", "file", "line")):
        return where
    return None


def bkpt_where(bkpt):
    """Return ' in FUNC () at FILE:LINE' for a breakpoint, as in the stop
    reasons of the job shell, or an empty string
    """
    where = bkpt_location(bkpt)
    if where:
        return f" in {where['func']} () at {where['file']}:{where['line']}"
    return ""


def bkpt_kind(bkpt, record):
    """Return the kind of a breakpoint, from its record if it has one"""
    if record:
        return record.kind
    return "watch" if "watchpoint" in bkpt.get("type", "") else "break"


def bkpt_text(bkpt, number, record=None):
    """Describe a breakpoint, numbered with its session-wide number, or with
    its gdb number if the session did not set it
    """
    kind = bkpt["type"]
    if record and record.kind == "barrier":
        kind = "barrier"
    line = f"{number}: {kind}"
    line += " enabled" if bkpt.get("enabled") == "y" else " disabled"
    where = bkpt_location(bkpt)
    if where:
        line += f" in {where['func']} at {where['file']}:{where['line']}"
    elif "watchpoint" in bkpt.get("type", "") and "what" in bkpt:
        line += f" of {bkpt['what']}"
    elif "original-location" in bkpt:
        line += f" at {bkpt['original-location']}"
    if "cond" in bkpt:
        line += f" if {bkpt['cond']}"
    if int(bkpt.get("ignore", "0")) > 0:
        line += f", ignore next {bkpt['ignore']} hits"
    line += f", hits {bkpt.get('times', '0')}"
    if record and record.stop:
        line += f", stop {record.stop}"
    return line


STOP_OPT = re.compile(r"(?:^|\s)-stop(?:\s+(\[[^\]]*\]|[^\s\[]+)|\s*$)")


def stop_arg(arg):
    """Remove '-stop SET' from arg, which must precede -if.  Return the rest
    of arg and SET, or None.
    """
    head, sep, cond = f" {arg} ".partition(" -if ")
    m = STOP_OPT.search(head)
    if not m:
        return arg, None
    stop = m.group(1)
    if not stop:
        raise ValueError("-stop requires a set")
    if stop.replace(" ", "") == "[]":
        raise ValueError("-stop [] is not supported, gdb stops all threads")
    head = head[: m.start()] + " " + head[m.end() :]
    return (head.strip() + sep + cond).strip(), stop


def break_args(arg):
    """Parse 'LOCATION [-count N] [-if CONDITION]'.  Return the arguments
    of -break-insert.  -if must come last, since CONDITION may contain
    spaces.  A breakpoint with -count N stops at the Nth hit and later.
    """
    cond = None
    if " -if " in f" {arg} ":
        arg, _, cond = f" {arg} ".partition(" -if ")
        cond = cond.strip()
        if not cond:
            raise ValueError("-if requires a condition")
    words = arg.split()
    count = None
    if "-count" in words:
        i = words.index("-count")
        try:
            count = int(words[i + 1])
        except (IndexError, ValueError):
            raise ValueError("-count requires a positive integer") from None
        if count < 1:
            raise ValueError("-count requires a positive integer")
        del words[i : i + 2]
    if len(words) != 1 or words[0].startswith("-"):
        raise ValueError("one location is required")
    opts = []
    if count and count > 1:
        opts.append(f"-i {count - 1}")
    if cond:
        opts.append(f"-c {mi_quote(cond)}")
    return " ".join(opts + [words[0]])


def watch_args(arg):
    """Parse 'EXPR [-read|-access] [-if CONDITION]'.  Return the
    -break-watch option ("", "-r", or "-a"), EXPR, and the condition or
    None.
    """
    cond = None
    if " -if " in f" {arg} ":
        arg, _, cond = f" {arg} ".partition(" -if ")
        cond = cond.strip()
        if not cond:
            raise ValueError("-if requires a condition")
    words = arg.split()
    opt = ""
    for name, flag in (("-read", "-r"), ("-access", "-a")):
        if name in words:
            if opt:
                raise ValueError("-read and -access cannot be combined")
            words.remove(name)
            opt = flag
    expr = " ".join(words)
    if not expr or expr.startswith("-"):
        raise ValueError("an expression is required")
    return opt, expr, cond


def bkpt_filter(arg, required=True):
    """Return a function that selects breakpoints given the arguments of
    actions, delete, enable, or disable.  The function is called with a
    breakpoint, its session-wide number, or None, and its kind.
    """
    if not arg:
        if required:
            raise ValueError("a breakpoint list, -all, or an option is required")
        return lambda x, n, k: True
    if arg == "-all":
        return lambda x, n, k: True
    for kind in KINDS:
        if arg == f"-{kind}":
            return lambda x, n, k, kind=kind: k == kind
    if arg == "-enabled":
        return lambda x, n, k: x.get("enabled") == "y"
    if arg == "-disabled":
        return lambda x, n, k: x.get("enabled") != "y"
    try:
        numbers = {int(x) for x in arg.replace(",", " ").split()}
    except ValueError:
        raise ValueError(f"invalid breakpoint list: {arg}") from None
    return lambda x, n, k: n in numbers


# Debugger state variables, as set by 'set': name -> (default, values),
# where values is a tuple of the permitted values, int for a positive
# integer, or str for any string
VARIABLES = {
    "MODE": ("MULTILEVEL", ("MULTILEVEL", "PROCESSES")),
    "START_MODEL": ("ALL", ("ALL",)),
    "STOP_MODEL": ("ALL", ("ALL",)),
    "PROMPT": ("thrip[$PTSET]> ", str),
    "MAX_PROMPT": ("40", int),
    "SOURCE_PATH": ("", str),
    "EXECUTABLE_PATH": ("./:$PATH", str),
    "EVENT_INTERRUPT": ("ON", ("ON", "OFF")),
    "VERBOSE": ("WARN", ("WARN", "ERR", "ALL")),
    "ERROR_CHECKS": ("NORMAL", ("NORMAL", "MIN", "MAX")),
    "MAX_HISTORY": ("20", int),
    "MAX_LEVELS": ("20", int),
    "MAX_LIST": ("20", int),
}


def unquote(text):
    """Remove one pair of matching quotes around text"""
    text = text.strip()
    if len(text) >= 2 and text[0] == text[-1] and text[0] in "\"'":
        return text[1:-1]
    return text


class Output:
    """Standard output, copied to log files.  While a quiet log is open,
    only error lines reach the terminal.
    """

    def __init__(self, stream):
        self.stream = stream
        self.logs = {}  # path -> [file, what, quiet], what: all|input|output
        self.partial = ""

    def write(self, text):
        for fp, what, _ in self.logs.values():
            if what in ("all", "output"):
                fp.write(text)
        if not any(x[2] for x in self.logs.values()):
            return self.stream.write(text)
        self.partial += text
        lines = self.partial.split("\n")
        self.partial = lines.pop()
        for line in lines:
            if line.startswith(("error:", "warning:")):
                self.stream.write(line + "\n")
        return len(text)

    def log_input(self, text):
        for fp, what, _ in self.logs.values():
            if what in ("all", "input"):
                fp.write(text + "\n")
                fp.flush()

    def flush(self):
        for fp, _, _ in self.logs.values():
            fp.flush()
        self.stream.flush()

    def __getattr__(self, name):
        return getattr(self.stream, name)


# print -format codes: the gdb format letter, and the Python format type of
# a field width w and digits d, or None if w and d do not apply
PRINT_FORMATS = {
    "f": (None, "f"),
    "e": (None, "e"),
    "d": ("d", "d"),
    "x": ("x", None),
    "o": ("o", None),
    "b": ("t", None),
    "u": ("u", "d"),
    "l": ("d", None),
    "c": ("c", None),
    "s": ("s", None),
}


def print_args(arg):
    """Parse 'EXPR [-name] [-index] [-format SPEC]'.  Return the
    expression, the options, and the format, as (code, width, digits)
    or None.
    """
    words = arg.split()
    opts = set()
    fmt = None
    while (
        words
        and words[-1] in ("-name", "-index")
        or (len(words) >= 2 and words[-2] == "-format")
    ):
        if words[-1] in ("-name", "-index"):
            opts.add(words.pop())
            continue
        spec = words.pop()
        words.pop()
        m = re.match(r"([fedxobulcs])(\d+)?(?:\.(\d+))?(?:E(\d+))?$", spec)
        if not m or m.group(1) not in PRINT_FORMATS:
            raise ValueError(f"invalid format: {spec}")
        fmt = (m.group(1), m.group(2), m.group(3))
    expr = " ".join(words)
    if not expr or expr.startswith("-"):
        raise ValueError("an expression is required")
    return expr, opts, fmt


def format_value(value, fmt):
    """Apply the width and digits of a -format SPEC to a scalar value"""
    code, width, digits = fmt
    kind = PRINT_FORMATS[code][1]
    if kind is None or not (width or digits or kind in "fe"):
        return value
    try:
        number = float(value) if kind in "fe" else int(value, 0)
    except ValueError:
        return value  # not a scalar
    spec = f"{'<' if kind in 'fe' else '>'}{width or ''}"
    if digits and kind in "fe":
        spec += f".{digits}"
    text = format(number, spec + kind)
    if width and len(text.strip()) > int(width):
        return format(number, kind)
    return text


def source_location(text):
    """Convert an HPD source location, e.g. '#file.c#42', 'file.c#func', or
    a gdb location, e.g. 'file.c:42', to a gdb location
    """
    text = text.strip()
    if text.startswith("#"):
        text = text[1:]
    parts = [x for x in text.split("#") if x]
    if len(parts) > 1:
        return ":".join(parts[-2:])
    return parts[0] if parts else text


SETS_HELP = """\
Commands apply to the focused tasks (see 'help focus').  Prefix a command
with a set to apply it to those tasks only, e.g. '[0:3] print x'.  A set
is 'all', task ranks and ranges, e.g. [0:3,5] or 0-3,5, or TASK.THREAD
items that select gdb threads, e.g. [1.2] or [*.1], or a name: a set
from 'defset', exec(NAME), the tasks running executable NAME, or stopped,
running, exited, held, or runnable, the attached tasks in that state.  A
set is evaluated when it is used, unless it begins with '!', e.g.
[!stopped].
"""


class Interactive(cmd.Cmd):
    """Read thrip commands from stdin and apply them to the focused tasks"""

    def __init__(self, timeout, color=False):
        super().__init__()
        self.paint = Painter(color)
        self.focus_text = "all"  # the focus, as a set, evaluated when used
        self.prefix = None  # the set prefix of the current command
        self.sets = {}  # user-defined set name -> (static, set text)
        self.execs = {}  # task rank -> path of its executable
        self.thread = None  # thread name or gdb thread id
        self.actionpoints = {}  # session-wide number -> Actionpoint
        self.detached_actionpoints = {}  # those whose tasks were detached
        self.next_bkpt = 1
        self.inputs = 0  # depth of nested 'input' commands
        self.alias_depth = 0  # depth of nested aliases
        self.user_aliases = {}  # name -> commands
        self.variables = {}  # debugger variables that differ from the default
        self.history = []  # recent command lines
        self.history_count = 0  # command lines ever recorded
        self.history_base = 0  # the number of history[0], less one
        self.held_output = []  # notices deferred by EVENT_INTERRUPT=OFF
        self.held_lock = threading.Lock()
        self.list_where = None  # (file, line) that list continues from
        self.list_count = 0  # the number of lines last listed
        self.frame = None
        self.timeout = timeout
        self.tty = sys.stdin.isatty()
        self.use_rawinput = self.tty
        self.blocking = False
        self._engine = None
        self.handle = None  # for jobs the session launches, in this thread
        self.launcher = None
        self.loaded = None  # (options, command) of the loaded program
        self.launched = None  # jobid of the job, if the session launched it
        self.label_io = False
        self.fresh = False  # the launched job has not been resumed
        self.loaded_redirect = []  # I/O redirection of the last run
        self.startup = None  # (command, words) from the command line
        self.update_prompt()

    @property
    def engine(self):
        if not self._engine:
            raise ValueError("no job, see 'attach JOBID' or 'load'")
        return self._engine

    def bind(self, jobid, launched=False):
        """Start an engine for jobid, which replaces the current engine"""
        engine = Engine(
            jobid,
            self.timeout,
            self.notify,
            translate=self.translate,
            observe=self.observe,
            output=self.program_output if launched else None,
        )
        engine.start()
        engine.ready.wait()
        if engine.error:
            raise engine.error
        self._engine = engine
        self.launched = jobid if launched else None
        self.execs = {}
        self.thread = None
        self.frame = None
        self.list_where = None

    def run(self):
        try:
            self.begin()
            while True:
                try:
                    self.cmdloop()
                    break
                except KeyboardInterrupt:
                    print()
                    if self._engine:
                        self.do_halt("")
        finally:
            self.release()

    def update_prompt(self):
        text = self.focus_text
        width = self.var_int("MAX_PROMPT")
        if len(text) > width:
            text = text[: max(width - 3, 0)] + "..."
        prompt = self.var("PROMPT").replace("$PTSET", text)
        self.prompt = prompt if self.tty else ""

    def begin(self):
        """Attach the job or load the program named on the command line, if
        any.  Errors are fatal.
        """
        verb, words = self.startup or (None, None)
        if verb == "attach":
            self.attach_job(words[0])
        elif verb:
            self.load_words(words)

    def preloop(self):
        """Run the commands of .hpdinit, then run the program if the command
        line asked
        """
        verb, _ = self.startup or (None, None)
        self.startup = None
        self.read_init()
        if verb == "run":
            self.onecmd("run")

    def postcmd(self, stop, line):
        """Print notices deferred while the command line was being typed"""
        with self.held_lock:
            lines, self.held_output = self.held_output, []
        if lines:
            print("\n".join(lines))
        return stop

    def notify(self, entry):
        """Report a target that stopped with a reason, exited, or failed,
        unless a command is waiting for it, and print output that gdb wrote
        while no command was pending
        """
        if "lines" in entry:
            if self.tty or self.blocking:
                self.interject(entry["lines"])
            return
        if "program" in entry:
            if self.tty and not self.blocking:
                self.interject(entry["program"].rstrip("\n").split("\n"))
            else:
                sys.stdout.write(entry["program"])
                sys.stdout.flush()
            return
        if not self.tty:
            return
        if "output" in entry:
            text = entry["output"]
            lines = [f"{entry['rank']}: {x}" for x in text.rstrip("\n").split("\n")]
            self.interject(lines)
            return
        if self.blocking:
            return
        state = entry["state"]
        if state not in ("exited", "failed") and "reason" not in entry:
            return
        self.interject([state_line({"ranks": entry["rank"], **entry})])

    def interject(self, lines):
        """Print lines above the prompt and any partly typed input, or hold
        them until the next prompt if EVENT_INTERRUPT is OFF
        """
        out = "".join(f"{x}\n" for x in lines)
        if not self.blocking and self.var("EVENT_INTERRUPT") == "OFF":
            with self.held_lock:
                self.held_output.extend(lines)
            return
        if self.blocking:
            sys.stdout.write(out)
        else:
            text = readline.get_line_buffer()
            sys.stdout.write(f"\r\033[K{out}{self.prompt}{text}")
        sys.stdout.flush()

    def release(self):
        """Cancel the job if the session launched it and its tasks are still
        attached, or else detach the tasks attached by this session
        """
        if not self._engine:
            return
        if self.live():
            self._engine.quiet = True
            self.cancel()
            self._engine.output_done.wait(self.timeout or 10)
        elif self.launched and self.ended():
            self._engine.output_done.wait(self.timeout or 10)
        else:
            owned = self.engine.owned()
            if owned:
                self.engine.call(self.engine.detach, str(IDset(owned)))
        self._engine.stop()
        self._engine = None

    def ended(self):
        """Return true if all tasks of the job exited while attached"""
        exited = self.engine.owned("all", ("exited",))
        return IDset(exited) == self.engine.all_tasks()

    def cancel(self):
        """Cancel the job that the session launched"""
        try:
            cancel(self.flux_handle(), self.launched, "canceled by flux thrip")
        except OSError:
            pass  # it is inactive

    def flux_handle(self):
        if not self.handle:
            self.handle = flux.Flux()
        return self.handle

    def program_output(self, event):
        """Report output and errors of a job that the session launched, as
        flux run does.  Called in the engine thread.
        """
        if event.name == "data":
            text = event.data
            if text and self.label_io:
                text = "".join(f"{event.rank}: {x}\n" for x in text.splitlines())
        elif event.name == "log":
            text = event.render() + "\n" if event.level <= 4 else None
        elif event.name == "exception":
            text = event.render() + "\n"
        else:
            text = None
        if text:
            self.notify({"program": text})

    def command(self, ranks, mi, combine=False):
        """Run mi on ranks.  Return the results combined, with ranks, if
        combine is true, otherwise one per rank.
        """
        return self.engine.sync(self.engine.command, ranks, mi, self.timeout, combine)

    aliases = {
        "cont": ("continue", "c"),
        "halt": ("interrupt",),
        "print": ("p",),
        "step": ("s",),
        "next": ("n",),
        "quit": ("exit", "q"),
        "where": ("backtrace", "bt", "stack"),
    }

    def do_help(self, arg):
        """help [COMMAND]: list commands, or describe one"""
        if not arg:
            print(SETS_HELP)
        super().do_help(arg)

    def get_names(self):
        """Hide aliases and EOF from help"""
        hidden = {"do_EOF"}
        for names in self.aliases.values():
            hidden.update(f"do_{x}" for x in names)
        return [x for x in super().get_names() if x not in hidden]

    def print_topics(self, header, cmds, cmdlen, maxcol):
        """List each command with its aliases"""
        cmds = [
            f"{x} ({', '.join(self.aliases[x])})" if x in self.aliases else x
            for x in cmds
        ]
        super().print_topics(header, cmds, cmdlen, maxcol)

    def emptyline(self):
        pass

    def default(self, line):
        print(f"unknown command: {line.split()[0]}.  Try 'help'.")

    def onecmd(self, line):
        line = line.strip()
        if line.startswith("#"):
            return False
        prefix = self.prefix
        try:
            if line.startswith("["):
                end = line.find("]")
                if end < 0:
                    raise ValueError("the set is missing ']'")
                text = line[: end + 1]
                line = line[end + 1 :].strip()
                if not line:
                    raise ValueError("a command is required after the set")
                self.check_target(text)
                self.prefix = text
            word, _, rest = line.partition(" ")
            if word and not word.startswith("!"):
                word = self.verb(word)
                if word in self.user_aliases:
                    return self.run_alias(word, rest.strip())
                line = f"{word} {rest}".strip()
            return super().onecmd(line)
        except (OSError, ValueError) as exc:
            print(f"error: {getattr(exc, 'strerror', None) or exc}")
        finally:
            self.prefix = prefix
        return False

    @property
    def target(self):
        """The target set of the current command: its prefix, or the focus,
        evaluated now, as a PTSet
        """
        target = self.parse_set(self.prefix or self.focus_text)
        if target.ranks is not None:
            target.ranks = target.ranks & self.engine.all_tasks()
            if target.empty():
                _, body = split_set(self.prefix or self.focus_text)
                if body in STATE_SETS:
                    raise ValueError(f"no tasks are {body}")
                raise ValueError("the set is empty")
        return target

    def check_target(self, text):
        """Raise ValueError if text is not a valid set, or names no task of
        the job, and warn about tasks that are not in the job
        """
        target = self.parse_set(text)
        if target.ranks is None or not self._engine:
            return
        extra = target.ranks - self.engine.all_tasks()
        if extra.count() == target.ranks.count():
            _, body = split_set(text)
            if body in STATE_SETS:
                raise ValueError(f"no tasks are {body}")
            if target.empty():
                raise ValueError("the set is empty")
            raise ValueError("the set has no tasks of the job")
        elif extra.count():
            print(f"warning: the job has no task {extra}")

    @property
    def focus(self):
        """The tasks of the target set, as an idset string or 'all'"""
        return self.target.ranks_str()

    def target_text(self):
        """The target set as typed, e.g. to record it with an actionpoint"""
        return split_set(self.prefix)[1] if self.prefix else self.focus_text

    def show_text(self, results, key):
        """Print the text under 'key' of each result, grouped by rank"""
        values = []
        for entry in results:
            out = {k: entry[k] for k in ("rank", "ranks", "thread") if k in entry}
            if "error" in entry:
                out["text"] = entry["error"]
            elif entry["class"] != "done":
                out["text"] = entry["result"].get("msg", "error")
            else:
                out["text"] = key(entry)
            values.append(out)
        for entry in reduce(values):
            label = entry["ranks"]
            if "thread" in entry:
                label = ",".join(f"{r}.{entry['thread']}" for r in IDset(label))
            text = entry["text"].rstrip("\n")
            if "\n" in text:
                print(f"{label}:")
                print_text(text)
            else:
                print(f"{label}: {text}")

    def resolve(self, ranks=None):
        """Map the threads of the target set, or the selected thread, to gdb
        thread ids on each of its tasks, or of ranks.  Return a list of
        (ranks, options) pairs.  A task with several target threads appears
        once for each.
        """
        target = self.target
        if ranks is None:
            ranks = target.ranks_str()
        threaded = target.has_threads()
        if not threaded and self.thread is None and self.frame is None:
            return [(ranks, "")]
        groups = {}
        for entry in self.command(ranks, "-thread-info"):
            if "error" in entry or entry["class"] != "done":
                continue
            rank = entry["rank"]
            result = entry["result"]
            tids = []
            spans = target.spans(rank) if threaded else None
            if spans is not None:
                tids = [
                    x["id"] for x in result["threads"] if in_spans(int(x["id"]), spans)
                ]
                missing = "no threads in the set"
            elif self.thread is None:
                tids = [result.get("current-thread-id")]
                missing = "no current thread"
            else:
                for thread in result["threads"]:
                    if self.thread in (thread["id"], thread.get("name")):
                        tids = [thread["id"]]
                        break
                missing = f"no thread {self.thread}"
            tids = [x for x in tids if x is not None]
            if not tids:
                print(f"{rank}: {missing}")
                continue
            for tid in tids:
                opts = f"--thread {tid}"
                if self.frame is not None:
                    opts += f" --frame {self.frame}"
                groups.setdefault(opts, []).append(rank)
        return [(str(IDset(ranks)), opts) for opts, ranks in groups.items()]

    def selected(self, mi, args=""):
        """Run 'mi OPTIONS args' on the focused tasks, where OPTIONS select
        the thread and frame.
        """
        results = []
        resolved = self.resolve()
        for ranks, opts in resolved:
            line = " ".join(x for x in (mi, opts, args) if x)
            out = self.command(ranks, line, combine=True)
            if self.target.has_threads():
                tid = opts.split()[1]
                for entry in out:
                    entry["thread"] = tid
            results.extend(out)
        return sorted(results, key=sort_key)

    def do_focus(self, arg):
        """focus [SET]: show or set the tasks that commands apply to, e.g.
        [0:3,5], 0-3, [1.2], or all.  A command prefixed with a set applies
        to those tasks only, e.g. [0:3] print x
        """
        if arg:
            text = self.set_text(arg)
            self.check_target(text)
            self.focus_text = text
            self.update_prompt()
        print(f"focus: {self.focus_text}")

    def set_text(self, text):
        """Normalize a set as typed.  A static set is evaluated now."""
        static, body = split_set(text)
        if static:
            return str(self.parse_set(text))
        return body

    def parse_set(self, text, seen=(), in_engine=False):
        """Evaluate a set, e.g. '[0:3,5]', '[!stopped]', 'all', or a set
        name, to a PTSet.  In the engine thread, an exec set is evaluated
        from the executables already known.
        """
        static, body = split_set(text)
        if body == "all":
            return PTSet()
        if body in STATE_SETS:
            return PTSet(IDset(self.members(body)))
        m = EXEC_SET.match(body)
        if m:
            return PTSet(IDset(self.exec_members(m.group(1), in_engine)))
        if body in self.sets:
            if body in seen:
                raise ValueError(f"set {body} refers to itself")
            return self.parse_set(self.sets[body], seen + (body,), in_engine)
        if SET_NAME.match(body):
            raise ValueError(f"no set named {body}, see 'viewset'")
        return parse_ptlist(body)

    def members(self, state):
        if state == "held":
            return self.engine.owned("all", ("stopped",), held=True)
        if state == "runnable":
            return self.engine.owned("all", ("stopped",), held=False)
        return self.engine.owned("all", (state,))

    def exec_members(self, name, in_engine=False):
        """Return the attached tasks running executable name, a path or
        its base name.  Unless in_engine, ask gdb about tasks whose
        executable is not yet known.
        """
        owned = self.engine.owned("all", ("stopped", "running"))
        unknown = [r for r in owned if r not in self.execs]
        if unknown and not in_engine:
            for entry in self.command(str(IDset(unknown)), "-list-thread-groups"):
                if "error" in entry or entry["class"] != "done":
                    continue
                groups = entry["result"].get("groups", [])
                if groups and "executable" in groups[0]:
                    self.execs[entry["rank"]] = groups[0]["executable"]
        return [
            r
            for r in owned
            if r in self.execs
            and name in (self.execs[r], os.path.basename(self.execs[r]))
        ]

    def do_defset(self, arg):
        """defset NAME SET: name a set, e.g. defset left [0:7].  The set is
        evaluated when it is used, or when it is defined if it begins with
        '!', e.g. defset first [!stopped]
        """
        words = arg.split(None, 1)
        if len(words) != 2:
            raise ValueError("a name and a set are required")
        name, text = words
        if not SET_NAME.match(name) or name in ("all", "exec") + STATE_SETS:
            raise ValueError(f"invalid set name: {name}")
        text = self.set_text(text)
        self.parse_set(text, (name,))
        if name in self.sets:
            print(f"warning: {name} was {self.sets[name]}")
        self.sets[name] = text
        print(f"{name}: {text}")

    def do_undefset(self, arg):
        """undefset NAME|-all: remove a set name"""
        if not arg:
            raise ValueError("a name or -all is required")
        if arg == "-all":
            self.sets.clear()
            return
        for name in arg.split():
            if name not in self.sets:
                raise ValueError(f"no set named {name}")
            del self.sets[name]

    def do_viewset(self, arg):
        """viewset [NAME]: show the members of named sets"""
        names = arg.split() or list(self.sets) + ["all"] + list(STATE_SETS)
        for name in names:
            if name not in self.sets and name not in ("all",) + STATE_SETS:
                raise ValueError(f"no set named {name}")
            members = self.parse_set(name)
            if members.ranks is None and not members.wild:
                text = self.focus_all()
            else:
                text = str(members) or "(empty)"
            if name in self.sets and self.sets[name] != text:
                text += f" (from {self.sets[name]})"
            print(f"{name}: {text}")

    def do_whichsets(self, arg):
        """whichsets [SET]: list the named sets that contain each task of SET,
        or of the focus
        """
        target = self.parse_set(arg) if arg else self.target
        ranks = IDset(self.focus_all() if target.ranks is None else target.ranks)
        names = {n: self.parse_set(n).ranks for n in list(self.sets) + list(STATE_SETS)}
        values = []
        for rank in ranks:
            member = [n for n, ids in names.items() if ids is None or rank in ids]
            values.append({"rank": rank, "text": " ".join(["all"] + member)})
        for entry in reduce(values):
            print(f"{entry['ranks']}: {entry['text']}")

    def focus_all(self):
        """Return the task ranks of the job as an idset string"""
        return str(self.engine.all_tasks())

    def do_status(self, arg):
        """status [-mpi]: list attached tasks.  -mpi lists each task with
        its host, pid, and executable.  Its MPI rank is its task rank.
        """
        if arg not in ("", "-mpi"):
            raise ValueError(f"unknown option: {arg}")
        results = self.engine.sync(self.engine.status, self.focus)
        if not arg:
            print_states(results)
            return
        owned = [x["rank"] for x in results if x["state"] in ("stopped", "running")]
        groups = {}
        if owned:
            for entry in self.command(str(IDset(owned)), "-list-thread-groups"):
                if "error" not in entry and entry["class"] == "done":
                    groups[entry["rank"]] = (entry["result"].get("groups") or [{}])[0]
        hosts = {}
        for shell in self.engine.shells:
            for rank in shell.tasks:
                hosts[rank] = shell.host
        print(f"{'TASK':>5} {'STATE':<16} {'HOST':<12} {'PID':>8}  EXECUTABLE")
        for entry in sorted(results, key=lambda x: x["rank"]):
            rank = entry["rank"]
            group = groups.get(rank, {})
            state = entry["state"] + ("/held" if "held" in entry else "")
            if group.get("executable"):
                self.execs[rank] = group["executable"]
            print(
                f"{rank:>5} {state:<16} {hosts.get(rank, ''):<12}"
                f" {group.get('pid', '-'):>8}  {group.get('executable', '-')}"
            )

    def do_attach(self, arg):
        """attach [JOBID]: attach to the tasks and stop them.  With JOBID,
        first make it the job of the session, waiting for its tasks to
        start.
        """
        if arg:
            self.attach_job(arg)
            return
        owned = set(self.engine.owned(self.focus))
        ranks = [r for r in self.target_ranks() if r not in owned]
        if not ranks:
            print("the tasks are attached")
            return
        print_states(self.engine.call(self.engine.attach, str(IDset(ranks))))
        if self.detached_actionpoints:
            self.actionpoints.update(self.detached_actionpoints)
            self.detached_actionpoints = {}
            self.replay()

    def attach_job(self, arg):
        """Make job arg the job of the session, and attach the tasks of the
        target set
        """
        try:
            jobid = JobID(arg)
        except (TypeError, ValueError, OSError):
            raise ValueError(f"invalid jobid: {arg}") from None
        self.check_replace()
        try:
            wait_for_start(self.flux_handle(), jobid, self.timeout)
        except FileNotFoundError:
            raise ValueError(f"job {arg} not found") from None
        except KeyboardInterrupt:
            if self.startup:
                raise
            print()
            return
        self.release()
        self.bind(jobid)
        self.check_target(self.prefix or self.focus_text)
        self.do_attach("")

    def target_ranks(self):
        """Return the task ranks of the target set as a list"""
        ranks = self.target.ranks
        return list(self.engine.all_tasks() if ranks is None else ranks)

    def do_detach(self, arg):
        """detach: detach from the tasks and resume them"""
        print_states(self.engine.call(self.engine.detach, self.focus))
        if self.launched:
            self.fresh = False
        for number, record in list(self.actionpoints.items()):
            gdb = {r: n for r, n in record.gdb.items() if r in self.engine.owned()}
            self.actionpoints[number] = record.replace(gdb=gdb)
            if not gdb:
                self.detached_actionpoints[number] = record

    def resume(self, mi="-exec-continue", thread=False):
        """Resume the stopped tasks with mi, in the selected thread and
        frame if thread is true.  Return the results of tasks that could not
        be resumed, and the ranks that were.
        """
        ranks = self.engine.owned(self.focus, ("stopped",), held=False)
        if not ranks:
            if self.engine.owned(self.focus, ("stopped",), held=True):
                raise ValueError("the stopped tasks are held at a barrier")
            return [], []
        groups = [(str(IDset(ranks)), "")]
        if thread:
            groups = self.resolve(str(IDset(ranks)))
        results = []
        for sel, opts in groups:
            if mi.startswith("-interpreter-exec "):
                line = mi.replace(" console ", f" {opts} console ", 1)
            else:
                line = " ".join(x for x in (mi, opts) if x)
            results.extend(
                self.engine.call(
                    self.engine.resume,
                    sel,
                    line,
                    self.timeout,
                )
            )
        results = [brief(x) for x in results]
        resumed = [x["rank"] for x in results if x["state"] == "running"]
        failed = [x for x in results if x["state"] != "running"]
        if resumed:
            self.fresh = False
        return failed, resumed

    def block(self, ranks, any_rank=False, busy=("running",)):
        """Wait for tasks to leave the states in busy, by default to stop,
        then print their state
        """
        self.blocking = True
        try:
            print_states(self.engine.wait(ranks, any_rank, busy))
        except KeyboardInterrupt:
            print()
            return False
        finally:
            self.blocking = False
        return True

    def waitany(self, arg):
        if arg not in ("", "-waitany"):
            raise ValueError(f"unknown option: {arg}")
        return arg == "-waitany"

    def do_go(self, arg):
        """go: resume the tasks"""
        failed, resumed = self.resume()
        if not failed and not resumed:
            print("no tasks are stopped")
            return
        print_states(failed + [{"rank": r, "state": "running"} for r in resumed])

    def do_cont(self, arg):
        """cont [-waitany]: resume the tasks, then wait until all (or any)
        of them stop
        """
        any_rank = self.waitany(arg)
        failed, resumed = self.resume()
        if not failed and not resumed:
            print("no tasks are stopped")
            return
        print_states(failed)
        if resumed and not self.block(resumed, any_rank):
            self.do_halt("")

    steps = {
        "": "-exec-step",
        "-over": "-exec-next",
        "-finish": "-exec-finish",
    }

    def do_step(self, arg):
        """step [N] [-over|-finish]: step the selected thread of the tasks N
        source lines (default 1), into calls (default), over them (-over),
        or until the selected frame returns (-finish), then wait until they
        stop
        """
        words = arg.split()
        count = 1
        if words and words[0].isdigit():
            count = int(words.pop(0))
            if count < 1:
                raise ValueError("the count must be positive")
        arg = " ".join(words)
        if arg not in self.steps:
            raise ValueError(f"unknown option: {arg}")
        if count > 1 and arg == "-finish":
            raise ValueError("-finish does not take a count")
        mi = self.steps[arg]
        if count > 1:
            verb = "next" if arg == "-over" else "step"
            mi = f"-interpreter-exec console {mi_quote(f'{verb} {count}')}"
        if arg == "-finish" or self.frame is None:
            frame = self.frame
        else:
            frame = None  # a step starts in the innermost frame
        saved = self.frame
        self.frame = frame
        try:
            failed, resumed = self.resume(mi, thread=True)
        finally:
            self.frame = saved
        if not failed and not resumed:
            print("no tasks are stopped")
            return
        print_states(failed)
        self.frame = None
        if resumed and not self.block(resumed):
            self.do_halt("")

    def do_next(self, arg):
        """next: step over calls, like step -over"""
        self.do_step(f"-over {arg}".strip())

    def do_finish(self, arg):
        """finish: run until the selected frame returns, like step -finish"""
        self.do_step(f"-finish {arg}".strip())

    do_s = do_step
    do_n = do_next

    def do_wait(self, arg):
        """wait [-waitany]: wait until all (or any) of the tasks stop"""
        any_rank = self.waitany(arg)
        running = self.engine.owned(self.focus, ("running",))
        if not running:
            print("no tasks are running")
            return
        self.block(running, any_rank)

    def do_halt(self, arg):
        """halt: stop the tasks and wait until they stop (also Ctrl-C)"""
        running = self.engine.owned(self.focus, ("running",))
        if not running:
            print("no tasks are running")
            return
        results = [
            brief(x) for x in self.command(str(IDset(running)), "-exec-interrupt")
        ]
        print_states([x for x in results if "error" in x])
        self.block([x["rank"] for x in results if "error" not in x])

    do_continue = do_c = do_cont
    do_interrupt = do_halt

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

    def move(self, arg, sign):
        levels = int(arg) if arg else 1
        frame = (self.frame or 0) + sign * levels
        if frame < 0:
            raise ValueError("already at the innermost frame")
        self.frame = frame
        print(f"frame: {self.frame}")

    def do_up(self, arg):
        """up [N]: select the frame N levels up the stack (default 1)"""
        self.move(arg, 1)

    def do_down(self, arg):
        """down [N]: select the frame N levels down the stack (default 1)"""
        self.move(arg, -1)

    def do_where(self, arg):
        """where [N|-all] [-threads LIST] [-tree]: print the innermost N
        (default 20) frames of the stack of the selected thread, or of every
        thread, or of the threads in a comma-separated LIST of gdb thread ids
        and name patterns.  With -tree, merge all frames into a call tree.
        """
        words = arg.split()
        levels = self.var_int("MAX_LEVELS")
        threads = self.thread
        target = self.target
        tree = False
        args = False
        while words:
            word = words.pop(0)
            if word == "-all":
                levels = None
            elif word == "-tree":
                tree = True
            elif word == "-args":
                args = True
            elif word == "-threads" and words:
                threads = words.pop(0)
            elif word.isdigit() and int(word) > 0:
                levels = int(word)
            else:
                raise ValueError(f"unexpected argument: {word}")
        if args:
            if tree or threads != self.thread:
                raise ValueError("-args cannot be combined with -tree or -threads")
            self.where_args(levels)
            return
        groups = [(self.focus, threads)]
        if target.has_threads() and threads == self.thread:
            ranks = target.ranks or self.engine.all_tasks()
            groups = thread_groups(target, ranks)
        result = {"stacks": []}
        for ranks, sel in groups:
            merge_backtrace(
                result,
                self.engine.sync(self.engine.backtrace, ranks, sel, self.timeout),
            )
        if not any("stack" in x for x in result["stacks"]) and threads:
            if not any("error" in x for x in result["stacks"]):
                print(f"no threads match {threads}")
                return
        entries = reduce_stacks(label_stacks(result))
        if tree:
            print_tree(stack_tree(entries), self.paint)
        else:
            print_stacks(entries, self.paint, levels)

    do_backtrace = do_bt = do_stack = do_where

    def where_args(self, levels):
        """Print the stack of the selected thread of each task, or of the
        threads of the set, with the arguments of each frame
        """
        frames = "" if levels is None else f" 0 {levels - 1}"
        stacks = {}
        for ranks, opts in self.resolve():
            tid = opts.split()[1] if opts else None
            sel = f"--thread {tid} " if tid else ""
            out = self.command(ranks, f"-stack-list-frames {sel}{frames}".strip())
            argv = self.command(
                ranks,
                f"-stack-list-arguments {sel}--simple-values{frames}".strip(),
            )
            argmap = {x["rank"]: x for x in argv}
            for entry in out:
                key = (entry["rank"], tid)
                if "error" in entry or entry["class"] != "done":
                    stacks[key] = {"error": brief(entry).get("error", "error")}
                    continue
                args = argmap.get(entry["rank"], {}).get("result", {})
                args = {
                    x["frame"]["level"]: x["frame"].get("args", [])
                    for x in args.get("stack-args", [])
                }
                stack = []
                for x in entry["result"]["stack"]:
                    frame = dict(x["frame"])
                    names = [
                        f"{a['name']}={a.get('value', '...')}"
                        for a in args.get(frame["level"], [])
                    ]
                    frame["func"] = f"{frame.get('func', '??')} ({', '.join(names)})"
                    stack.append(
                        {
                            k: frame[k]
                            for k in ("level", "func", "file", "line", "from")
                            if k in frame
                        }
                    )
                stacks[key] = {"stack": stack}
        entries = []
        for (rank, tid), value in sorted(
            stacks.items(), key=lambda x: (x[0][0], x[0][1] or "")
        ):
            entry = {"ranks": str(rank), **value}
            if tid:
                entry["threads"] = tid
            entries.append(entry)
        print_stacks(reduce_stacks(entries), self.paint)

    def do_print(self, arg):
        """print EXPR [-name] [-index] [-format SPEC]: evaluate an expression
        in the selected thread and frame.  -name prints the expression,
        -index the index of each array element, and -format sets the format
        of the value, one of f, e, d, x, o, b, u, l, c, or s, with an
        optional field width and digits, e.g. x, d8, or f7.2
        """
        if not arg:
            raise ValueError("an expression is required")
        expr, opts, fmt = print_args(arg)
        if not opts and not fmt:
            results = self.selected("-data-evaluate-expression", mi_quote(expr))
            self.show_text(results, lambda x: x["result"]["value"])
            return
        cmd = "output"
        if fmt and PRINT_FORMATS[fmt[0]][0]:
            cmd += f"/{PRINT_FORMATS[fmt[0]][0]}"
        cmd += f" {expr}"
        if "-index" in opts:
            cmd = f"with print array-indexes on -- {cmd}"
        results = self.selected("-interpreter-exec", f"console {mi_quote(cmd)}")

        def value(entry):
            text = entry.get("output", "")
            if fmt:
                text = format_value(text, fmt)
            return f"{expr} = {text}" if "-name" in opts else text

        self.show_text(results, value)

    do_p = do_print

    def do_locals(self, arg):
        """locals: list local variables in the selected thread and frame"""
        results = self.selected("-stack-list-variables", "--simple-values")
        self.show_text(
            results,
            lambda x: "\n".join(
                f"{v['name']} = {v.get('value', '...')}"
                for v in x["result"]["variables"]
            ),
        )

    def arbitrate(self, what):
        """Return the lowest attached, stopped task of the target set, the
        one whose location a command uses when the tasks may differ
        """
        stopped = self.engine.owned(self.focus, ("stopped",))
        if not stopped:
            raise ValueError(f"{what} requires a stopped task")
        return stopped[0]

    def console(self, rank, line, opts=""):
        """Run a gdb CLI command on rank.  Return its output, or raise
        ValueError with gdb's error message.
        """
        mi = " ".join(x for x in ("-interpreter-exec", opts, "console") if x)
        entry = self.command(str(rank), f"{mi} {mi_quote(line)}")[0]
        if "error" in entry:
            raise ValueError(f"{rank}: {entry['error']}")
        if entry["class"] != "done":
            raise ValueError(entry["result"].get("msg", "error"))
        return entry.get("output", "")

    def frame_line(self, rank):
        """Return (file, line) of the selected thread and frame of rank"""
        opts = ""
        for _, sel in self.resolve(str(rank)):
            opts = sel
        entry = self.command(str(rank), f"-stack-info-frame {opts}".strip())[0]
        if "error" in entry:
            raise ValueError(f"{rank}: {entry['error']}")
        if entry["class"] != "done":
            raise ValueError(entry["result"].get("msg", "error"))
        frame = entry["result"]["frame"]
        if "fullname" not in frame or "line" not in frame:
            raise ValueError(f"{rank}: no source for {frame.get('func', '??')}")
        return frame["fullname"], int(frame["line"])

    def locate(self, rank, loc):
        """Return (file, line) where gdb location loc begins in rank: the
        line that declares a function, or a FILE:LINE
        """
        if ":" not in loc:
            mi = f"-symbol-info-functions --name {mi_quote('^' + re.escape(loc) + '$')}"
            entry = self.command(str(rank), mi)[0]
            if "error" not in entry and entry["class"] == "done":
                for group in entry["result"]["symbols"].get("debug", []):
                    for sym in group["symbols"]:
                        if sym["name"] == loc:
                            return group["fullname"], int(sym["line"])
        text = self.console(rank, f"info line {loc}")
        m = re.search(r'Line (\d+) of "([^"]+)"', text)
        if not m:
            raise ValueError(f"no source line for {loc}")
        return m.group(2), int(m.group(1))

    def do_list(self, arg):
        """list [LOCATION|$EXEC] [-length [-]N]: list source lines of the
        lowest stopped task: the lines after the last listed (default), or
        around LOCATION, e.g. 42, file.c:42, #file.c#42, or func, or around
        the selected frame ($EXEC).  A negative length lists the lines
        before.  The default length is MAX_LIST.
        """
        words = arg.split()
        length = None
        if "-length" in words:
            i = words.index("-length")
            try:
                length = int(words[i + 1])
            except (IndexError, ValueError):
                raise ValueError("-length requires a number") from None
            if length == 0:
                raise ValueError("-length requires a nonzero number")
            del words[i : i + 2]
        if len(words) > 1:
            raise ValueError("one location is allowed")
        rank = self.arbitrate("list")
        count = abs(length) if length else self.var_int("MAX_LIST")
        back = length is not None and length < 0
        loc = words[0] if words else None
        if loc is None and self.list_where:
            path, first = self.list_where
            if back:  # list the lines before those last listed
                first -= self.list_count + count
        else:
            if loc in (None, "$EXEC"):
                path, line = self.frame_line(rank)
            else:
                gdb_loc = source_location(loc)
                if gdb_loc.isdigit():
                    path = self.list_where[0] if self.list_where else None
                    path = path or self.frame_line(rank)[0]
                    line = int(gdb_loc)
                else:
                    path, line = self.locate(rank, gdb_loc)
                    if ":" not in gdb_loc:  # a function: list from its start
                        line += count // 2
            first = line - count + 1 if back else line - count // 2
        first = max(first, 1)
        last = first + count - 1
        try:
            text = self.console(rank, f"list {path}:{first},{path}:{last}")
        except ValueError as exc:
            if "out of range" not in str(exc):
                raise
            text = ""
        if self.target.ranks is None or self.target.ranks.count() > 1:
            print(f"{rank}: {os.path.basename(path)}")
        print(text.rstrip("\n") if text else "(no lines)")
        self.list_where = (path, last + 1)
        self.list_count = count

    def do_what(self, arg):
        """what NAME [-all]: show what a program name refers to in the
        selected thread and frame: its type and where it is.  With -all,
        list the variables and functions of that name in every scope.
        """
        words = arg.split()
        show_all = "-all" in words
        words = [x for x in words if x != "-all"]
        if len(words) != 1:
            raise ValueError("a name is required")
        name = words[0]
        values = []
        for ranks, opts in self.resolve():
            for rank in IDset(ranks):
                try:
                    text = self.console(rank, f"whatis {name}", opts).strip()
                    where = self.console(rank, f"info address {name}", opts)
                    text += "\n" + " ".join(where.split())
                    if show_all:
                        for kind in ("variables", "functions"):
                            out = self.console(rank, f"info {kind} -q ^{name}$")
                            text += "\n" + out.strip()
                except ValueError as exc:
                    text = str(exc)
                values.append({"rank": rank, "text": text})
        for entry in reduce(values):
            print(f"{entry['ranks']}:")
            print_text(entry["text"])

    def do_assign(self, arg):
        """assign TARGET VALUE [-force]: set a scalar variable, e.g.
        assign x 3.  Unless -force is given, the tasks must agree on what
        TARGET refers to.
        """
        words = arg.split()
        force = "-force" in words
        words = [x for x in words if x != "-force"]
        if len(words) < 2:
            raise ValueError("a target and a value are required")
        target, value = words[0], " ".join(words[1:])
        checks = self.var("ERROR_CHECKS")
        results = self.selected("-var-create", f"- * {mi_quote(target)}")
        for entry in results:
            if "error" not in entry and entry["class"] == "done":
                self.command(
                    entry.get("ranks", str(entry.get("rank"))),
                    f"-var-delete {entry['result']['name']}",
                )
        bad = [x for x in results if "error" in x or x["class"] != "done"]
        if bad:
            for entry in bad:
                if "error" not in entry:
                    entry["result"] = {"msg": f"{target} is not a variable"}
            self.show_text(bad, lambda x: "")
            return
        if any(x["result"]["numchild"] != "0" for x in results):
            raise ValueError(f"{target} is not a scalar")
        if not force and checks != "MIN":
            kinds = {x["result"]["type"] for x in results}
            if len(kinds) > 1:
                types = ", ".join(sorted(kinds))
                raise ValueError(f"{target} has different types ({types}), see -force")
        results = self.selected(
            "-data-evaluate-expression", mi_quote(f"{target} = {value}")
        )
        self.show_text(results, lambda x: x["result"]["value"])

    def do_break(self, arg):
        """break LOCATION [-count N] [-stop SET] [-if CONDITION]: set a
        breakpoint that stops at the Nth hit (default 1) where CONDITION is
        true, and then halts the tasks of SET too
        """
        if not arg:
            raise ValueError("a location is required")
        rest, stop = stop_arg(arg)
        mi = f"-break-insert {break_args(rest)}"
        self.insert("break", arg, mi, "bkpt", stop=stop)

    def do_barrier(self, arg):
        """barrier LOCATION [-stop SET]: hold each task that reaches
        LOCATION until all of the tasks have, then report it and halt the
        tasks of SET too
        """
        rest, stop = stop_arg(arg)
        words = rest.split()
        if len(words) != 1 or words[0].startswith("-"):
            raise ValueError("one location is required")
        for record in self.actionpoints.values():
            if record.kind == "barrier" and record.args.split()[0] == words[0]:
                raise ValueError(f"barrier {record.number} is at {words[0]}")
        self.insert("barrier", arg, f"-break-insert {words[0]}", "bkpt", stop=stop)

    def insert(self, kind, args, mi, key, stop=None, cond=None):
        """Set an actionpoint with mi on the focused tasks, and give it the
        next session-wide number.  key names the result tuple of mi.
        """
        if stop is not None:
            self.check_set(stop)
        number = self.next_bkpt
        self.next_bkpt += 1
        record = Actionpoint(
            number,
            kind,
            args,
            self.target_text(),
            stop=stop,
            mi=mi,
            key=key,
            cond=cond,
        )
        record, results = self.place(record)
        if record.gdb:
            self.actionpoints[number] = record
        self.show_text(results, lambda x: f"{record.name} {number}")
        if cond and record.gdb:
            self.condition(record, cond)

    def place(self, record):
        """Run the MI command of an actionpoint on the target set.  Return
        the actionpoint with the gdb breakpoints it set, and the results.
        """
        results = self.command(self.focus, record.mi)
        done = [x for x in results if "error" not in x and x["class"] == "done"]
        key = record.key
        record = record.replace(
            gdb={x["rank"]: x["result"][key]["number"] for x in done},
            where={x["rank"]: bkpt_where(x["result"][key]) for x in done},
            disabled=frozenset(),
        )
        return record, results

    def replay(self):
        """Set the actionpoints of the session on a new job, each on its
        trigger set
        """
        prefix = self.prefix
        for number, record in sorted(self.actionpoints.items()):
            disabled = set(record.gdb) <= record.disabled
            self.prefix = f"[{record.trigger}]"
            try:
                record, results = self.place(record)
            except ValueError as exc:
                print(f"warning: {record.name} {number} was not set: {exc}")
                del self.actionpoints[number]
                continue
            finally:
                self.prefix = prefix
            self.show_text(results, lambda x, r=record: f"{r.name} {r.number}")
            if not record.gdb:
                del self.actionpoints[number]
                continue
            self.actionpoints[number] = record
            if record.cond:
                self.condition(record, record.cond)
            if disabled:
                for gdb, ranks in self.gdb_groups(record).items():
                    self.command(ranks, f"-break-disable {gdb}")
                self.actionpoints[number] = record.replace(
                    disabled=frozenset(record.gdb)
                )

    def check_set(self, text):
        """Raise ValueError if text is not a valid set.  A state set may be
        empty now, since it is evaluated when it is used.
        """
        self.parse_set(text)

    def do_watch(self, arg):
        """watch EXPR [-read|-access] [-stop SET] [-if CONDITION]: stop the
        tasks when EXPR is written (default), read, or either, where
        CONDITION is true, and then halt the tasks of SET too
        """
        rest, stop = stop_arg(arg)
        opt, expr, cond = watch_args(rest)
        key = {"": "wpt", "-r": "hw-rwpt", "-a": "hw-awpt"}[opt]
        mi = " ".join(x for x in ("-break-watch", opt, expr) if x)
        self.insert("watch", arg, mi, key, stop=stop, cond=cond)

    def gdb_groups(self, record):
        """Return {gdb breakpoint number: ranks} of an actionpoint"""
        groups = {}
        for rank, gdb in record.gdb.items():
            groups.setdefault(gdb, []).append(rank)
        return {gdb: str(IDset(ranks)) for gdb, ranks in groups.items()}

    def condition(self, record, cond):
        """Set the condition of an actionpoint"""
        for gdb, ranks in self.gdb_groups(record).items():
            results = self.command(ranks, f"-break-condition {gdb} {cond}")
            failed = [brief(x) for x in results if "error" in x or x["class"] != "done"]
            print_states(failed)

    def translate(self, entry):
        """Rename gdb breakpoint N in a stop reason to the session-wide
        number of that actionpoint, or 'gdb N' if the session did not set
        it.  Called in the engine thread.
        """
        reason = entry.get("reason")
        if not reason:
            return entry
        m = re.match(r"(breakpoint|watchpoint) (\d+)( |$)", reason)
        if not m:
            return entry
        record = self.record(entry["rank"], m.group(2))
        if record:
            name = f"{record.name} {record.number}"
        else:
            name = f"{m.group(1)} gdb {m.group(2)}"
        return {**entry, "reason": name + reason[m.end(2) :]}

    def record(self, rank, gdb):
        """Return the actionpoint of gdb breakpoint 'gdb' of rank, or None
        if the session did not set it
        """
        for record in list(self.actionpoints.values()):  # may be changing
            if record.gdb.get(rank) == gdb:
                return record
        return None

    def observe(self, entry):
        """Act on a state change of a task, in the engine thread with the
        engine lock held: hold a task that reached a barrier, release the
        tasks of a barrier that is satisfied, and halt the stop set of an
        actionpoint.  Return None to report the change as usual, or the
        lines to report instead.
        """
        rank = entry["rank"]
        if entry["state"] != "stopped":
            lines = []
            for record in list(self.actionpoints.values()):
                if record.kind == "barrier" and rank in record.gdb:
                    lines.extend(self.satisfy(record))
            return lines or None
        m = re.match(r"(\w+) (\d+)( |$)", entry.get("reason", ""))
        if not m or m.group(1) not in KINDS.values():
            return None
        record = self.actionpoints.get(int(m.group(2)))
        if not record:
            return None
        if record.kind != "barrier":
            barrier = self.barrier_at(rank, entry["reason"][m.end(2) :])
            if barrier is None:
                self.halt_stop_set(record, rank)
                return None
            record = barrier
        self.engine.hold(rank, record.number)
        return self.satisfy(record)

    def barrier_at(self, rank, where):
        """Return the enabled barrier of rank at where, or None"""
        for record in list(self.actionpoints.values()):
            if (
                record.kind == "barrier"
                and where
                and record.where.get(rank) == where
                and rank not in record.disabled
            ):
                return record
        return None

    def satisfy(self, record):
        """Release the tasks held at barrier record if every member that is
        still attached is held.  Return the lines that report it.
        """
        held = self.engine.held(record.number)
        if not held:
            return []
        attached = set(self.engine.owned("all", ("stopped", "running")))
        members = {r for r in record.gdb if r in attached}
        if not members <= set(held):
            return []
        self.engine.release(record.number)
        self.halt_stop_set(record, None)
        lines = [f"barrier {record.number} satisfied"]
        status = self.engine.status(str(IDset(held)))
        return lines + [state_line(x) for x in reduce(status)]

    def halt_stop_set(self, record, rank):
        """Interrupt the running tasks in the stop set of record, other than
        rank, which triggered it
        """
        if record.stop is None:
            return
        try:
            stop = self.parse_set(record.stop, in_engine=True).ranks_str()
        except ValueError:
            return  # e.g. a set name that was undefined
        ranks = [r for r in self.engine.owned(stop, ("running",)) if r != rank]
        if ranks:
            self.engine.interrupt(str(IDset(ranks)))

    def breakpoints(self, arg, required=True):
        """Return a list of (rank, [(number, breakpoint, record)]) selected
        by arg, where number is the breakpoint's session-wide number, or
        None, and record is its actionpoint, or None
        """
        select = bkpt_filter(arg, required)
        out = []
        for entry in self.command(self.focus, "-break-list"):
            if "error" in entry or entry["class"] != "done":
                print_states([brief(entry)])
                continue
            rank = entry["rank"]
            selected = []
            for bkpt in bkpt_list(entry):
                record = self.record(rank, bkpt["number"])
                number = record.number if record else None
                if select(bkpt, number, bkpt_kind(bkpt, record)):
                    selected.append((number, bkpt, record))
            out.append((rank, selected))
        return out

    def apply(self, mi, arg):
        """Run 'mi NUMBERS' on each task, with the breakpoints selected by
        arg, and return the selected (rank, [(number, breakpoint, record)])
        """
        groups = {}
        selected = self.breakpoints(arg)
        for rank, bkpts in selected:
            numbers = " ".join(x["number"] for _, x, _ in bkpts)
            if numbers:
                groups.setdefault(numbers, []).append(rank)
        if not groups:
            print("no matching breakpoints")
            return []
        results = []
        for numbers, ranks in groups.items():
            results.extend(self.command(str(IDset(ranks)), f"{mi} {numbers}"))
        print_states([brief(x) for x in results])
        return selected

    def records(self, selected):
        """Return {number: ranks} of the actionpoints in selected"""
        out = {}
        for rank, bkpts in selected:
            for number, _, record in bkpts:
                if record:
                    out.setdefault(number, set()).add(rank)
        return out

    def unhold(self, number, ranks):
        """Release the tasks in ranks held at barrier number"""
        released = self.engine.release(number, ranks)
        if released:
            print(f"{IDset(released)}: released from barrier {number}")

    def do_actions(self, arg):
        """actions [LIST|-enabled|-disabled|-break|-watch|-barrier]: list
        breakpoints, watchpoints, and barriers
        """
        values = [
            {
                "rank": rank,
                "text": "\n".join(
                    bkpt_text(x, n if n is not None else f"gdb {x['number']}", r)
                    for n, x, r in bkpts
                ),
            }
            for rank, bkpts in self.breakpoints(arg, required=False)
            if bkpts
        ]
        for entry in reduce(values):
            print(f"{entry['ranks']}:")
            print_text(entry["text"])

    def do_delete(self, arg):
        """delete LIST|-all|-enabled|-disabled|-break|-watch|-barrier:
        delete breakpoints, watchpoints, and barriers, and release the tasks
        held at the barriers
        """
        for number, ranks in self.records(self.apply("-break-delete", arg)).items():
            record = self.actionpoints.get(number)
            if record is None:
                continue
            gdb = {r: n for r, n in record.gdb.items() if r not in ranks}
            if gdb:
                self.actionpoints[number] = record.replace(gdb=gdb)
            else:
                self.actionpoints.pop(number, None)
            if record.kind == "barrier":
                self.unhold(number, ranks)

    def do_disable(self, arg):
        """disable LIST|-all|-break|-watch|-barrier: disable actionpoints, and
        release the tasks held at the barriers
        """
        for number, ranks in self.records(self.apply("-break-disable", arg)).items():
            record = self.actionpoints.get(number)
            if record is None:
                continue
            disabled = record.disabled | frozenset(ranks)
            self.actionpoints[number] = record.replace(disabled=disabled)
            if record.kind == "barrier":
                self.unhold(number, ranks)

    def do_enable(self, arg):
        """enable LIST|-all|-break|-watch|-barrier: enable actionpoints"""
        for number, ranks in self.records(self.apply("-break-enable", arg)).items():
            record = self.actionpoints.get(number)
            if record is None:
                continue
            disabled = record.disabled - frozenset(ranks)
            self.actionpoints[number] = record.replace(disabled=disabled)

    def do_export(self, arg):
        """export FILE [LIST|-enabled|-disabled|-break|-watch|-barrier]: write
        the commands that set the actionpoints to FILE, for 'input'
        """
        words = arg.split(None, 1)
        if not words:
            raise ValueError("a file is required")
        path = words[0]
        select = bkpt_filter(words[1] if len(words) > 1 else "", required=False)
        lines = []
        for number, record in sorted(self.actionpoints.items()):
            enabled = "n" if set(record.gdb) <= record.disabled else "y"
            if select({"enabled": enabled}, number, record.kind):
                trigger = record.trigger
                lines.append(f"[{trigger}] {record.kind} {record.args}\n")
        with open(path, "w", encoding="utf-8") as fp:
            fp.writelines(lines)
        print(f"{path}: {len(lines)} actionpoints")

    def do_input(self, arg):
        """input FILE: run the commands in FILE"""
        if not arg:
            raise ValueError("a file is required")
        if self.inputs >= 8:
            raise ValueError("input is nested too deeply")
        with open(arg, encoding="utf-8") as fp:
            lines = fp.read().replace("\\\n", " ").splitlines()
        self.inputs += 1
        try:
            for line in lines:
                if self.onecmd(line.strip()):
                    return True
        finally:
            self.inputs -= 1
        return False

    # Command lines: prefixes, aliases, history

    def precmd(self, line):
        """Join continued lines, run history references, and record the
        line in the history and the input logs
        """
        while line.rstrip().endswith("\\"):
            more = self.read_more()
            if more is None:
                break
            line = line.rstrip()[:-1] + " " + more
        line = line.strip()
        if line.startswith("!") and not self.alias_depth:
            try:
                line = self.recall(line)
            except ValueError as exc:
                print(f"error: {exc}")
                return ""
            print(line)
        if line and line != "EOF" and not self.alias_depth and not self.inputs:
            self.history.append(line)
            del self.history[: -self.var_int("MAX_HISTORY")]
            self.history_count += 1
            self.history_base = self.history_count - len(self.history)
        if line and line != "EOF" and not self.alias_depth:
            sys.stdout.log_input(line)
        return line

    def read_more(self):
        """Read a continuation line, or None at end of file"""
        if self.use_rawinput:
            try:
                return input("> ")
            except EOFError:
                return None
        more = self.stdin.readline()
        return more.rstrip("\r\n") if more else None

    def recall(self, line):
        """Return the history line named by !!, !N, !-N, or !TEXT"""
        ref = line[1:].strip()
        if not self.history:
            raise ValueError("the history is empty")
        if ref == "!":
            return self.history[-1]
        if re.match(r"-?\d+$", ref):
            n = int(ref)
            index = n - self.history_base - 1 if n > 0 else len(self.history) + n
            if n == 0 or not 0 <= index < len(self.history):
                raise ValueError(f"no command {ref} in the history")
            return self.history[index]
        for prior in reversed(self.history):
            if prior.startswith(ref):
                return prior
        raise ValueError(f"no command in the history begins with {ref}")

    def do_history(self, arg):
        """history [N]: list the last N commands, which may be run again with
        !!, !N, !-N, or !TEXT, the last command that begins with TEXT
        """
        lines = list(enumerate(self.history, self.history_base + 1))
        if arg:
            if not arg.isdigit():
                raise ValueError("history requires a number")
            lines = lines[-int(arg) :]
        for n, line in lines:
            print(f"{n:5}  {line}")

    def verb(self, word):
        """Return the command that word names: an alias, a command, or an
        unambiguous prefix of a command
        """
        if word in self.user_aliases or hasattr(self, f"do_{word}"):
            return word
        names = [x[3:] for x in self.get_names() if x.startswith(f"do_{word}")]
        if len(names) == 1:
            return names[0]
        if len(names) > 1:
            raise ValueError(f"{word} is ambiguous: {', '.join(sorted(names))}")
        return word

    def do_alias(self, arg):
        """alias [NAME [COMMANDS]]: show aliases, or define NAME to run
        COMMANDS, which are separated by ';', e.g. alias ss "step; where 1".
        A set prefix applies to every command.
        """
        name, _, body = arg.partition(" ")
        if not name:
            for alias, value in sorted(self.user_aliases.items()):
                print(f"{alias}: {value}")
            return
        body = unquote(body)
        if not body:
            if name not in self.user_aliases:
                raise ValueError(f"no alias named {name}")
            print(f"{name}: {self.user_aliases[name]}")
            return
        if not re.match(r"[A-Za-z_][A-Za-z0-9_]*$", name):
            raise ValueError(f"invalid alias name: {name}")
        if hasattr(self, f"do_{name}"):
            raise ValueError(f"{name} is a command")
        if self.prefix:
            body = f"{self.prefix} {body}"
        self.user_aliases[name] = body

    def do_unalias(self, arg):
        """unalias NAME|-all: remove aliases"""
        if not arg:
            raise ValueError("a name or -all is required")
        if arg == "-all":
            self.user_aliases.clear()
            return
        for name in arg.split():
            if self.user_aliases.pop(name, None) is None:
                print(f"warning: no alias named {name}")

    def run_alias(self, name, rest):
        """Run the commands of an alias.  Words after the alias name are
        appended to the last command.
        """
        if self.alias_depth >= 16:
            raise ValueError(f"alias {name} is nested too deeply")
        body = self.user_aliases[name]
        prefix = ""
        if body.startswith("["):
            end = body.find("]")
            prefix, body = body[: end + 1], body[end + 1 :]
        commands = [x.strip() for x in body.split(";") if x.strip()]
        if rest and commands:
            commands[-1] += f" {rest}"
        self.alias_depth += 1
        try:
            for command in commands:
                if command.startswith("[") or not prefix:
                    line = command
                else:
                    line = f"{prefix} {command}"
                if self.onecmd(line):
                    return True
        finally:
            self.alias_depth -= 1
        return False

    # Debugger state variables

    def var(self, name):
        return self.variables.get(name, VARIABLES[name][0])

    def var_int(self, name):
        return int(self.var(name))

    def do_set(self, arg):
        """set [VAR [= VALUE]]: show debugger variables, or set one"""
        name, eq, value = arg.partition("=")
        name = name.strip()
        if not name:
            for var in VARIABLES:
                print(f"{var} = {self.var(var)!r}")
            return
        if name not in VARIABLES:
            raise ValueError(f"no variable named {name}")
        if not eq:
            print(f"{name} = {self.var(name)!r}")
            return
        value = unquote(value)
        allowed = VARIABLES[name][1]
        if allowed is int:
            if not value.isdigit() or int(value) < 1:
                raise ValueError(f"{name} requires a positive integer")
        elif allowed is not str and value not in allowed:
            raise ValueError(f"{name} may be {', '.join(allowed)}")
        if name == "SOURCE_PATH":
            value = value.replace("$SOURCE_PATH", self.var(name))
            self.set_source_path(value)
        elif name == "EXECUTABLE_PATH":
            value = value.replace("$EXECUTABLE_PATH", self.var(name))
        self.variables[name] = value
        self.apply_variables()

    def do_unset(self, arg):
        """unset VAR|-all: restore the default value of debugger variables"""
        if not arg:
            raise ValueError("a variable or -all is required")
        names = list(self.variables) if arg == "-all" else arg.split()
        for name in names:
            if name not in VARIABLES:
                raise ValueError(f"no variable named {name}")
            if name == "SOURCE_PATH" and self.variables.get(name):
                self.set_source_path("")
            self.variables.pop(name, None)
        self.apply_variables()

    def set_source_path(self, value):
        """Set the gdb source path of the attached tasks.  An empty value
        restores the default.
        """
        owned = self._engine.owned("all", ("stopped",)) if self._engine else []
        if not owned:
            if value and self._engine:
                print("warning: no tasks are stopped; the path is set on attach")
            return
        args = " ".join(mi_quote(x) for x in value.split(":") if x)
        mi = f"-environment-directory -r {args}".rstrip()
        results = self.command(str(IDset(owned)), mi)
        print_states(
            [brief(x) for x in results if "error" in x or x["class"] != "done"]
        )

    def apply_variables(self):
        self.update_prompt()

    # Logs, command files, and information

    def do_log(self, arg):
        """log [FILE [-quiet] [-input|-output]], log FILE -off: copy commands
        and their output to FILE, or stop, or show the logs.  -quiet shows
        only errors on the terminal.
        """
        words = arg.split()
        out = sys.stdout
        if not words:
            if not out.logs:
                print("no logs")
            for path, (_, what, quiet) in out.logs.items():
                print(f"{path}: {what}{', quiet' if quiet else ''}")
            return
        path, opts = words[0], set(words[1:])
        if "-off" in opts:
            if path not in out.logs:
                raise ValueError(f"{path} is not a log")
            out.logs.pop(path)[0].close()
            return
        unknown = opts - {"-quiet", "-input", "-output"}
        if unknown or {"-input", "-output"} <= opts:
            raise ValueError(f"invalid log options: {' '.join(sorted(opts))}")
        what = "input" if "-input" in opts else "output" if "-output" in opts else "all"
        if path in out.logs:
            out.logs.pop(path)[0].close()
        fp = open(path, "a", encoding="utf-8")  # pylint: disable=consider-using-with
        out.logs[path] = [fp, what, "-quiet" in opts]

    def do_info(self, arg):
        """info: show the debugger environment"""
        out = [
            ("debugger", f"flux thrip {self.version()}"),
            ("standard", "HPD Version 1"),
            ("type", "multilevel (tasks and threads)"),
        ]
        out += [(x.lower(), self.var(x)) for x in ("MODE", "START_MODEL", "STOP_MODEL")]
        if self._engine:
            tasks = self.engine.all_tasks()
            owned = self.engine.owned()
            job = f"{self.engine.jobid.f58}, {tasks.count()} tasks"
            if self.launched:
                job += ", launched by the session"
            out.append(("job", job))
            out.append(("attached", f"{IDset(owned) if owned else 'none'}"))
        else:
            out.append(("job", "none"))
        execs = sorted(set(self.execs.values()))
        if execs:
            out.append(("executables", ", ".join(execs)))
        logs = ", ".join(sys.stdout.logs) or "none"
        out.append(("logs", logs))
        out += [
            (x.lower(), self.var(x))
            for x in ("EVENT_INTERRUPT", "VERBOSE", "ERROR_CHECKS")
        ]
        width = max(len(x) for x, _ in out)
        for name, value in out:
            print(f"{name + ':':{width + 1}} {value}")

    def version(self):
        if self._engine:
            return self.engine.version
        return self.flux_handle().attr_get("version")

    def read_init(self):
        """Run the commands of .hpdinit in the current directory, or else
        in the home directory
        """
        for path in (".hpdinit", os.path.expanduser("~/.hpdinit")):
            if os.path.isfile(path):
                self.do_input(path)
                return

    def do_gdb(self, arg):
        """gdb COMMAND: run a gdb CLI command, e.g. 'info registers'"""
        if not arg:
            raise ValueError("a gdb command is required")
        check_gdb_command(arg)
        results = self.selected("-interpreter-exec", "console " + mi_quote(arg))
        self.show_text(results, lambda x: x.get("output", ""))

    def do_mi(self, arg):
        """mi COMMAND: run a gdb/MI command, e.g. '-thread-info'"""
        if not arg:
            raise ValueError("an MI command is required")
        check_gdb_command(arg)
        for entry in reduce(self.command(self.focus, arg)):
            line = f"{entry['ranks']}: {entry['state']}"
            if "error" in entry:
                line += f": {entry['error']}"
            elif entry["class"] == "error":
                line += f": {entry['result'].get('msg', 'error')}"
            elif entry["result"]:
                line += f": {json.dumps(entry['result'])}"
            print(line)
            if "output" in entry:
                print_text(entry["output"])

    # Programs the session launches

    def check_replace(self):
        """Raise ValueError unless the job of the session may be replaced:
        no tasks are attached, or it was launched and 'run' has not started
        its tasks
        """
        if not self._engine or (self.launched and self.fresh):
            return
        if self.engine.owned("all", ("stopped", "running")):
            jobid = self.engine.jobid.f58
            raise ValueError(
                f"tasks of job {jobid} are attached, see 'detach' or 'kill'"
            )

    def live(self):
        """Return true if the session launched a job whose tasks are alive"""
        if not self._engine or not self.launched:
            return False
        return bool(self.engine.owned("all", ("stopped", "running")))

    def do_load(self, arg):
        """load EXECUTABLE [-copies N], load [OPTIONS] COMMAND [ARGS]: start
        a job of N tasks (default 1) of EXECUTABLE, stopped before it runs,
        and attach to them.  OPTIONS are those of flux run, e.g. -N2 -n8.
        'run' starts the tasks.
        """
        self.load_words(shlex.split(arg))

    def load_words(self, words):
        """Load a program given flux run options and a command, or
        EXECUTABLE -copies N
        """
        if len(words) >= 2 and words[-2] == "-copies":
            if len(words) != 3 or not words[2].isdigit():
                raise ValueError("usage: load EXECUTABLE [-copies N]")
            if int(words[2]) < 1:
                raise ValueError("-copies requires a positive integer")
            words = ["-n", words[2], words[0]]
        if not self.launcher:
            self.launcher = Launcher()
        _, options = self.launcher.parse(words)
        command = words[len(options) :]
        if command[0] == "--":
            command.pop(0)
        if not command:
            raise ValueError("a command is required")
        command[0] = find_executable(command[0], self.var("EXECUTABLE_PATH"))
        self.loaded_redirect = []
        self.load(options, command)

    def load(self, options, command, redirect=()):
        """Launch a job of command with flux run options, its tasks stopped
        in exec.  Attach to them and set the actionpoints of the session.
        """
        self.check_replace()
        if not self.launcher:
            self.launcher = Launcher()
        args, _ = self.launcher.parse(list(options) + list(redirect) + command)
        self.release()
        self.loaded = (list(options), command)
        jobid = self.launcher.launch(self.flux_handle(), args)
        self.label_io = args.label_io
        self.bind(jobid, launched=True)
        results = self.engine.call(self.engine.attach, "all")
        print_states([x for x in results if "error" in x])
        tasks = self.engine.all_tasks()
        print(f"{command[0]}: job {jobid.f58}, {tasks.count()} tasks loaded")
        self.fresh = True
        if self.variables.get("SOURCE_PATH"):
            self.set_source_path(self.var("SOURCE_PATH"))
        self.replay()

    def do_run(self, arg):
        """run [ARGS] [<IN] [>OUT] [2>ERR]: start the tasks of the loaded
        program, or restart them with ARGS and I/O redirection.  Without
        ARGS or redirection, a restart uses those of the last run.
        """
        if not self.loaded:
            raise ValueError("no program is loaded, see 'load'")
        words, redirect = redirections(shlex.split(arg))
        options, command = self.loaded
        if words or redirect or not self.fresh or not self.live():
            if words:
                command = command[:1] + words
            if not words and not redirect and self.loaded_redirect:
                redirect = self.loaded_redirect
            self.load(options, command, redirect)
            self.loaded_redirect = redirect
        prefix, self.prefix = self.prefix, "[all]"
        try:
            failed, _ = self.resume()
        finally:
            self.prefix = prefix
        print_states(failed)

    def do_kill(self, arg):
        """kill: kill the tasks.  If they are all of a job that the session
        launched, cancel the job.
        """
        if arg:
            raise ValueError(f"unknown argument: {arg}")
        ranks = self.target_ranks()
        if self.launched and IDset(ranks) == self.engine.all_tasks():
            if self.live():
                self.cancel()
                event_wait(
                    self.flux_handle(),
                    self.launched,
                    "finish",
                    raiseJobException=False,
                )
            self.fresh = False
            return
        running = self.engine.owned(str(IDset(ranks)), ("running",))
        if running:
            for entry in self.command(str(IDset(running)), "-exec-interrupt"):
                if "error" in entry:
                    print_states([brief(entry)])
            self.block(running)
        stopped = self.engine.owned(str(IDset(ranks)), ("stopped",))
        if not stopped:
            print("no tasks are attached")
            return
        mi = f"-interpreter-exec console {mi_quote('kill')}"
        results = [brief(x) for x in self.command(str(IDset(stopped)), mi)]
        print_states([x for x in results if "error" in x])
        killed = [x["rank"] for x in results if "error" not in x]
        self.block(killed, busy=("stopped", "running"))
        if not self.launched and killed:
            print("warning: the job ends when its exit-timeout expires")

    def do_proginput(self, arg):
        """proginput [TEXT|-eof]: send the lines that follow to the standard
        input of the program, until Ctrl-C, or end of file, which closes
        it.  Or send one line, TEXT, or close it (-eof).
        """
        if arg == "-eof":
            self.send_input(None, True)
            return
        if arg:
            self.send_input(unquote(arg) + "\n", False)
            return
        while True:
            try:
                if self.tty:
                    line = input() + "\n"
                else:
                    line = self.stdin.readline()
            except KeyboardInterrupt:
                print()
                return
            except EOFError:
                line = ""
            if not line:
                self.send_input(None, True)
                return
            self.send_input(line, False)

    def send_input(self, data, eof):
        """Send data, or end of file, to the standard input of the tasks"""
        try:
            self.engine.call(self.engine.stdin, data, eof)
        except OSError as exc:
            if exc.errno == errno.ENOSYS:
                raise ValueError("the job does not take input from flux thrip")
            if exc.errno == errno.EPIPE:
                raise ValueError("the standard input of the tasks is closed")
            raise

    def do_quit(self, arg):
        """quit: detach the tasks attached by this session, or cancel the
        job it launched, then exit
        """
        return True

    do_q = do_exit = do_quit

    def do_EOF(self, arg):
        if self.tty:
            print()
        return True


def parse_args():
    parser = FluxArgumentParser(
        prog="flux-thrip",
        description="Debug the tasks of a job in parallel, reading commands"
        + " from standard input.",
    )
    parser.add_argument(
        "-t",
        "--timeout",
        type=flux.util.parse_fsd,
        default=0.0,
        metavar="DURATION",
        help="treat a job shell or gdb that does not respond within"
        + " DURATION as failed (default: no limit)",
    )
    parser.add_argument(
        "-L",
        "--color",
        action=flux.util.ColorAction,
        help="colorize stacks; WHEN can be 'always' (default if omitted),"
        + " 'never', or 'auto' (default)",
    )
    subparsers = parser.add_subparsers(
        title="commands",
        description="start the session with this command",
        dest="verb",
    )
    attach = subparsers.add_parser(
        "attach",
        help="attach the tasks of a job",
        description="Attach the tasks of a job, waiting for them to start.",
    )
    attach.add_argument("jobid", metavar="JOBID", help="the job to attach")
    for verb, helpstr in (
        ("load", "launch a job, its tasks stopped before they run"),
        ("run", "launch a job and start its tasks"),
    ):
        sub = subparsers.add_parser(
            verb,
            help=helpstr,
            description=helpstr.capitalize() + ", with the options of flux run.",
            usage=f"flux-thrip {verb} [RUN-OPTIONS] COMMAND [ARGS...]",
            posix=True,
        )
        sub.add_argument(
            "words",
            metavar="COMMAND",
            nargs=argparse.REMAINDER,
            help="flux run options, then the job command and its arguments",
        )
    # The words after load or run are flux run options and a command, which
    # Launcher parses.
    argv = sys.argv[1:]
    verb = None
    i = 0
    while i < len(argv):
        if argv[i] in ("-t", "--timeout"):
            i += 2
        elif argv[i].startswith("-"):
            i += 1
        else:
            verb = i if argv[i] in ("load", "run") else None
            break
    meta = ([], ["-h"], ["--help"], ["--_list_options"])
    if verb is not None and argv[verb + 1 :] not in meta:
        args = parser.parse_args(argv[: verb + 1])
        args.words = argv[verb + 1 :]
        return args
    args = parser.parse_args()
    if args.verb == "attach":
        args.words = [args.jobid]
    elif args.verb:
        parser.error(f"{args.verb} requires a command")
    return args


@flux.util.CLIMain(LOGGER)
def main():
    sys.stdout = Output(open(sys.stdout.fileno(), "w", encoding="utf8", buffering=1))
    args = parse_args()
    session = Interactive(args.timeout, args.color.enabled)
    if args.verb:
        session.startup = (args.verb, args.words)
    session.run()


if __name__ == "__main__":
    main()

# vi: ts=4 sw=4 expandtab
