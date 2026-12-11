#!/bin/sh

test_description='Test flux pdb and the shell debug service'

. $(dirname $0)/sharness.sh

test_under_flux 2 job

TARGET=${FLUX_BUILD_DIR}/t/debug/pdb-target

if gdb --version 2>/dev/null | head -1 | grep -qE ' (9\.[1-9]|[1-9][0-9]+\.)'; then
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0)
	test $scope -le 1 && test_set_prereq GDB
	test $scope -eq 0 && test_set_prereq PTRACE_ANY
fi

# Wait until all tasks of a job have started.
wait_started() {
	flux job wait-event -t 30 -p exec $1 shell.start >/dev/null
}

# Usage: wait_state JOBID STATE
wait_state() {
	for i in $(seq 1 100); do
		flux pdb status --reduce $1 | grep -qE ": $2(: .*)?\$" && return 0
		sleep 0.1
	done
	return 1
}

# Usage: pdb JOBID CMD...
# Run each CMD in one flux pdb session.
pdb() {
	_jobid=$1; shift
	for _cmd in "$@"; do echo "$_cmd"; done | flux pdb $_jobid
}

# Usage: pdb_attach JOBID [RANKS]
# Attach tasks with a debug.attach RPC, so they stay attached, unlike
# tasks attached by a flux pdb session.
pdb_attach() {
	_jobid=$1; shift
	flux python -c "
import sys, flux
from flux.job import event_wait, JobID
h = flux.Flux()
ev = event_wait(h, JobID(sys.argv[1]), 'shell.init',
                eventlog='guest.exec.eventlog')
from flux.resource import ResourceSet
from flux.job import job_kvs_lookup
R = job_kvs_lookup(h, JobID(sys.argv[1]), keys=['R'])['R']
topic = ev.context['service'] + '.debug.attach'
fs = [h.rpc(topic, {'ranks': sys.argv[2]}, nodeid=r)
      for r in ResourceSet(R).ranks]
for f in fs:
    for x in f.get()['results']:
        print(f\"{x['rank']}: {x['state']}\")
" $_jobid ${1:-all}
}

test_expect_success 'flux pdb with no arguments fails with usage' '
	test_must_fail flux pdb 2>usage.err &&
	grep -i usage usage.err
'
test_expect_success 'flux pdb rejects a removed subcommand' '
	test_must_fail flux pdb attach 1234 2>removed.err &&
	grep -i "invalid choice" removed.err
'
test_expect_success 'start a 2-node, 4-task job' '
	jobid=$(flux submit -N2 -n4 $TARGET) &&
	wait_started $jobid
'
test_expect_success 'flux pdb status shows no attached tasks' '
	flux pdb status $jobid >status.out &&
	test_must_be_empty status.out
'
test_expect_success 'flux pdb status --json shows no attached tasks' '
	flux pdb status --json $jobid >status.json &&
	test "$(cat status.json)" = "[]"
'
test_expect_success 'commands fail on tasks that are not attached' '
	pdb $jobid "mi -thread-info" >exec0.out &&
	test_debug "cat exec0.out" &&
	grep "^0-3: detached: not attached" exec0.out
'
test_expect_success 'a request with no ranks field fails with EPROTO' '
	service=$(flux job wait-event -f json -p exec $jobid shell.init \
	    | jq -r .context.service) &&
	test_must_fail flux python -c "import flux; \
	    flux.Flux().rpc(\"$service.debug.status\", {}).get()" 2>bad.err &&
	grep "Protocol error" bad.err
'
test_expect_success GDB 'attach stops all tasks, and quit detaches them' '
	pdb $jobid attach status >attach.out &&
	test_debug "cat attach.out" &&
	test "$(cat attach.out)" = "$(printf "0-3: stopped\n0-3: stopped")" &&
	flux pdb status $jobid >status1.out &&
	test_must_be_empty status1.out
'
test_expect_success GDB 'attach tasks for the following tests' '
	pdb_attach $jobid &&
	wait_state $jobid stopped
'
test_expect_success GDB 'mi runs a command on all tasks' '
	pdb $jobid "mi -data-evaluate-expression 6*7" >exec.out &&
	test_debug "cat exec.out" &&
	grep "^0-3: stopped: {\"value\": \"42\"}" exec.out
'
test_expect_success GDB 'mi shows both threads of each task' '
	pdb $jobid "mi -thread-info" >threads.out &&
	test_debug "cat threads.out" &&
	test $(grep -c "^[0-3]: stopped: {\"threads\"" threads.out) -eq 4 &&
	test $(grep -o "\"target-id\"" threads.out | wc -l) -eq 8
'
test_expect_success GDB 'focus limits commands to some tasks' '
	pdb $jobid "focus 2" "print 6*7" >focus.out &&
	test_debug "cat focus.out" &&
	grep "^focus: 2" focus.out &&
	grep "^2: 42" focus.out
'
test_expect_success GDB 'stack combines identical stacks' '
	pdb $jobid stack >stack.out &&
	test_debug "cat stack.out" &&
	grep "^0-3:" stack.out &&
	grep "#0" stack.out
'
test_expect_success GDB 'stack PATTERN prints the stack of each thread' '
	pdb $jobid "focus 0" "stack *" >stack4.out &&
	test_debug "cat stack4.out" &&
	test $(grep -c "^0/pdb-target\[[12]\]:" stack4.out) -eq 2
'
test_expect_success GDB 'stack PATTERN with no matching threads prints nothing' '
	pdb $jobid "stack nomatch" >stack5.out &&
	test_must_be_empty stack5.out
'
test_expect_success GDB 'thread and frame select what print and locals use' '
	pdb $jobid "focus 0" "thread 2" bt "print debug_counter > 0" \
	    "frame 1" locals >thread.out &&
	test_debug "cat thread.out" &&
	grep "worker at" thread.out &&
	grep "^0: 1" thread.out &&
	grep "^frame: 1" thread.out
'
test_expect_success GDB 'console runs a gdb CLI command' '
	pdb $jobid "focus 0" "console info threads" >console.out &&
	test_debug "cat console.out" &&
	grep "Target Id" console.out
'
test_expect_success GDB 'an unknown command is reported' '
	pdb $jobid bogus >bogus.out &&
	grep "unknown command: bogus" bogus.out
'
test_expect_success GDB 'continue resumes all tasks' '
	pdb $jobid continue >cont.out &&
	test_debug "cat cont.out" &&
	grep "^0-3: running" cont.out &&
	wait_state $jobid running
'
test_expect_success GDB 'stack fails on running tasks' '
	pdb $jobid "focus 0" stack >stack2.out &&
	test_debug "cat stack2.out" &&
	grep "is running" stack2.out
'
test_expect_success GDB 'interrupt stops all tasks' '
	pdb $jobid interrupt &&
	wait_state $jobid stopped
'
test_expect_success GDB 'break sets a breakpoint and status shows the stop' '
	pdb $jobid "focus 1" "break debug_tick" continue >bp.out &&
	test_debug "cat bp.out" &&
	grep "^1: breakpoint 1" bp.out &&
	wait_state $jobid stopped &&
	flux pdb status -r 1 $jobid >bpstatus.out &&
	test_debug "cat bpstatus.out" &&
	grep "^1: stopped: breakpoint in debug_tick" bpstatus.out
'
test_expect_success GDB 'detach resumes tasks with breakpoints removed' '
	pdb $jobid detach >detach.out &&
	test_debug "cat detach.out" &&
	test "$(cat detach.out)" = "0-3: detached" &&
	flux pdb status $jobid >status2.out &&
	test_must_be_empty status2.out &&
	sleep 0.5 &&
	test $(flux jobs -no {state} $jobid) = RUN
'
test_expect_success GDB 'flux pdb stackdump attaches, prints, and detaches' '
	flux pdb stackdump -r 0,3 $jobid >sd.out &&
	test_debug "cat sd.out" &&
	grep "^0:" sd.out &&
	grep "^3:" sd.out &&
	flux pdb status $jobid >status3.out &&
	test_must_be_empty status3.out
'
test_expect_success GDB 'flux pdb stackdump leaves already attached tasks' '
	pdb_attach $jobid 1 &&
	flux pdb stackdump -r 0-1 $jobid >sd2.out &&
	test_debug "cat sd2.out" &&
	flux pdb status $jobid >status4.out &&
	test "$(cat status4.out)" = "1: stopped"
'
test_expect_success GDB 'a session leaves tasks it did not attach' '
	pdb $jobid "focus 0-1" attach >session.out &&
	test_debug "cat session.out" &&
	flux pdb status $jobid >status5.out &&
	test "$(cat status5.out)" = "1: stopped"
'
test_expect_success GDB 'debug.watch reports state changes' '
	cat >watch.py <<-EOT &&
	import sys, flux
	from flux.job import event_wait, JobID
	h = flux.Flux()
	ev = event_wait(h, JobID(sys.argv[1]), "shell.init",
	                eventlog="guest.exec.eventlog")
	f = h.rpc(ev.context["service"] + ".debug.watch", {}, nodeid=0,
	          flags=flux.constants.FLUX_RPC_STREAMING)
	print(f.get()["results"], flush=True)
	f.reset()
	f.wait_for(30)
	print(f.get()["results"], flush=True)
	EOT
	flux python watch.py $jobid >watch.out &
	pid=$! &&
	test_wait_until "test -s watch.out" &&
	pdb $jobid "focus 1" continue &&
	wait $pid &&
	test_debug "cat watch.out" &&
	head -1 watch.out | grep stopped &&
	tail -1 watch.out | grep running
'
test_expect_success GDB 'debug.watch requires a streaming request' '
	test_must_fail flux python -c "import flux; \
	    flux.Flux().rpc(\"$service.debug.watch\", {}).get()" 2>watch.err &&
	grep "Protocol error" watch.err
'
test_expect_success GDB 'the job can be canceled while attached' '
	pdb_attach $jobid 0 &&
	flux cancel $jobid &&
	flux job wait-event -t 10 $jobid clean &&
	flux job eventlog -p exec $jobid >cancel.exec &&
	test_debug "cat cancel.exec" &&
	test_must_fail grep "wait_status=9" cancel.exec &&
	test_expect_code 143 flux job attach $jobid 2>cancel.err &&
	test_debug "cat cancel.err" &&
	grep "detaching debugger" cancel.err
'
test_expect_success GDB 'flux pdb reports why it cannot reach a canceled job' '
	test_must_fail flux pdb status $jobid 2>gone.err &&
	test_debug "cat gone.err" &&
	grep "job exception: cancel" gone.err
'
test_expect_success GDB 'flux pdb status shows a task stopped by a signal' '
	jobid=$(flux submit -n1 $TARGET) &&
	wait_started $jobid &&
	pdb_attach $jobid &&
	pid=$(pdb $jobid "print (int)getpid()" | sed "s/^0: //") &&
	test_debug "echo pid=$pid" &&
	pdb $jobid continue &&
	kill -SEGV $pid &&
	wait_state $jobid stopped &&
	flux pdb status $jobid >segv.out &&
	test_debug "cat segv.out" &&
	grep "^0: stopped: SIGSEGV in " segv.out &&
	flux cancel $jobid
'
test_expect_success GDB 'a job completes normally if it exits while attached' '
	jobid=$(flux submit -n1 $TARGET) &&
	wait_started $jobid &&
	pdb_attach $jobid &&
	pdb $jobid "print debug_exit = 3" continue &&
	flux job wait-event -t 30 $jobid clean &&
	test_expect_code 3 flux job status $jobid
'
# Usage: wait_kvs JOBID
# Wait until the kvs module thread appears on all brokers of a subinstance.
wait_kvs() {
	for i in $(seq 1 100); do
		flux pdb stackdump --reduce -T kvs $1 >sub.out &&
		grep -q "^0-1/kvs:" sub.out && return 0
		sleep 0.1
	done
	return 1
}
test_expect_success GDB,PTRACE_ANY 'flux pdb stackdump shows module threads of a subinstance' '
	jobid=$(flux submit -N2 -n2 flux start sleep 300) &&
	wait_started $jobid &&
	wait_kvs $jobid &&
	test_debug "cat sub.out" &&
	grep "mod_main at kvs.c" sub.out &&
	flux pdb status $jobid >sub.status &&
	test_must_be_empty sub.status &&
	flux cancel $jobid
'
test_expect_success GDB,PTRACE_ANY 'flux pdb works with stop-tasks-in-exec' '
	jobid=$(flux submit -n1 -o stop-tasks-in-exec $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	flux pdb stackdump $jobid >exec.out &&
	test_debug "cat exec.out" &&
	grep "^0:" exec.out &&
	flux job kill -s CONT $jobid &&
	flux cancel $jobid
'
test_done
