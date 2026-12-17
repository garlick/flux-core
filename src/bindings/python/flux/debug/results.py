###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""Task results of the RFC 55 job shell debug service

A task result is a dict with "rank" and "state", or, if it stands for the
equal results of several tasks, with "ranks", an idset string, in place of
"rank".
"""

import json

from flux.idset import IDset

ATTACHED = ("stopped", "running", "exited")


def expand(results):
    """Split combined results, which have ranks, into one per rank"""
    out = []
    for entry in results:
        if "ranks" in entry:
            base = {k: v for k, v in entry.items() if k != "ranks"}
            out.extend({"rank": r, **base} for r in IDset(entry["ranks"]))
        else:
            out.append(entry)
    return out


def sort_key(entry):
    """Sort results by their first rank"""
    rank = entry["ranks"] if "ranks" in entry else str(entry["rank"])
    return IDset(rank).first()


def reduce(results):
    """Combine results that differ only in rank, which may already be
    combined, with ranks
    """
    groups = {}
    for entry in results:
        fields = {k: v for k, v in entry.items() if k not in ("rank", "ranks")}
        key = json.dumps(fields, sort_keys=True)
        if key not in groups:
            groups[key] = (IDset(), fields)
        if "ranks" in entry:
            groups[key][0].add(IDset(entry["ranks"]))
        else:
            groups[key][0].set(entry["rank"])
    out = [{"ranks": str(ids), **fields} for ids, fields in groups.values()]
    return sorted(out, key=sort_key)


def state_line(entry):
    """Format a reduced result as 'RANKS: STATE[: ERROR or REASON]'"""
    line = f"{entry['ranks']}: {entry['state']}"
    if "held" in entry:
        line += "/held"
    if "error" in entry:
        line += f": {entry['error']}"
    elif "reason" in entry:
        line += f": {entry['reason']}"
    return line


def print_states(results):
    """Print results, reduced, one line per group of tasks"""
    for entry in reduce(results):
        print(state_line(entry))


def print_text(text):
    """Print text indented two spaces"""
    for line in text.rstrip("\n").split("\n"):
        print(f"  {line}")


def brief(entry):
    """Reduce a command result to rank, state, and a short message"""
    out = {"rank": entry["rank"], "state": entry["state"]}
    if entry.get("class") == "running":
        out["state"] = "running"
    if "error" in entry:
        out["error"] = entry["error"]
    elif entry["class"] == "error":
        out["error"] = entry["result"].get("msg", "error")
    return out


def mi_quote(text):
    """Quote text as an MI c-string"""
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'
