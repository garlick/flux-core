###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""Combine, print, and merge into a call tree the stacks of a job's tasks,
as gdbmi.backtrace (RFC 55) returns them, and as libgdbmi stack.c does
"""

import json
import os

from flux.idset import IDset


def without_lines(entry, fields):
    out = {k: v for k, v in entry.items() if k not in fields}
    if "names" in out:
        out.pop("threads", None)
    if "stack" in out:
        out["stack"] = [
            {k: v for k, v in f.items() if k != "line"} for f in out["stack"]
        ]
    return json.dumps(out, sort_keys=True)


def merge_lines(dst, src):
    for fa, fb in zip(dst.get("stack", []), src.get("stack", [])):
        if "line" in fa and fa["line"] != fb.get("line"):
            del fa["line"]


def merge_ids(dst, src, field):
    if field in dst and field in src:
        dst[field] = str(IDset(dst[field]) | IDset(src[field]))


def merge_names(dst, src, unite):
    if "names" not in dst:
        return
    if "names" not in src or (not unite and dst["names"] != src["names"]):
        del dst["names"]
        return
    for name in src["names"]:
        if name not in dst["names"]:
            dst["names"].append(name)


def reduce_by(entries, fields, unite):
    out = []
    index = {}
    for entry in entries:
        key = without_lines(entry, fields)
        if key in index:
            dst = out[index[key]]
            for field in fields:
                if field == "names":
                    merge_names(dst, entry, unite)
                else:
                    merge_ids(dst, entry, field)
            if "names" in dst:
                merge_ids(dst, entry, "threads")
            merge_lines(dst, entry)
        else:
            index[key] = len(out)
            out.append(json.loads(json.dumps(entry)))
    return out


def stack_sort_key(entry):
    threads = entry.get("threads")
    return (IDset(entry["ranks"]).first(), IDset(threads).first() if threads else 0)


def reduce_stacks(entries):
    """Combine entries so that each stands for every pair of its ranks and
    threads
    """
    out = reduce_by(entries, ["ranks"], True)
    out = reduce_by(out, ["ranks", "names"], False)
    out = reduce_by(out, ["threads", "names"], True)
    return sorted(out, key=stack_sort_key)


def label_stacks(result):
    """Label threads by name if every stack has a thread name, otherwise
    by id
    """
    stacks = result["stacks"]
    by_name = all("name" in x for x in stacks if "stack" in x)
    out = []
    for entry in stacks:
        entry = dict(entry)
        name = entry.pop("name", None)
        if name and by_name:
            entry["names"] = [name]
        elif name:
            entry["name"] = name
        out.append(entry)
    return out


def merge_backtrace(dst, src):
    """Merge the gdbmi.backtrace result of another shell into dst"""
    dst["stacks"] = reduce_by(dst["stacks"] + src["stacks"], ["ranks"], False)


RED = "\x1b[31m"
GREEN = "\x1b[32m"
YELLOW = "\x1b[33m"
MAGENTA = "\x1b[35m"
CYAN = "\x1b[36m"
RESET = "\x1b[0m"


class Painter:
    """Wrap text in ANSI color escapes, if enabled"""

    def __init__(self, enabled):
        self.enabled = enabled

    def __call__(self, color, text):
        return f"{color}{text}{RESET}" if self.enabled else str(text)


def stack_label(entry):
    if "names" in entry:
        return ",".join(entry["names"])
    if "threads" in entry:
        threads = entry["threads"]
        label = f"threads {threads}" if IDset(threads).count() > 1 else ""
        label = label or f"thread {threads}"
        if "name" in entry:
            label += f" {entry['name']}"
        return label
    return None


def print_stacks(entries, paint, levels=None):
    for entry in entries:
        line = paint(CYAN, entry["ranks"])
        label = stack_label(entry)
        if label:
            line += f" [{paint(MAGENTA, label)}]"
        print(f"{line}:")
        if "error" in entry:
            print(f"  {paint(RED, entry['error'])}")
            continue
        stack = entry["stack"]
        for frame in stack[:levels] if levels else stack:
            line = f"  #{frame['level']} {paint(YELLOW, frame.get('func', '??'))}"
            if "file" in frame and "line" in frame:
                line += f" at {paint(GREEN, frame['file'])}:{frame['line']}"
            elif "file" in frame:
                line += f" in {paint(GREEN, frame['file'])}"
            elif "from" in frame:
                line += f" from {paint(GREEN, frame['from'])}"
            print(line)


class Node:
    """A call tree node: one function at one depth from the outermost frame"""

    def __init__(self, func=None, error=False):
        self.func = func
        self.error = error
        self.ranks = IDset()
        self.threads = []  # labels of the threads whose stacks end here
        self.children = {}

    def child(self, func, error=False):
        key = (error, func)
        if key not in self.children:
            self.children[key] = Node(func, error)
        return self.children[key]

    def sorted_children(self):
        return sorted(
            self.children.values(),
            key=lambda n: (n.error, n.ranks.first(), n.func),
        )


def frame_name(frame):
    """Name a frame by its function, or if gdb does not know the function,
    by its library, e.g. "?? (libzmq.so.5)"
    """
    func = frame.get("func")
    if func and func != "??":
        return func
    if "from" in frame:
        return f"?? ({os.path.basename(frame['from'])})"
    return "??"


def stack_tree(entries):
    """Merge the stacks of reduced entries into a call tree"""
    root = Node()
    for entry in entries:
        ranks = IDset(entry["ranks"])
        root.ranks.add(ranks)
        if "error" in entry:
            root.child(entry["error"], error=True).ranks.add(ranks)
            continue
        node = root
        for frame in reversed(entry["stack"]):
            node = node.child(frame_name(frame))
            node.ranks.add(ranks)
        label = stack_label(entry)
        if node is not root and label and label not in node.threads:
            node.threads.append(label)
    return root


CONNECTORS = {"pipe": "│  ", "tee": "├─ ", "elbow": "└─ ", "blank": "   "}


def print_tree(root, paint):
    """Print a call tree, indenting only where it branches.  A node's ranks
    are printed if they differ from its parent's, followed by the labels of
    the threads whose stacks end there.
    """

    def name(node):
        if node.error:
            return paint(RED, f"error: {node.func}")
        if node.func.startswith("?? (") and node.func.endswith(")"):
            return f"{paint(YELLOW, '??')} ({paint(GREEN, node.func[4:-1])})"
        return paint(YELLOW, node.func)

    def show(node, parent_ranks, prefix):
        line = "".join(CONNECTORS[c] for c in prefix) + name(node)
        ranks = str(node.ranks)
        if ranks != parent_ranks:
            line += f" [{paint(CYAN, ranks)}]"
        if node.threads:
            line += f": {paint(MAGENTA, ', '.join(node.threads))}"
        print(line)
        if prefix and prefix[-1] == "tee":
            prefix = prefix[:-1] + ["pipe"]
        elif prefix and prefix[-1] == "elbow":
            prefix = prefix[:-1] + ["blank"]
        children(node, ranks, prefix)

    def children(node, ranks, prefix):
        nodes = node.sorted_children()
        if len(nodes) == 1:
            show(nodes[0], ranks, prefix)
            return
        for i, child in enumerate(nodes):
            show(child, ranks, prefix + ["elbow" if i == len(nodes) - 1 else "tee"])

    children(root, None, [])


def stack_groups(entries):
    """Group the ranks of reduced entries so that every thread of each task
    of a group has the same stack.  Return a list of IDsets, ordered by
    first rank, and the error entries.
    """
    member = {}
    errors = []
    for index, entry in enumerate(entries):
        if "error" in entry:
            errors.append(entry)
            continue
        for rank in IDset(entry["ranks"]):
            member.setdefault(rank, []).append(index)
    groups = {}
    for rank, indexes in member.items():
        groups.setdefault(tuple(indexes), IDset()).set(rank)
    return sorted(groups.values(), key=lambda x: x.first()), errors
