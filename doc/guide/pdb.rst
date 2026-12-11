.. _pdb:

#################
Parallel Debugger
#################

.. default-domain:: c

The job shell ``debug`` builtin attaches gdb to local tasks on request and
runs gdb/MI commands on them.  :man1:`flux-pdb` is its command line client.
The code is in ``src/shell/debug/``:

``mi_parse.c``
   Parses one line of gdb/MI output.

``mi_driver.c``
   Runs one gdb process attached to one task.

``debug_session.c``
   Manages a set of drivers indexed by task rank, and runs operations on
   several of them at once.

``debug.c``
   The shell builtin.  It maps requests to session operations.

The client sends a request to every shell of the job and combines the
responses.

********
Protocol
********

The builtin registers the methods below on the shell service, so that the
topic is :samp:`{service}.debug.{method}`, where *service* is the
``service`` key of the job's ``shell.init`` exec event.  Like other shell
services, only the job owner and the instance owner may make requests.

Every request except ``debug.watch`` has a ``ranks`` key: either ``"all"``
or an RFC 22 idset of task ranks.  Ranks that are not local to the shell
are ignored, as are tasks that have not started.

Every response has a ``results`` key: an array with one object per
selected task.  Each object has ``rank`` and ``state``, and may have
``error``, a string describing why the task's operation failed.  A
``stopped`` or ``exited`` task may have ``reason``, as returned by
:func:`mi_driver_reason`.

``state`` is one of ``attaching``, ``stopped``, ``running``, ``exited``,
``detaching``, ``detached``, or ``failed``.

debug.attach
   Attach gdb to each selected task that is not attached already.  The
   response is sent once each task is ``stopped`` or ``failed``.

debug.detach
   Detach gdb from each selected attached task.  The response is sent once
   each task is ``detached``.

debug.status
   Respond with the state of each selected attached task.

debug.command
   Run an MI command on each selected attached task.  The request has an
   ``mi`` key with the command, e.g. ``"-thread-info"``, and an optional
   ``timeout`` in seconds.  Each result object has ``class``, the MI
   result class (e.g. ``done``, ``running``, ``error``) and ``result``, the
   MI results as a JSON object.  If gdb printed console output before the
   result, ``console`` holds it.  If the command could not be run,
   ``error`` is set instead.

debug.watch
   Stream the state of attached tasks.  The request must have the
   ``FLUX_RPC_STREAMING`` flag and needs no ``ranks`` key.  The first
   response lists every attached task.  Each later response lists a task
   whose state changed to one other than ``attaching`` or ``detaching``.
   The stream ends with ENODATA when the shell exits.  Watch requests do
   not hold a completion reference.

A task with gdb attached is ``stopped`` or ``running``.  The task becomes
``exited`` if it exits while attached.  A task that is ``detached`` or
``failed`` is removed from the session, so the next ``debug.attach`` starts
over.

Requests that need gdb to reply hold a shell completion reference until the
response is sent.

Before the shell signals its tasks, the builtin detaches all of them in its
``shell.kill`` callback and logs a warning.  Requests still pending complete
as the tasks detach.

**************
gdb/MI Parsing
**************

.. c:function:: struct mi_record *mi_parse(const char *line)

   Parse one line of MI output, with or without its trailing newline.
   Returns NULL with ``errno`` set to EPROTO if the line is malformed.

.. c:function:: void mi_record_destroy(struct mi_record *rec)

.. c:enum:: mi_record_type

   .. c:enumerator:: MI_RECORD_RESULT

      ``^class``, the result of a command.

   .. c:enumerator:: MI_RECORD_EXEC

      ``*class``, a change in the target's execution state.

   .. c:enumerator:: MI_RECORD_STATUS

      ``+class``, progress of a slow operation.

   .. c:enumerator:: MI_RECORD_NOTIFY

      ``=class``, other notifications.

   .. c:enumerator:: MI_RECORD_CONSOLE

      ``~"text"``, output for a console.

   .. c:enumerator:: MI_RECORD_TARGET

      ``@"text"``, output from the target.

   .. c:enumerator:: MI_RECORD_LOG

      ``&"text"``, gdb log messages.

   .. c:enumerator:: MI_RECORD_PROMPT

      ``(gdb)``, the end of a group of records.

