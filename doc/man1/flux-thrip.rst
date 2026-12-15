.. flux-help-description: Trace, Halt, and Resume in Parallel
.. flux-help-section: jobs

=============
flux-thrip(1)
=============


SYNOPSIS
========

**flux** **thrip** [*OPTIONS*]

**flux** **thrip** [*OPTIONS*] **attach** *JOBID*

**flux** **thrip** [*OPTIONS*] **load** [*RUN-OPTIONS*] *COMMAND* [*ARGS...*]

**flux** **thrip** [*OPTIONS*] **run** [*RUN-OPTIONS*] *COMMAND* [*ARGS...*]


DESCRIPTION
===========

.. program:: flux thrip

:program:`flux thrip` attaches gdb to the tasks of a job and debugs them in
parallel.  The job shell on each node runs one gdb process per attached
task.  It reads commands from standard input, as described in
`COMMANDS`_.

**attach**, **load**, and **run** start the session with that command, as
if it were the first command read.  **attach** attaches the tasks of a job.
**load** launches a job of *COMMAND* with the options of :man1:`flux-run`,
and attaches its tasks stopped before they run.  **run** does the same,
then starts the tasks.  With none of them, the session starts with no job.
See `JOBS`_.

To print the stacks of a job's tasks, or write their core files, without a
session, see :program:`flux job backtrace` and :program:`flux job gcore` in
:man1:`flux-job`.  To debug a job with a debugger that uses the MPIR process
acquisition interface [MPIR]_, such as TotalView, see
:option:`flux job attach --debug`.

Results are printed one line per group of tasks with identical results,
beginning with the task ranks and their state.  The states are those of
:doc:`RFC 55 <rfc:spec_55>`, plus ``unknown``:

stopped
   All threads of the task are stopped.  If the task stopped on a signal,
   breakpoint, watchpoint, barrier, or step, the reason and location
   follow, e.g. ``stopped: SIGSEGV in foo () at foo.c:42``.

stopped/held
   The task is stopped at a barrier, and is not resumed until all tasks of
   the barrier reach it.

running
   The task is running under gdb.

exited
   The task exited while attached.  The exit code or signal follows.

detached
   gdb is not attached to the task.  If the job shell detached gdb because
   the tasks are being sent a signal, e.g. when the job is canceled, the
   signal follows, e.g. ``detached: tasks are being sent SIGTERM``.

failed
   gdb failed.  An error message follows.

unknown
   The job shell of the task did not respond, or refused the request.


OPTIONS
=======

.. option:: -t, --timeout=DURATION

   Fail if the tasks have not started within DURATION.  Treat a job shell
   that does not respond to a request within DURATION as failed for its
   tasks.  DURATION is in
   FSD (a floating point value with optional suffix ``s`` for seconds,
   ``m`` for minutes, ``h`` for hours, or ``d`` for days).

.. option:: -L, --color[=WHEN]

   .. include:: common/color.rst


JOBS
====

A session debugs one job at a time: the last job given to ``attach``, or
launched by ``load`` or ``run``.  Another job replaces it only when no
tasks are attached, after ``detach`` or ``kill``, or when the tasks of a
launched job have not yet run.

``attach JOBID`` waits for the tasks of the job to start, and says so if
the job is pending.  Ctrl-C stops waiting.  ``detach`` detaches gdb from
the tasks and resumes them, and the job is otherwise unaffected.

A job launched by the session runs with the options of :man1:`flux-run`
and the shell options ``stop-tasks-in-exec`` and ``exit-timeout=none``.
Its tasks stop before they run, and the session attaches them.  Its
output and errors are printed as :man1:`flux-run` prints them.  The session
cancels the job on ``kill`` of all of its tasks, and when it exits while
tasks are attached.  A launched job that is detached runs on its own.  If
the session is killed, the job remains, its tasks stopped, until it is
canceled or reaches its time limit.

With ``exit-timeout=none``, a task that exits or is killed does not end
the job.  A job with an exit-timeout ends when it expires after the first
task exits, as described in :man1:`flux-shell`.

The job shell detaches gdb from all tasks when it sends them a signal
that would terminate them, for example when the job is canceled or
reaches its time limit.  The tasks are reported as ``detached``.


COMMANDS
========

