#!/usr/bin/env python3
#
# Send RFC 55 gdbmi requests to the job shells of a job, for testing.
#
# Usage: gdbmi.py JOBID STEP...
#
# Each step runs in order on one connection, and prints one line per task
# result as "RANK: STATE[ KEY=VALUE...]":
#
#   attach[:RANKS]     open a session, print its first response
#   next               print the next response of the last session
#   output             print responses of the last session until one has
#                      output, then print its first line as "output: LINE"
#   end                print the session's results until it ends, then
#                      "end: ERRNO"
#   command:RANKS:MI   run an MI command
#   combine:RANKS:MI   run an MI command with combine, printing RANKS: STATE
#   backtrace:RANKS[:THREADS]  print each shell's gdbmi.backtrace response
#                      as JSON on one line, or "error: ERRNO"
#   detach:RANKS       detach tasks (no response; see next and end)
#   kill:SIGNAME       send the job a signal, like flux job kill -s
#   raw:METHOD:JSON    send a request to every shell, print its error
#   rawattach:RANKS    send a streaming attach of RANKS to every shell
#   sleep:SECONDS      hold the connection open
#
# RANKS defaults to all.  Requests go only to the shells that run a selected
# task, as found from the taskmap of the shell.start event.  raw requests go
# to every shell.

import errno
import json
import signal
import sys
import time

import flux
from flux.idset import IDset
from flux.job import JobID, event_wait, job_kvs_lookup
from flux.resource import ResourceSet

h = flux.Flux()
jobid = JobID(sys.argv[1])
start = event_wait(h, jobid, "shell.start", eventlog="guest.exec.eventlog")
init = event_wait(h, jobid, "shell.init", eventlog="guest.exec.eventlog")
service = init.context["service"]
R = job_kvs_lookup(h, jobid, keys=["R"])["R"]
brokers = list(ResourceSet(R).ranks)

# RFC 34 taskmap: [[nodeid, nnodes, ppn, repeat], ...] -> task ranks per node
tasks = [[] for _ in brokers]
taskid = 0
for nodeid, nnodes, ppn, repeat in start.context["taskmap"]["map"]:
    for _ in range(repeat):
        for node in range(nodeid, nodeid + nnodes):
            tasks[node].extend(range(taskid, taskid + ppn))
            taskid += ppn


def show(results):
    for x in sorted(results, key=lambda x: str(x.get("rank", x.get("ranks")))):
        if "ranks" in x:
            line = f"ranks {x['ranks']}: {x['state']}"
            if "output" in x:
                line += " output"
        else:
            line = f"{x['rank']}: {x['state']}"
        for key in ("error", "class", "reason"):
            if key in x:
                line += f" {key}={x[key]}"
        print(line, flush=True)


def call(method, payload, flags=0):
    topic = f"{service}.gdbmi.{method}"
    return [h.rpc(topic, payload, nodeid=r, flags=flags) for r in brokers]


def call_ranks(method, ranks, payload=None, flags=0):
    """Send each shell that runs a task in ranks only its own tasks"""
    selected = IDset(ranks) if ranks != "all" else None
    topic = f"{service}.gdbmi.{method}"
    futures = []
    for broker, local in zip(brokers, tasks):
        mine = [t for t in local if selected is None or t in selected]
        if mine:
            p = dict(payload or {}, ranks=str(IDset(mine)))
            futures.append(h.rpc(topic, p, nodeid=broker, flags=flags))
    return futures


def gather(futures):
    results = []
    for f in futures:
        try:
            results.extend(f.get()["results"])
        except OSError as exc:
            print(f"error: {errno.errorcode[exc.errno]}", flush=True)
        f.reset()
    return results


session = []
for step in sys.argv[2:]:
    name, _, arg = step.partition(":")
    if name == "attach":
        session = call_ranks(
            "attach", arg or "all", flags=flux.constants.FLUX_RPC_STREAMING
        )
        show(gather(session))
    elif name == "cattach":
        session = call_ranks(
            "attach",
            arg or "all",
            {"combine": True},
            flags=flux.constants.FLUX_RPC_STREAMING,
        )
        show(gather(session))
    elif name == "next":
        show(gather(session))
    elif name == "output":
        found = None
        while not found:
            results = gather(session)
            show(results)
            found = next((x for x in results if "output" in x), None)
        lines = found["output"].strip().splitlines()
        print(f"output: {lines[0] if lines else ''}", flush=True)
    elif name == "end":
        for f in session:
            try:
                while True:
                    show(f.get()["results"])
                    f.reset()
            except OSError as exc:
                print(f"end: {errno.errorcode[exc.errno]}", flush=True)
    elif name == "command":
        ranks, _, mi = arg.partition(":")
        show(gather(call_ranks("command", ranks, {"mi": mi})))
    elif name == "combine":
        ranks, _, mi = arg.partition(":")
        for x in gather(call_ranks("command", ranks, {"mi": mi, "combine": True})):
            print(f"{x['ranks']}: {x['state']} class={x.get('class')}", flush=True)
    elif name == "backtrace":
        ranks, _, threads = arg.partition(":")
        payload = {"threads": threads} if threads else {}
        for f in call_ranks("backtrace", ranks, payload):
            try:
                print(json.dumps(f.get(), sort_keys=True), flush=True)
            except OSError as exc:
                print(f"error: {errno.errorcode[exc.errno]}", flush=True)
    elif name == "detach":
        call_ranks("detach", arg, flags=flux.constants.FLUX_RPC_NORESPONSE)
    elif name == "kill":
        flux.job.kill(h, jobid, signal.Signals["SIG" + arg])
    elif name == "sleep":
        time.sleep(float(arg))
    elif name == "rawattach":
        flags = flux.constants.FLUX_RPC_STREAMING
        show(gather(call("attach", {"ranks": arg}, flags)))
    elif name == "rawstream":
        method, _, payload = arg.partition(":")
        flags = flux.constants.FLUX_RPC_STREAMING
        gather(call(method, json.loads(payload), flags))
    elif name == "raw":
        method, _, payload = arg.partition(":")
        gather(call(method, json.loads(payload)))
    else:
        sys.exit(f"unknown step {step}")
