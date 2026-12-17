###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""A client of the RFC 55 job shell debug service

Engine owns a Flux handle and runs its reactor in a thread of its own.
"""

import errno
import os
import queue
import threading
import time

import flux
import flux.constants
from flux.debug.job import wait_for_start
from flux.debug.results import ATTACHED, expand, sort_key
from flux.debug.stacks import merge_backtrace
from flux.idset import IDset
from flux.job import job_kvs_lookup, output_event_watch_async
from flux.resource import ResourceSet


def taskmap_tasks(taskmap):
    """Return a list of the task ranks of each node of an RFC 34 taskmap"""
    blocks = taskmap["map"] if isinstance(taskmap, dict) else taskmap
    nnodes = max((b[0] + b[1] for b in blocks), default=0)
    tasks = [[] for _ in range(nnodes)]
    rank = 0
    for nodeid, count, ppn, repeat in blocks:
        for _ in range(repeat):
            for node in range(nodeid, nodeid + count):
                tasks[node].extend(range(rank, rank + ppn))
                rank += ppn
    return tasks


class Shell:
    """A job shell, with the task ranks it runs"""

    def __init__(self, rank, host, tasks):
        self.rank = rank
        self.host = host
        self.tasks = IDset(tasks)


class Engine(threading.Thread):
    """Own the Flux handle and run its reactor in a thread of its own.

    The handle is used only in this thread.  Other threads run code here
    with call() or sync(), and are told of target state changes through
    the 'notify' callback.

    Methods that take a 'done' argument run in the engine thread, and pass
    their value to done().  Run them with call().  Methods marked as such
    run in any thread.

    Keyword arguments, all optional:
      notify     called with each result that reports a change of a target
                 that no command waits for, or text its debugger wrote
      translate  called with each result as it arrives, and returns it,
                 possibly rewritten
      observe    called with each result, with the engine lock held, and
                 returns lines to report through notify in its place, or
                 None
      output     called with each event of the job's output eventlog
    """

    def __init__(self, jobid, timeout=None, notify=None, **kwargs):
        super().__init__(daemon=True)
        self.jobid = jobid
        self.timeout = timeout
        self.notify = notify or (lambda entry: None)
        self.translate = kwargs.get("translate")
        self.observe = kwargs.get("observe")
        self.output = kwargs.get("output")
        self.jobs = queue.Queue()
        self.rfd, self.wfd = os.pipe()
        self.ready = threading.Event()
        self.error = None
        self.cond = threading.Condition()
        self.states = {}  # rank -> latest result of a target this session owns
        self.resuming = set()  # ranks resumed whose running event is pending
        self.streams = set()
        self.waiting = []  # (ranks, done) of detaches in progress
        self.output_done = threading.Event()  # the output eventlog ended
        self.quiet = False  # report only output, e.g. after a cancel

    # Run in the engine thread

    def run(self):
        try:
            self.handle = flux.Flux()
            self.setup()
        except Exception as exc:  # pylint: disable=broad-except
            self.error = exc
            self.ready.set()
            return
        watcher = self.handle.fd_watcher_create(
            self.rfd, self.dispatch, events=flux.constants.FLUX_POLLIN
        )
        watcher.start()
        if self.output:
            output_event_watch_async(self.handle, self.jobid).then(self.output_cb)
        self.ready.set()
        try:
            self.handle.reactor_run()
        except Exception as exc:  # pylint: disable=broad-except
            self.error = exc
        finally:
            self.fail_calls(self.error or RuntimeError("the engine stopped"))
            watcher.stop()
            self.handle = None
            os.close(self.rfd)
            os.close(self.wfd)
            self.rfd = self.wfd = -1

    def fail_calls(self, exc):
        """Fail every call that is queued"""
        while not self.jobs.empty():
            _, done = self.jobs.get()
            done(exc=exc)

    def output_cb(self, future):
        try:
            event = future.get_event()
        except OSError:
            event = None
        if event is None:
            self.output_done.set()
        elif event.name == "data" or not self.quiet:
            self.output(event)

    def setup(self):
        """Get the shell service name and the taskmap from the job's exec
        eventlog (RFC 50), waiting for the shell.start event, and the job
        shell ranks from R, as in RFC 55 Implementation.
        """
        init, start = wait_for_start(
            self.handle, self.jobid, self.timeout, lambda msg: None
        )
        self.service = init.context["service"]
        self.leader = init.context.get("leader-rank", 0)
        self.version = self.handle.attr_get("version")
        R = job_kvs_lookup(self.handle, self.jobid, keys=["R"], decode=False)["R"]
        rset = ResourceSet(R)
        ranks = list(rset.ranks)
        hosts = list(rset.nodelist)
        nodes = taskmap_tasks(start.context["taskmap"])
        if len(nodes) != len(ranks):
            raise ValueError("the taskmap does not match R")
        self.shells = [
            Shell(ranks[i], hosts[i], tasks) for i, tasks in enumerate(nodes) if tasks
        ]

    def stdin(self, data, eof, done):
        """Send data to the standard input of all tasks, as RFC 24 data.
        Fail with ENOSYS if the job reads its input from a file, or EPIPE if
        the input of the tasks is closed.
        """
        payload = {"stream": "stdin", "rank": "all"}
        if data:
            payload["data"] = data
        if eof:
            payload["eof"] = True
        # the shell input service of src/shell/input/service.c
        topic = f"{self.service}.stdin"
        future = self.handle.rpc(topic, payload, nodeid=self.leader)

        def then(future):
            try:
                future.get()
                done()
            except OSError as exc:
                done(exc=exc)

        future.then(then)

    def all_tasks(self):
        """Return the task ranks of the job, which do not change after setup"""
        ids = IDset()
        for shell in self.shells:
            ids.add(shell.tasks)
        return ids

    def dispatch(self, handle, watcher, fd, revents, args):
        os.read(self.rfd, 1)
        func, done = self.jobs.get()
        try:
            func(done)
        except Exception as exc:  # pylint: disable=broad-except
            done(exc=exc)

    def lost(self, shell, exc):
        """Return a message for a shell that failed a request"""
        if exc.errno == errno.EPERM:
            return "the job refused the request (only jobs of the instance owner can be debugged)"
        if exc.errno == errno.ENOSYS:
            what = "the job shell is not running"
        elif exc.errno == errno.ETIMEDOUT:
            what = "no response"
        else:
            what = exc.strerror or os.strerror(exc.errno)
        return f"job shell on {shell.host}: {what}"

    def select(self, ranks):
        """Return (shell, ranks) for each shell that runs a task in ranks"""
        out = []
        for shell in self.shells:
            sel = shell.tasks if ranks == "all" else shell.tasks & IDset(ranks)
            if sel.count() > 0:
                out.append((shell, str(sel)))
        return out

    def rpc(self, method, ranks, payload=None, timeout=None):
        """Send a request to each shell that runs a task in ranks.  Return
        (shell, response) pairs, or (shell, error message) if it failed.
        """
        topic = f"{self.service}.gdbmi.{method}"
        sent = []
        for shell, sel in self.select(ranks):
            body = {"ranks": sel, **(payload or {})}
            sent.append((shell, sel, self.handle.rpc(topic, body, nodeid=shell.rank)))
        deadline = time.monotonic() + timeout if timeout else None
        out = []
        for shell, sel, future in sent:
            try:
                if deadline:
                    future.wait_for(max(deadline - time.monotonic(), 0))
                out.append((shell, sel, future.get()))
            except OSError as exc:
                out.append((shell, sel, self.lost(shell, exc)))
        return out

    def results(self, method, ranks, payload=None, timeout=None):
        """Gather the results of a request that selects tasks.  A job shell
        that failed the request gets an "unknown" result for each of its
        tasks, with the error.  Results may have ranks in place of rank.
        """
        out = []
        for shell, sel, resp in self.rpc(method, ranks, payload, timeout):
            if isinstance(resp, str):
                out.append({"ranks": sel, "state": "unknown", "error": resp})
            else:
                out.extend(resp["results"])
        return sorted(out, key=sort_key)

    def command(self, ranks, mi, timeout=None, combine=False):
        """Run MI command mi on ranks.  Each job shell combines equal
        results.  Return them combined, with ranks, if combine is true,
        otherwise one per rank.
        """
        payload = {"mi": mi, "combine": True}
        out = self.results("command", ranks, payload, timeout)
        return out if combine else sorted(expand(out), key=sort_key)

    def backtrace(self, ranks, threads=None, timeout=None):
        """Get the stacks of the selected threads of ranks, as a merged
        gdbmi.backtrace response.  A job shell that failed the request gets
        an error entry for its tasks.
        """
        payload = {"threads": threads} if threads else {}
        merged = {"stacks": []}
        for shell, sel, resp in self.rpc("backtrace", ranks, payload, timeout):
            if isinstance(resp, str):
                resp = {"stacks": [{"ranks": sel, "error": resp}]}
            merge_backtrace(merged, resp)
        return merged

    def update(self, entry, first):
        """Record a state change of a target this session owns"""
        if self.translate:
            entry = self.translate(entry)
        if not first and "output" in entry:
            with self.cond:
                rank = entry["rank"]
                if rank in self.states and entry["state"] in ATTACHED:
                    self.states[rank] = {**self.states[rank], "state": entry["state"]}
            self.notify(entry)  # output written while no command was pending
            return
        with self.cond:
            rank = entry["rank"]
            if rank in self.resuming:
                if entry["state"] == "stopped":  # it preceded the resume
                    return
                self.resuming.discard(rank)
            if entry["state"] in ATTACHED or "reason" in entry:
                self.states[rank] = entry  # keep why the shell detached it
            else:
                self.states.pop(rank, None)
            lines = None
            if self.observe and not (first and entry["state"] in ATTACHED):
                lines = self.observe(entry)  # with the lock, an RLock, held
            if lines:  # print before waking a waiting command
                self.notify({"rank": entry["rank"], "lines": lines})
            self.cond.notify_all()
        if lines is None and not first and not self.quiet:
            self.notify(entry)

    def detach(self, ranks, done):
        """Detach the targets in ranks that this session owns, and complete
        with their results once the attach streams report them detached or
        failed.  gdbmi.detach has no response.
        """
        owned = self.owned(ranks)
        topic = f"{self.service}.gdbmi.detach"
        if not owned:
            done([])
            return
        for shell, sel in self.select(str(IDset(owned))):
            self.handle.rpc(
                topic,
                {"ranks": sel},
                nodeid=shell.rank,
                flags=flux.constants.FLUX_RPC_NORESPONSE,
            )
        item = [set(owned), done, None]
        if self.timeout:

            def timer_cb(handle, watcher, revents, args):
                self.check_detached(expired=item)

            item[2] = self.handle.timer_watcher_create(self.timeout, timer_cb)
            item[2].start()
        self.waiting.append(item)
        self.check_detached()

    def check_detached(self, expired=None):
        """Complete the detaches whose targets are no longer owned, or whose
        timeout has expired
        """
        for item in list(self.waiting):
            ranks, done, timer = item
            with self.cond:
                if item is not expired and any(
                    self.states.get(r, {}).get("state") in ATTACHED for r in ranks
                ):
                    continue
                results = []
                for r in sorted(ranks):
                    entry = self.states.get(r, {"rank": r, "state": "detached"})
                    if item is expired and entry["state"] in ATTACHED:
                        entry = {**entry, "error": "no response"}
                    results.append(entry)
            if timer:
                timer.stop()
            self.waiting.remove(item)
            done(results)

    def attach(self, ranks, done):
        """Open a gdbmi.attach stream on each shell, and complete with the
        first response of each one, which follows the attach of every task
        """
        topic = f"{self.service}.gdbmi.attach"
        selected = self.select(ranks)
        pending = {}
        out = []
        timer = None

        if not selected:
            done(exc=OSError(errno.ENOENT, "no tasks were selected"))
            return

        def finish():
            if timer:
                timer.stop()
            done(sorted(out, key=lambda x: x["rank"]))

        def lose(shell, sel, msg):
            out.extend(
                {"rank": rank, "state": "unknown", "error": msg} for rank in IDset(sel)
            )

        def stream_cb(future, shell, sel):
            first = future in pending
            try:
                results = expand(future.get()["results"])
            except OSError as exc:
                self.streams.discard(future)
                if not first and exc.errno != errno.ENODATA:
                    msg = self.lost(shell, exc)
                    with self.cond:  # the shell is lost, with its targets
                        gone = [r for r in IDset(sel) if self.states.pop(r, None)]
                        self.cond.notify_all()
                    for rank in gone:
                        self.notify({"rank": rank, "state": "unknown", "error": msg})
                self.check_detached()
                if first:
                    del pending[future]
                    lose(shell, sel, self.lost(shell, exc))
                    if not pending:
                        finish()
                return
            for entry in results:
                self.update(entry, first)
            self.check_detached()
            future.reset()
            if first:
                del pending[future]
                out.extend(results)
                if not pending:
                    finish()

        def timer_cb(handle, watcher, revents, args):
            for future, (shell, sel) in list(pending.items()):
                lose(shell, sel, f"job shell on {shell.host}: no response")
            pending.clear()
            finish()

        for shell, sel in selected:
            future = self.handle.rpc(
                topic,
                {"ranks": sel, "combine": True},
                nodeid=shell.rank,
                flags=flux.constants.FLUX_RPC_STREAMING,
            )
            pending[future] = (shell, sel)
            self.streams.add(future)
            future.then(stream_cb, shell, sel)
        if self.timeout:
            timer = self.handle.timer_watcher_create(self.timeout, timer_cb)
            timer.start()
        if not pending:
            finish()

    # Run in any thread

    def call(self, func, *args):
        """Run func(*args, done) in the engine thread, and return the value
        it passes to done(), or raise the exception it passes.
        """
        result = {}
        event = threading.Event()

        def done(value=None, exc=None):
            result["value"] = value
            result["exc"] = exc
            event.set()

        if not self.is_alive():
            raise self.error or RuntimeError("the engine stopped")
        self.jobs.put((lambda d: func(*args, d), done))
        os.write(self.wfd, b"x")
        while not event.wait(1):
            if not self.is_alive() and not event.is_set():
                raise self.error or RuntimeError("the engine stopped")
        if result["exc"]:
            raise result["exc"]
        return result["value"]

    def sync(self, func, *args):
        """Run a function that returns its value in the engine thread"""
        return self.call(lambda *a: a[-1](func(*a[:-1])), *args)

    def status(self, ranks):
        """Return the latest results of targets this session owns, and of
        tasks that the job shell detached with a reason
        """
        owned = self.owned(ranks, ATTACHED + ("detached",))
        with self.cond:
            return [self.states[r] for r in owned if r in self.states]

    def owned(self, ranks="all", states=ATTACHED, held=None):
        """Return the ranks of targets this session owns, in ranks.  If held
        is true or false, return only tasks that are or are not held at a
        barrier.
        """
        with self.cond:
            out = [
                r
                for r, e in self.states.items()
                if e["state"] in states and held in (None, "held" in e)
            ]
        if ranks != "all":
            sel = IDset(ranks)
            out = [r for r in out if r in sel]
        return sorted(out)

    def hold(self, rank, number):
        """Hold rank, which is stopped at barrier number"""
        with self.cond:
            entry = self.states.get(rank)
            if entry and entry["state"] == "stopped":
                self.states[rank] = {**entry, "held": number}
                self.cond.notify_all()

    def held(self, number):
        """Return the ranks held at barrier number"""
        with self.cond:
            return sorted(r for r, e in self.states.items() if e.get("held") == number)

    def release(self, number, ranks=None):
        """Release the tasks in ranks (default all) held at barrier number.
        Return their ranks.
        """
        out = []
        with self.cond:
            for rank, entry in list(self.states.items()):
                if entry.get("held") == number and (ranks is None or rank in ranks):
                    self.states[rank] = {k: v for k, v in entry.items() if k != "held"}
                    out.append(rank)
            self.cond.notify_all()
        return sorted(out)

    def interrupt(self, ranks):
        """Interrupt ranks without waiting.  Their stops are reported on the
        attach streams.  Call only in the engine thread.
        """
        topic = f"{self.service}.gdbmi.command"

        def ignore(future):
            try:
                future.get()
            except OSError:
                pass

        for shell, sel in self.select(ranks):
            body = {"ranks": sel, "mi": "-exec-interrupt", "combine": True}
            self.handle.rpc(topic, body, nodeid=shell.rank).then(ignore)

    def resume(self, ranks, mi, timeout, done):
        """Continue ranks with mi, e.g. -exec-continue.  The response is
        handled here, in the engine thread, before the stream messages that
        follow it.  A stop that preceded the resume may still be queued, so
        a stop is ignored until the stream reports that the target is
        running.
        """
        results = self.command(ranks, mi, timeout)
        resumed = [
            x["rank"]
            for x in results
            if "error" not in x and x.get("class") == "running"
        ]
        with self.cond:
            for rank in resumed:
                if rank in self.states:
                    self.states[rank] = {"rank": rank, "state": "running"}
                    self.resuming.add(rank)
        done(results)

    def wait(self, ranks, any_rank=False, busy=("running",)):
        """Wait until all (or any) of ranks are not in a state in busy.
        Return their latest results.
        """

        def settled(rank):
            entry = self.states.get(rank)
            return not entry or entry["state"] not in busy

        test = any if any_rank else all
        with self.cond:
            while ranks and not test(settled(r) for r in ranks):
                self.cond.wait(0.5)
            return [
                self.states.get(rank, {"rank": rank, "state": "detached"})
                for rank in ranks
            ]

    def stop(self):
        self.call(lambda done: (self.handle.reactor_stop(), done()))
