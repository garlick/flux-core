=============
flux-debug(1)
=============


SYNOPSIS
========

| **flux** *debug* **status** [*--ranks=IDSET*] *JOBID*
| **flux** *debug* **stackdump** [*--keep*] [*--ranks=IDSET*] *JOBID*
| **flux** *debug* **attach** [*--ranks=IDSET*] *JOBID*
| **flux** *debug* **detach** [*--ranks=IDSET*] *JOBID*
| **flux** *debug* **interrupt** [*--ranks=IDSET*] *JOBID*
| **flux** *debug* **cont** [*--ranks=IDSET*] *JOBID*
| **flux** *debug* **exec** *--mi=COMMAND* [*--timeout=SEC*] [*--ranks=IDSET*] *JOBID*


DESCRIPTION
===========

.. program:: flux debug

:program:`flux debug` is a minimal reference front end for the node-local gdb
debug service that each Flux job shell provides. It attaches a gdb instance per
local task of a running job and drives it with gdb/MI commands, reporting
**unreduced, per-rank** results.

This is an early, non-scaled tool intended for small jobs or small targeted
rank subsets. It talks directly to each shell's ``debug-local.*`` service; a
scalable tree-based transport is future work. Results and behavior follow the
node-local debugger protocol.

.. note::
   Attaching requires that the system permit :func:`ptrace` of the job's
   tasks. On typical compute nodes (``ptrace_scope=0``) this works with no
   special setup; on hardened hosts (``ptrace_scope=1``) attach may be denied.

Most commands accept a target job and an optional rank selection.


COMMANDS
========

.. option:: status

   Show, per task, whether a debugger is attached and its state
   (``stopped``, ``running``, or ``unresponsive``).

.. option:: stackdump

   Attach (if needed), collect a backtrace (``-stack-list-frames``) from each
   targeted task, print it per rank, and detach again unless :option:`--keep`
   is given. This briefly stops running tasks while the backtrace is taken.

.. option:: attach

   Attach a gdb instance to each targeted task and report the resulting state.

.. option:: detach

   Detach the debugger from each targeted task; the kernel resumes the task.

.. option:: interrupt

   Stop each targeted running task (``-exec-interrupt``).

.. option:: cont

   Continue each targeted stopped task (``-exec-continue``).

.. option:: exec

   Issue a raw gdb/MI command (see :option:`--mi`) to each targeted task and
   print the per-rank result. This exposes the full MI surface, e.g. setting
   breakpoints (``-break-insert``), stepping (``-exec-step``), or evaluating
   expressions (``-data-evaluate-expression``).


OPTIONS
=======

.. option:: --ranks=IDSET

   Target the given task ranks, as an RFC 22 idset (e.g. ``0-3``, ``0,2``), or
   ``all`` for every task. The default is ``all``.

.. option:: --json

   Print the raw per-rank JSON returned by the service instead of a formatted
   table.

.. option:: --keep

   (``stackdump`` only) Leave tasks attached after collecting backtraces
   instead of detaching.

.. option:: --mi=COMMAND

   (``exec`` only) The gdb/MI command to issue, e.g. ``-break-insert main``.

.. option:: --timeout=SEC

   (``exec`` only) Per-command timeout in seconds; ``0`` (the default) means no
   timeout. A task whose command times out is reported ``unresponsive``.


EXAMPLES
========

Show which tasks of a job are attached::

   $ flux debug status ƒABC123

Collect a backtrace from every task of a hung job::

   $ flux debug stackdump ƒABC123

Set a breakpoint on ``main`` in ranks 0-3, then let them run to it::

   $ flux debug attach --ranks=0-3 ƒABC123
   $ flux debug exec --ranks=0-3 --mi='-break-insert main' ƒABC123
   $ flux debug cont --ranks=0-3 ƒABC123


RESOURCES
=========

.. include:: common/resources.rst