``mi_record_type()`` returns the record type.

.. c:function:: long mi_record_token(const struct mi_record *rec)

   Return the numeric token that prefixes the record, or -1 if there is none.

.. c:function:: const char *mi_record_class(const struct mi_record *rec)

.. c:function:: json_t *mi_record_results(const struct mi_record *rec)

   Return the class or results of a result, exec, status, or notify record,
   or NULL for other types.  Both are owned by *rec*.

.. c:function:: const char *mi_record_stream(const struct mi_record *rec)

   Return the text of a console, target, or log record, or NULL for other
   types.  The string is owned by *rec*.

MI values map to JSON as follows:

.. list-table::
   :header-rows: 1

   * - MI
     - JSON
   * - ``"c-string"``
     - string
   * - ``{a="1",b="2"}``
     - ``{"a":"1","b":"2"}``
   * - ``["1","2"]``
     - ``["1","2"]``
   * - ``[frame={...},frame={...}]``
     - ``[{"frame":{...}},{"frame":{...}}]``

All MI values are strings, including numbers.  C escapes in strings are
decoded, including octal escapes.  Bytes that do not form valid UTF-8 are
replaced with U+FFFD.

**********
gdb Driver
**********

The driver runs ``gdb --interpreter=mi3`` with ``mi-async`` on.  It writes
each command with a numeric token and matches each reply to its command by
token.  gdb runs in all-stop mode, so execution commands act on every
thread of the task.  gdb 9.1 or newer is required for mi3.

.. c:enum:: mi_driver_state

   .. c:enumerator:: MI_DRIVER_ATTACHING
   .. c:enumerator:: MI_DRIVER_STOPPED
   .. c:enumerator:: MI_DRIVER_RUNNING
   .. c:enumerator:: MI_DRIVER_EXITED

      The task exited.  gdb is still running.

   .. c:enumerator:: MI_DRIVER_DETACHING
   .. c:enumerator:: MI_DRIVER_DETACHED

      gdb has exited.  No further state changes occur.

   .. c:enumerator:: MI_DRIVER_FAILED

      gdb failed or a command timed out.  gdb may still be running, but no
      further state changes occur.

.. code-block:: none

   ATTACHING --> STOPPED <--> RUNNING
                    |            |
                    +-> EXITED <-+
                          |
   any non-terminal ------+--> DETACHING --> DETACHED
   any non-terminal ---------------------------> FAILED

.. c:struct:: mi_driver_ops

   .. c:member:: mi_driver_state_f on_state

      Called on each state change.  Required.

   .. c:member:: mi_driver_async_f on_async

      Called for each exec, status, and notify record.  Optional.

.. c:type:: void (*mi_driver_state_f)(struct mi_driver *d, void *arg)

.. c:type:: void (*mi_driver_async_f)(struct mi_driver *d, const struct mi_record *rec, void *arg)

.. c:type:: void (*mi_driver_result_f)(struct mi_driver *d, const struct mi_record *rec, void *arg)

   Called once with the result record of a command.  If the command did not
   complete, *rec* is NULL and ``errno`` is ETIMEDOUT if the timeout
   expired, or ECONNRESET if gdb exited first.

Records passed to callbacks are valid only during the callback.  Any
callback may call :func:`mi_driver_destroy`.

.. c:function:: struct mi_driver *mi_driver_create(flux_reactor_t *r, pid_t pid, const struct mi_driver_ops *ops, void *arg)

   Start gdb and attach it to *pid*.  The state is
   :enumerator:`MI_DRIVER_ATTACHING` until gdb has attached and the task
   has stopped, then :enumerator:`MI_DRIVER_STOPPED`.  If attaching fails,
   the state becomes :enumerator:`MI_DRIVER_FAILED`.