The commands are those of the High Performance Debugging Forum's HPD
Version 1 command interface for parallel debuggers [HPD]_, with the
exceptions in `HPD DIFFERENCES`_.  Tasks are debugged as processes, in the
terms of the standard.  ``thread``, ``frame``, ``locals``, ``gdb``, and
``mi`` are not part of the standard.

Commands apply to the focused tasks, which are initially all tasks.  A
command may begin with a set that applies to that command only, e.g.
``[0:3] print x``.  A set, in brackets or not, is ``all``, a name, or a
list of task ranks and ranges, e.g. ``[0:3,5]`` or ``0-3,5``.  An item of
the list may also select threads by gdb thread id, as TASK.THREAD, where
either may be ``*``, e.g. ``[1.2]``, ``[*.1]``, ``[0:3.*]``, or
``[1.2:4]``, threads 2 through 4 of task 1.  ``print``, ``locals``,
``where``, ``step``, and ``gdb`` apply to the selected threads; other
commands apply to their tasks.

The names are ``all``, the names given by ``defset``, ``exec(NAME)``, the
attached tasks running the executable NAME, a path or its base name, and
the state sets: ``stopped``, ``running``, and ``exited``, the attached
tasks in that state, and ``held`` and ``runnable``, the stopped tasks that
are and are not held at a barrier.

A set is evaluated each time it is used, so ``focus [stopped]`` follows
the tasks that are stopped.  A set that begins with ``!`` is evaluated
once, when it is given, e.g. ``focus [!stopped]`` or
``defset first [!stopped]``.

On a terminal, the prompt shows the focus, a task that stops or exits is
reported when it happens, and Ctrl-C halts the focused tasks.  A command
may be abbreviated to any prefix that names only that command, e.g.
``whe`` for ``where``.  The aliases shown in parentheses are not
abbreviations, and take precedence.  A line that ends with ``\`` continues
on the next line.  A line that begins with ``#`` is ignored.  At startup,
the commands in ``.hpdinit`` in the current directory, or if there is
none, in the home directory, are run.

focus [SET]
   Show or set the focused tasks.

defset NAME SET
   Name a set, e.g. ``defset left [0:7]``.  The name may then be used
   wherever a set is, e.g. ``[left] where``.

undefset NAME...|-all
   Remove set names.

viewset [NAME...]
   Show the members of named sets, and the set they are evaluated from.
   With no names, show every set, including ``all`` and the state sets.

whichsets [SET]
   For each task of SET, or of the focus, list the named sets that contain
   it.

attach [JOBID]
   Attach gdb to the tasks.  The tasks are stopped once all of them are
   attached.  With JOBID, first make that job the job of the session, as
   described in `JOBS`_, e.g. ``attach ƒABC123`` or ``[0-3] attach
   ƒABC123``.

detach
   Detach gdb from the tasks and resume them, which removes their
   breakpoints.  This includes the tasks of a job that the session
   launched.  Actionpoints are kept, and are set again by **load** and
   **run**.

load EXECUTABLE [-copies N]
   Launch a job of N tasks (default 1) of EXECUTABLE, found in
   EXECUTABLE_PATH, and attach to them before they run.  The actionpoints
   of the session are set on their trigger sets.  See `JOBS`_.

load [RUN-OPTIONS] COMMAND [ARGS...]
   Like ``load``, with the options of :man1:`flux-run`, e.g.
   ``load -N2 -n8 ./app input``.

run [ARGS...] [<IN] [>OUT] [2>ERR]
   Start all tasks of the loaded program.  Right after ``load``, this is
   ``go`` on all tasks.  If the tasks have run, or with ARGS or
   redirection, first ``load`` the program again, with ARGS in place of
   its arguments, then start the tasks.  The program is the one given to
   the last ``load``; ``run`` does not take a new one.  Redirection is that
   of :option:`flux run --input`, :option:`flux run --output`, and
   :option:`flux run --error`.  The output of the tasks is printed as it
   arrives.

kill
   Kill the tasks.  If they are all of the tasks of a job that the session
   launched, cancel the job.

proginput [TEXT|-eof]
   Send the lines that follow to the standard input of the tasks, until
   Ctrl-C, or end of file, which closes it.  With TEXT, send that line.
   With ``-eof``, close it.  The job must not read its input from a file.

status [-mpi]
   List attached tasks.  With ``-mpi``, list each task with its state,
   host, process id, and executable.  The MPI rank of a task is its task
   rank.

go
   Resume stopped tasks.

