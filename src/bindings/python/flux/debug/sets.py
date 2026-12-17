###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""HPD process/thread sets of the tasks of a job"""

import re

from flux.idset import IDset

# Sets whose members are the attached tasks in that state when used
STATE_SETS = ("stopped", "runnable", "held", "running", "exited")

SET_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*$")
EXEC_SET = re.compile(r"exec\s*\(\s*([^()\s]+)\s*\)$")


class PTSet:
    """A process/thread set: tasks, each with all of its threads or with
    ranges of gdb thread ids.  ranks is None for all tasks.  threads maps a
    rank to a list of (lo, hi) ranges, where hi may be None, or to None for
    all threads.  wild holds ranges of the threads of every task.
    """

    def __init__(self, ranks=None, threads=None, wild=None):
        self.ranks = ranks
        self.threads = threads or {}
        self.wild = wild or []

    def add(self, rank, span=None):
        """Add the threads in span of rank, or all of its threads"""
        if self.ranks is None:
            self.ranks = IDset()
        self.ranks.set(rank)
        spans = self.threads.get(rank, [])
        if span is None:
            self.threads[rank] = None
        elif spans is not None:
            self.threads[rank] = spans + [span]

    def spans(self, rank):
        """Return the thread ranges of rank, or None for all of its
        threads
        """
        spans = self.threads.get(rank, [])
        if spans is None:
            return None
        return (self.wild + spans) or None

    def has_threads(self):
        return bool(self.wild) or any(x is not None for x in self.threads.values())

    def ranks_str(self):
        return "all" if self.ranks is None else str(self.ranks)

    def empty(self):
        return self.ranks is not None and self.ranks.count() == 0

    def __str__(self):
        if self.ranks is None and not self.wild:
            return "all"
        items = []
        whole = IDset()
        for rank in sorted(self.ranks or self.threads):
            spans = self.threads.get(rank)
            if spans is None:
                whole.set(rank)
            else:
                items.extend(f"{rank}.{span_str(x)}" for x in spans)
        if whole.count():
            items.insert(0, str(whole))
        items.extend(f"*.{span_str(x)}" for x in self.wild)
        return ",".join(items)


def thread_groups(target, ranks):
    """Group ranks by the threads of target that each one selects.  Return
    a list of (ranks, threads), where threads is a gdbmi.backtrace threads
    key, or None for all threads.
    """
    groups = {}
    for rank in ranks:
        spans = target.spans(rank)
        key = None
        if spans is not None:
            ids = IDset()
            for lo, hi in spans:
                ids.set(lo, hi if hi is not None else 1 << 20)
            key = str(ids)
        groups.setdefault(key, IDset()).set(rank)
    return [(str(r), key) for key, r in groups.items()]


def span_str(span):
    lo, hi = span
    if lo == hi:
        return str(lo)
    return f"{lo}:{'*' if hi is None else hi}"


def in_spans(tid, spans):
    return any(lo <= tid and (hi is None or tid <= hi) for lo, hi in spans)


def parse_id(text):
    """Parse a process/thread identifier: P, P.T, where P and T are numbers
    or '*'.  Return (P, T), where T is None if there is no thread part.
    """
    proc, dot, thread = text.strip().partition(".")
    try:
        p = "*" if proc == "*" else int(proc)
        t = None
        if dot:
            t = "*" if thread == "*" else int(thread)
    except ValueError:
        raise ValueError(f"invalid set: {text.strip()}") from None
    if p != "*" and p < 0 or isinstance(t, int) and t < 0:
        raise ValueError(f"invalid set: {text.strip()}")
    return p, t


def parse_ptlist(text):
    """Convert an HPD p/t list, e.g. '0:3,5', '1.2', '*.1', '0:4.*',
    '1.3:5', or an idset, e.g. '0-3,5', to a PTSet
    """
    out = PTSet(IDset())
    for item in text.split(","):
        item = item.strip()
        if not item:
            raise ValueError(f"invalid set: {text}")
        if ":" not in item and "-" in item and "." not in item:
            try:
                for rank in IDset(item):
                    out.add(rank)
            except ValueError:
                raise ValueError(f"invalid set: {item}") from None
            continue
        if ":" not in item:
            p, t = parse_id(item)
            if p == "*" and t in (None, "*"):
                return PTSet()
            if p == "*":
                out.wild.append((t, t))
                out.ranks = None
            else:
                out.add(p, None if t in (None, "*") else (t, t))
            continue
        left, _, right = item.partition(":")
        p1, t1 = parse_id(left)
        if isinstance(t1, int) and "." not in right:
            p2, t2 = p1, parse_id(right)[0]  # 1.3:5 is threads 3-5 of 1
        else:
            p2, t2 = parse_id(right)
        if "*" in (p1, p2):
            raise ValueError(f"a range must name tasks: {item}")
        lo = t1 if isinstance(t1, int) else None
        hi = t2 if isinstance(t2, int) else None
        if p1 > p2 or p1 == p2 and None not in (lo, hi) and lo > hi:
            raise ValueError(f"invalid range: {item}")
        if p1 == p2:
            out.add(p1, None if lo is None and hi is None else (lo or 0, hi))
            continue
        out.add(p1, None if lo is None else (lo, None))
        for rank in range(p1 + 1, p2):
            out.add(rank)
        out.add(p2, None if hi is None else (0, hi))
    if out.wild and out.ranks is not None:
        out.ranks = None  # *.T names every task
    return out


def split_set(text):
    """Remove the brackets and '!' of a set.  Return (static, body)."""
    text = text.strip()
    if text.startswith("[") and text.endswith("]"):
        text = text[1:-1].strip()
    static = text.startswith("!")
    if static:
        text = text[1:].strip()
    if not text:
        raise ValueError("the set is empty")
    return static, text
