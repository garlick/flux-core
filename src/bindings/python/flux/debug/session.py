###############################################################
# Copyright 2026 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
###############################################################

"""A debug session on the tasks of one job (RFC 55)

Session is the simple interface to Engine for a tool that attaches a job,
runs commands on its tasks, and detaches, e.g.::

    with Session(jobid) as session:
        session.attach()
        result = session.backtrace()
"""

import flux
from flux.debug.engine import Engine
from flux.debug.job import wait_for_start
from flux.idset import IDset


class Session:
    """Attach the tasks of jobid with an Engine, which runs in a thread of
    its own.  timeout bounds the wait for the tasks to start, and for each
    request.  Engine keyword arguments, e.g. notify, are passed through.
    Leaving the context detaches the tasks and stops the engine.
    """

    def __init__(self, jobid, timeout=None, wait=False, report=None, **kwargs):
        self.jobid = jobid
        self.timeout = timeout
        if wait:
            wait_for_start(flux.Flux(), jobid, timeout, report or (lambda x: None))
        self.engine = Engine(jobid, timeout, **kwargs)
        self.engine.start()
        self.engine.ready.wait()
        if self.engine.error:
            raise self.engine.error

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()

    def attach(self, ranks="all"):
        """Attach ranks, which stops them.  Return the attach results, one
        per rank.
        """
        return self.engine.call(self.engine.attach, ranks)

    def command(self, mi, ranks="all", combine=False):
        """Run MI command mi on the attached tasks in ranks.  Return the
        results, combined if combine is true, otherwise one per rank.
        """
        return self.engine.sync(self.engine.command, ranks, mi, self.timeout, combine)

    def backtrace(self, ranks="all", threads=None):
        """Get the stacks of the selected threads of the attached tasks in
        ranks, as a gdbmi.backtrace response merged over the job shells.
        """
        return self.engine.sync(self.engine.backtrace, ranks, threads, self.timeout)

    def shell_rank(self, rank):
        """Return the broker rank and host of the job shell of task rank"""
        for shell in self.engine.shells:
            if rank in shell.tasks:
                return shell.rank, shell.host
        raise ValueError(f"task {rank} is not a task of the job")

    def detach(self, ranks="all"):
        """Detach the attached tasks in ranks.  Return the results."""
        owned = self.engine.owned(ranks)
        if not owned:
            return []
        return self.engine.call(self.engine.detach, str(IDset(owned)))

    def close(self):
        """Detach all attached tasks and stop the engine"""
        if self.engine:
            try:
                self.detach()
            finally:
                self.engine.stop()
                self.engine = None