cont (continue, c) [-waitany]
   Resume stopped tasks, then wait until all of them stop or exit.  With
   ``-waitany``, wait until any of them stops or exits.  Ctrl-C halts the
   tasks.

wait [-waitany]
   Wait until all running tasks stop or exit, or with ``-waitany``, until
   any of them does.

halt (interrupt)
   Stop running tasks.

step (s) [N] [-over|-finish]
   Run the selected thread of the stopped tasks to the next source line,
   or N lines on, entering called functions, then wait until the tasks
   stop.  With ``-over``, step over called functions.  With ``-finish``, run until the
   selected frame returns.  In all-stop mode, the other threads of each
   task run during the step.

next (n)
   Same as ``step -over``.

finish
   Same as ``step -finish``.

thread [NAME|ID|none]
   Show or select the thread used by ``where``, ``print``, ``locals``,
   ``step``, and ``gdb``, by name or gdb thread id, unless the set selects
   threads.  A name selects the matching
   thread in each task, even if its gdb thread id differs between tasks.
   ``none`` selects each task's current thread, and ``where`` prints every
   thread.

up [N]
   Select the frame N levels up the stack of the selected thread, toward
   ``main()``.  N defaults to 1.

down [N]
   Select the frame N levels down the stack of the selected thread.  N
   defaults to 1.

frame [N]
   Show or select a stack frame of the selected thread.

where (backtrace, bt, stack) [N|-all] [-args] [-threads LIST] [-tree]
   Print the innermost N frames of the stacks of the selected thread, or
   of every thread if none is selected, or all frames with ``-all``.  N
   defaults to MAX_LEVELS.  With ``-args``, print the arguments of each
   frame of the selected thread, or of the current thread; ``-args``
   cannot be combined with ``-threads`` or ``-tree``.  With
   ``-threads``, print the stacks of the threads in
   a comma-separated LIST of gdb thread ids and :linux:man7:`glob`
   patterns that match thread names.  With ``-tree``, merge all frames of
   the stacks into a call tree.  Stacks are combined, labeled, and merged
   as by :program:`flux job backtrace` and its :option:`--tree
   <flux job backtrace --tree>` option.

print (p) EXPR [-name] [-index] [-format SPEC]
   Evaluate an expression in the selected thread and frame.  With
   ``-name``, print the expression before its value.  With ``-index``,
   print the index of each array element.  ``-format`` prints the value as
   SPEC, one of ``f`` or ``e`` (floating point), ``d`` (decimal), ``x``
   (hexadecimal), ``o`` (octal), ``b`` (binary), ``u`` (unsigned), ``l``
   (decimal), ``c`` (character), or ``s`` (string).  A field width may
   follow, and for ``f`` and ``e``, ``.`` and a number of digits, e.g.
   ``d8`` or ``f7.2``.

assign TARGET VALUE [-force]
   Set a scalar variable, e.g. ``assign x 3``.  Unless ``-force`` is
   given, or ERROR_CHECKS is MIN, TARGET must have the same type in each
   task.

what NAME [-all]
   Show the type of a name in the selected thread and frame, and where it
   is stored.  With ``-all``, also list the variables and functions of
   that name in every scope.

list [LOCATION|$EXEC] [-length [-]N]
   List source lines of the lowest stopped task of the set.  With no
   location, list the lines after those last listed, or around the
   selected frame if none were.  LOCATION is a line, ``FILE:LINE``,
   ``#FILE#LINE``, or a function, whose lines are listed from its start.
   ``$EXEC`` lists the lines around the selected frame.  N defaults to
   MAX_LIST.  A negative length lists the lines before.

locals
   List the local variables of the selected thread and frame.

Breakpoints, watchpoints, and barriers are actionpoints.  They are set on
the focused tasks, and numbered from 1 across the job, in the order they
are set.  A task stops only itself when it triggers an actionpoint, unless
the actionpoint has a stop set: ``-stop SET`` halts the running tasks of
SET too, e.g. ``-stop [all]``.  A state set in SET is evaluated when the
actionpoint triggers.

break LOCATION [-count N] [-stop SET] [-if CONDITION]
   Set a breakpoint.  With ``-count``, tasks stop at the Nth time they
   reach it, and each time after.  With ``-if``, tasks stop only if
   CONDITION, an expression in the program's language, is true.  ``-if``
   must come last.