.. c:function:: void mi_driver_destroy(struct mi_driver *d)

   Kill gdb without detaching, and free *d*.  Pending command callbacks are
   not made.  Any breakpoints are left in the task.

.. c:function:: int mi_driver_command(struct mi_driver *d, const char *mi, double timeout, mi_driver_result_f cb, void *arg)

   Send the MI command *mi*.  *cb* may be NULL.  If *timeout* is greater
   than zero and gdb does not reply in time, *cb* is called with an error
   and the driver fails.  Fails with EAGAIN while attaching, or ENOTCONN
   after a detach was requested or the driver failed.

.. c:function:: int mi_driver_detach(struct mi_driver *d)

   Ask gdb to detach and exit.  gdb removes any breakpoints and resumes the
   task.  Commands already sent are completed first.  gdb is killed if it
   has not exited after 10 seconds.

``mi_driver_state()`` returns the current state.

.. c:function:: const char *mi_driver_state_string(enum mi_driver_state state)

.. c:function:: const char *mi_driver_error(const struct mi_driver *d)

   Return an error message if the state is :enumerator:`MI_DRIVER_FAILED`,
   or NULL.  The message is the error from gdb, if it reported one.

.. c:function:: const char *mi_driver_console(const struct mi_driver *d)

   Return the console output that gdb printed before the result record of
   the command whose callback is running, or an empty string.  Output is
   limited to 1 MiB per command.

.. c:function:: const char *mi_driver_reason(const struct mi_driver *d)

   Return why the target last stopped or exited, or NULL if the state is not
   :enumerator:`MI_DRIVER_STOPPED` or :enumerator:`MI_DRIVER_EXITED`, or
   the target was stopped by attach or ``-exec-interrupt``.  For example,
   ``SIGSEGV in foo () at foo.c:42``, ``breakpoint in foo () at foo.c:42``,
   ``step in foo ()``, ``exit code 3``, or ``killed by SIGABRT``.

.. c:function:: pid_t mi_driver_pid(const struct mi_driver *d)

.. c:function:: pid_t mi_driver_gdb_pid(const struct mi_driver *d)

*************
Debug Session
*************

A session holds one driver per attached task.  Each operation takes an
array of *n* ranks, or NULL for all attached tasks, and calls its callback
once with an array of result objects in the format of the protocol
responses above.  *result* is valid only during the callback.

.. c:type:: void (*debug_session_f)(struct debug_session *s, json_t *result, void *arg)

.. c:function:: struct debug_session *debug_session_create(flux_reactor_t *r)

.. c:function:: void debug_session_destroy(struct debug_session *s)

   Destroy all drivers, as with :func:`mi_driver_destroy`.  Callbacks of
   pending operations are not made.

.. c:function:: int debug_session_attach(struct debug_session *s, const int *ranks, const pid_t *pids, size_t n, debug_session_f cb, void *arg)

   Create a driver for each rank that has none, attaching to the
   corresponding pid.  Ranks that are already attached report their current
   state.

.. c:function:: int debug_session_command(struct debug_session *s, const int *ranks, size_t n, const char *mi, double timeout, debug_session_f cb, void *arg)

   Run *mi* on each selected task.

.. c:function:: int debug_session_detach(struct debug_session *s, const int *ranks, size_t n, debug_session_f cb, void *arg)

   Detach each selected task, as with :func:`mi_driver_detach`.

.. c:function:: int debug_session_release(struct debug_session *s)

   Detach all tasks, including those with an operation pending.  Return the
   number of tasks that were not already detaching.

.. c:function:: void debug_session_set_watch(struct debug_session *s, debug_session_f cb, void *arg)

   Call *cb* with a one-element array each time a task changes to a state
   other than ``attaching`` or ``detaching``.  A NULL *cb* stops the calls.

.. c:function:: json_t *debug_session_status(struct debug_session *s, const int *ranks, size_t n)

   Return an array with the state of each selected task.  The caller must
   free it.

Attach and detach fail a rank that already has one of those operations
pending, with the error ``operation in progress``.
