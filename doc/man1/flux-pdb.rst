.. flux-help-description: debug the tasks of a running job
.. flux-help-section: jobs

===========
flux-pdb(1)
===========


SYNOPSIS
========

| **flux** **pdb** *JOBID*
| **flux** **pdb** **stackdump** [*OPTIONS*] [*-t SECONDS*] [*-T PATTERNS*] *JOBID*
| **flux** **pdb** **status** [*OPTIONS*] *JOBID*


DESCRIPTION
===========

.. program:: flux pdb

:program:`flux pdb` attaches gdb to the tasks of a running job and debugs
them in parallel.  The job shell on each node runs one gdb process per
attached task.

With only a job ID, :program:`flux pdb` reads commands from standard input,
as described in `INTERACTIVE COMMANDS`_.  Tasks attached by the session are
detached when it exits.

Results are printed one line per task, or per group of tasks with identical
results, beginning with the task ranks and their state.  The states are:

attaching
   gdb is attaching to the task.

stopped
   All threads of the task are stopped.  If the task stopped on a signal,
   breakpoint, watchpoint, or step, the reason and location follow, e.g.
   ``stopped: SIGSEGV in foo () at foo.c:42``.

running
   The task is running under gdb.

exited
   The task exited while attached.  The exit code or signal follows.

detaching
   gdb is detaching from the task.

detached
   gdb has detached from the task.

failed
   gdb failed.  An error message follows.


COMMANDS
========

stackdump
   Attach to tasks, print a backtrace of each one, then detach from the
   tasks that were not attached already.

status
   List attached tasks.


INTERACTIVE COMMANDS
====================

Commands apply to the focused tasks, which are initially all tasks.
Results are combined for tasks with identical results.  On a terminal, the
prompt shows the focus, a task that stops or exits is reported when it
happens, and Ctrl-C interrupts the focused tasks.

focus [IDSET|all]
   Show or set the focused tasks.

attach
   Attach gdb to the tasks.  Tasks are stopped once attached.

detach
   Remove breakpoints, detach gdb from the tasks, and resume them.

status
   List attached tasks.

continue
   Continue stopped tasks.  ``c`` is an alias.

interrupt
   Stop running tasks.

thread [NAME|ID|none]
   Show or select the thread used by ``stack``, ``print``, ``locals``, and
   ``console``, by name or gdb thread id.  A name selects the matching
   thread in each task, even if its gdb thread id differs between tasks.
   ``none`` selects each task's current thread.

frame [N]
   Show or select a stack frame of the selected thread.

stack [PATTERNS]
   Print a backtrace of the selected thread, or of each thread with a name
   that matches one of a comma-separated list of glob patterns.  ``bt`` is
   an alias.

print EXPR
   Evaluate an expression in the selected thread and frame.  ``p`` is an
   alias.

locals
   List the local variables of the selected thread and frame.

break LOCATION
   Set a breakpoint.

delete [N...]
   Delete the given breakpoints, or all breakpoints.

console COMMAND
   Run a gdb CLI command, e.g. ``info registers``, in the selected thread
   and frame, and print its output.

mi COMMAND
   Run a gdb/MI command and print the result as JSON.

help [COMMAND]
   List commands, or describe one.

quit
   Exit.  ``q`` and end of file also exit.


OPTIONS
=======

.. option:: -r, --ranks=IDSET

   Select tasks by rank.  The default is all tasks.

.. option:: --reduce

   Print one line for each group of tasks with identical results, with
   ranks in idset form.  Stacks with the same functions are combined, and
   a line number is shown only if it is the same for all tasks in the
   group.  Interactive commands always combine results this way.

.. option:: --json

   Print the results as a JSON array.

.. option:: -t, --timeout=SECONDS

   Fail tasks that do not respond within the timeout.  gdb is killed for
   any task that times out, leaving it in the failed state.

.. option:: -T, --threads=PATTERNS

   Print the stack of each thread with a name that matches one of a
   comma-separated list of :linux:man7:`glob` patterns, instead of the
   current thread.  The output is labeled ``RANK/NAME``.  Threads that
   share a name in one task are distinguished by their gdb thread id, as
   in ``NAME[ID]``.


EXAMPLES
========

Get a backtrace of each task of a job, grouping identical stacks::

   $ flux pdb stackdump --reduce ƒABC123

Get a backtrace of the ``kvs`` module thread on each broker of a Flux
instance running as a job::

   $ flux pdb stackdump --reduce --threads=kvs ƒABC123

Examine the ``kvs`` module thread on each broker of a Flux instance running
as a job, then set a breakpoint and continue::

   $ flux pdb ƒABC123
   pdb[all]> attach
   0-3: stopped
   pdb[all]> thread kvs
   pdb[all]> frame 8
   pdb[all]> print ctx->rank
   0: 0
   1: 1
   2: 2
   3: 3
   pdb[all]> thread none
   pdb[all]> break content_load_completion
   0-3: breakpoint 1
   pdb[all]> c
   0-3: running
   pdb[all]> quit

Print local variables of the current frame of task 7 from a script::

   $ flux pdb ƒABC123 <<EOT
   focus 7
   attach
   locals
   EOT


CAVEATS
=======

gdb must be installed on the nodes where the job runs.

The system must allow the job shell to :linux:man2:`ptrace` the job's tasks.
On systems where ``/proc/sys/kernel/yama/ptrace_scope`` is 1, a task may
allow it with :linux:man2:`prctl` ``PR_SET_PTRACER``.

gdb is detached from all tasks when the job shell sends them a signal that
would terminate them, for example when the job is canceled or reaches its
time limit.  When the job's tasks can no longer be reached, or are no longer
attached, :program:`flux pdb` reports the job exception or exit status.


RESOURCES
=========

.. include:: common/resources.rst


SEE ALSO
========

:man1:`flux-job`, :linux:man1:`gdb`