barrier LOCATION [-stop SET]
   Set a barrier.  A task that reaches it is held: it stops, and is not
   resumed by ``go``, ``cont``, or ``step``.  When every attached task of
   the barrier is held, the barrier is satisfied: it is reported, its tasks
   are released, and the stop set is halted.  A breakpoint at the same
   location is reported with the barrier.  Deleting or disabling a barrier
   releases its tasks.

watch EXPR [-read|-access] [-stop SET] [-if CONDITION]
   Set a watchpoint, which stops tasks when EXPR is written, or with
   ``-read``, read, or with ``-access``, read or written.  The stop shows
   the old and new value, or the value read.  With ``-if``, tasks stop only
   if CONDITION is true.  ``-if`` must come last.  A watchpoint on a local
   variable is deleted when its frame returns.

actions [LIST|-enabled|-disabled|-break|-watch|-barrier]
   List actionpoints, or those in a comma-separated list of numbers, or
   those that are enabled or disabled, or those of one kind.  A breakpoint
   set with ``gdb`` or ``mi`` is listed with its gdb number, e.g.
   ``gdb 3``, and cannot be selected by number.

delete LIST|-all|-enabled|-disabled|-break|-watch|-barrier
   Delete actionpoints, selected as for ``actions``.  ``-all`` selects all
   of them.

disable LIST|-all|-break|-watch|-barrier
   Disable actionpoints.

enable LIST|-all|-break|-watch|-barrier
   Enable actionpoints.

export FILE [LIST|-enabled|-disabled|-break|-watch|-barrier]
   Write the commands that set the actionpoints, selected as for
   ``actions``, to FILE.  Each command is prefixed with the focus it was
   set on.

input FILE
   Run the commands in FILE.

alias [NAME [COMMANDS]]
   Show aliases, or define NAME to run COMMANDS, separated by ``;``, e.g.
   ``alias ss "step; where 1"``.  A set prefix on ``alias`` applies to each
   of the commands.  Words after NAME are added to the last command.

unalias NAME...|-all
   Remove aliases.

history [N]
   List the last N commands, numbered.  ``!!`` runs the last command
   again, ``!N`` command N, ``!-N`` the Nth command from the end (``!-1``
   is the last), and ``!TEXT`` the last command that begins with TEXT.

set [VAR [= VALUE]]
   Show debugger variables, or set one.  The variables are:

   PROMPT
      The prompt, where ``$PTSET`` is replaced by the focus.  Default
      ``thrip[$PTSET]>``.

   MAX_PROMPT
      The width of the focus in the prompt.  Default 40.

   MAX_LEVELS, MAX_LIST, MAX_HISTORY
      The default number of frames printed by ``where``, of lines listed
      by ``list``, and of commands kept by ``history``.  Default 20.

   SOURCE_PATH
      Directories, separated by ``:``, in which gdb looks for source files,
      before its default path.  ``$SOURCE_PATH`` is replaced by the current
      value.

   EVENT_INTERRUPT
      If OFF, a task that stops while a command is being typed is reported
      after the command.  Default ON.

   EXECUTABLE_PATH
      Directories, separated by ``:``, in which ``load`` looks for an
      executable named without ``/``.  ``$PATH`` is replaced by the
      ``PATH`` environment variable.  Default ``./:$PATH``.

   ERROR_CHECKS
      MIN, NORMAL, or MAX.  Default NORMAL.

   MODE, START_MODEL, STOP_MODEL, VERBOSE
      Accepted for compatibility with the standard.

unset VAR...|-all
   Restore the default value of debugger variables.

log [FILE [-quiet] [-input|-output]]
   Copy commands and their output to FILE, or with ``-input``, only
   commands, or with ``-output``, only output.  With ``-quiet``, print only
   errors and warnings on the terminal.  With no FILE, list the logs.

log FILE -off
   Stop logging to FILE.

info
   Show the debugger environment.

gdb COMMAND
   Run a gdb CLI command, e.g. ``info registers``, in the selected thread
   and frame, and print its output.

mi COMMAND
   Run a gdb/MI command and print the result as JSON.

help [COMMAND]
   List commands, and how to apply one to a set of tasks, or describe one.

quit (exit, q)
   Exit.  Attached tasks are detached, or if the session launched their
   job, it is canceled.  End of file also exits.


HPD DIFFERENCES
===============

Since gdb stops every thread of a task when one stops, threads cannot be
stopped or resumed alone, and ``-stop []`` is not supported.  START_MODEL
and STOP_MODEL are ALL.

``attach`` attaches the tasks of the set, or of a job named by its jobid,
rather than processes named by executable and process id.  ``load``
launches a new job rather than adding processes to the session, and a
session debugs one job at a time, as described in `JOBS`_.  A restart by
``run`` requires ``kill`` or ``detach`` first, rather than prompting.
``run`` applies to all tasks of the job.  ``core`` is not supported.

A watchpoint on a local variable is deleted when its frame returns.
``watch -length`` is not supported.  ``-read``, ``-access``, and ``-if``
on ``watch`` are extensions.

Qualified names in expressions follow gdb, e.g. ``'file.c'::func::x``.


EXAMPLES
========

Examine the ``kvs`` module thread on each broker of a Flux instance running
as a job, then set a breakpoint and continue.  Resume the brokers before
their heartbeat timeout expires, as described in `CAVEATS`_::

   $ flux thrip attach ƒABC123
   0-3: stopped
   thrip[all]> thread kvs
   thread: kvs
   thrip[all]> frame 8
   frame: 8
   thrip[all]> print ctx->rank
   0: 0
   1: 1
   2: 2
   3: 3
   thrip[all]> thread none
   thread: current
   thrip[all]> break content_load_completion
   0-3: breakpoint 1
   thrip[all]> go
   0-3: running
   thrip[all]> quit

Debug a job from the start: submit it with tasks stopped in ``exec()``,
then attach, set a breakpoint on ``main``, and continue::

   $ flux submit -N2 -n4 -o stop-tasks-in-exec ./app
   ƒABC123
   $ flux thrip attach ƒABC123
   job ƒABC123 is pending, waiting for it to start
   job ƒABC123 started, waiting for its tasks
   0-3: stopped
   thrip[all]> break main
   0-3: breakpoint 1
   thrip[all]> cont
   0-3: stopped: breakpoint 1 in main () at app.c:12
   thrip[all]> [0] where 1
   0 [thread 1]:
     #0 main at app.c:12

Launch a job of 4 tasks on 2 nodes, stop each task at ``solve()``, and
restart the job with a different argument::

   $ flux thrip load -N2 -n4 ./app small.in
   ./app: job ƒABC123, 4 tasks loaded
   thrip[all]> break solve
   0-3: breakpoint 1
   thrip[all]> run
   thrip[all]> wait
   0-3: stopped: breakpoint 1 in solve () at app.c:42
   thrip[all]> run large.in
   error: tasks of job ƒABC123 are attached, see 'detach' or 'kill'
   thrip[all]> kill
   thrip[all]> run large.in
   ./app: job ƒDEF456, 4 tasks loaded
   0-3: breakpoint 1
   thrip[all]> wait
   0-3: stopped: breakpoint 1 in solve () at app.c:42

Print local variables of the current frame of task 7 from a script::

   $ flux thrip <<EOT
   [7] attach ƒABC123
   [7] locals
   EOT


CAVEATS
=======

Only jobs of the instance owner can be debugged.

gdb must be installed on the nodes where the job runs.

The system must allow the job shell to :linux:man2:`ptrace` the job's tasks.
On systems where ``/proc/sys/kernel/yama/ptrace_scope`` is 1, a task may
allow it with :linux:man2:`prctl` ``PR_SET_PTRACER``.

Tasks stopped under gdb cannot respond to their peers, so a timeout of the
program may expire while they are stopped, and take effect when they
resume.  For example, the brokers of a Flux instance running as a job
disconnect from each other when they resume if they were stopped longer
than the heartbeat timeout, 5m by default, which ends the instance.  See
:man5:`flux-config-heartbeat`.


REFERENCES
==========

.. [HPD] High Performance Debugging Forum: *HPD Version 1 Standard: Command
   Interface for Parallel Debuggers*, Revision 2.1 (1998).
   https://web.archive.org/web/20010702151435/http://www.ptools.org/hpdf/draft/

.. [MPIR] MPI Forum: *The MPIR Process Acquisition Interface*, Version 1.1
   (2018).  https://www.mpi-forum.org/docs/mpir-specification-03-01-2018.pdf


RESOURCES
=========

.. include:: common/resources.rst


FLUX RFC
========

:doc:`rfc:spec_55`


SEE ALSO
========

:man1:`flux-job`, :man7:`flux-shell-options`, :linux:man1:`gdb`
