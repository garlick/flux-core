#!/bin/sh

test_description='Test flux job backtrace'

. $(dirname $0)/sharness.sh

test_under_flux 2 job

TARGET=${FLUX_BUILD_DIR}/t/debug/gdbmi-target
gdbmi="flux python ${SHARNESS_TEST_SRCDIR}/scripts/gdbmi.py"

if gdb --version 2>/dev/null | head -1 | grep -qE ' (9\.[1-9]|[1-9][0-9]+\.)'; then
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0)
	test $scope -le 1 && test_set_prereq GDB
	test $scope -eq 0 && test_set_prereq PTRACE_ANY
fi

test_expect_success 'start a 2-node, 4-task job' '
	jobid=$(flux submit -N2 -n4 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
test_expect_success GDB 'flux job backtrace combines identical stacks' '
	flux job backtrace -t 30 $jobid >bt.out &&
	test_debug "cat bt.out" &&
	grep "^0-3 \[thread 1\]:\$" bt.out &&
	grep "^0-3 \[thread 2\]:\$" bt.out &&
	grep -A20 "thread 1\]" bt.out | grep main &&
	grep -A20 "thread 2\]" bt.out | grep worker
'
test_expect_success GDB 'flux job backtrace --no-reduce prints each thread' '
	flux job backtrace -t 30 --no-reduce $jobid >noreduce.out &&
	test_debug "cat noreduce.out" &&
	for i in 0 1 2 3; do
		grep "^$i \[thread 1\]:\$" noreduce.out &&
		grep "^$i \[thread 2\]:\$" noreduce.out || return 1
	done
'
test_expect_success GDB 'flux job backtrace --threads selects a thread' '
	flux job backtrace -t 30 --threads=2 $jobid >thread2.out &&
	test_debug "cat thread2.out" &&
	grep "^0-3 \[thread 2\]:\$" thread2.out &&
	test_must_fail grep "thread 1" thread2.out
'
test_expect_success GDB 'flux job backtrace of a missing thread fails' '
	test_must_fail flux job backtrace -t 30 --threads=99 $jobid \
	    2>nothread.err &&
	test_debug "cat nothread.err" &&
	grep "no threads were selected" nothread.err
'
test_expect_success GDB 'flux job backtrace --threads matches inherited names' '
	flux job backtrace -t 30 --threads="gdbmi*" $jobid >inherit.out &&
	test_debug "cat inherit.out" &&
	grep "^0-3 \[thread 1\]:\$" inherit.out &&
	grep "^0-3 \[thread 2\]:\$" inherit.out
'
test_expect_success GDB 'flux job backtrace --ranks selects tasks' '
	flux job backtrace -t 30 --no-reduce --ranks=1,3 $jobid >ranks.out &&
	test_debug "cat ranks.out" &&
	grep "^1 \[thread 1\]:\$" ranks.out &&
	grep "^3 \[thread 1\]:\$" ranks.out &&
	test_must_fail grep "^[02] " ranks.out
'
test_expect_success GDB 'flux job backtrace --json prints JSON' '
	flux job backtrace -t 30 --json --threads=1 $jobid >json.out &&
	jq -e ".[0].ranks == \"0-3\" and .[0].threads == \"1\"
	    and (.[0].stack | length > 0)" json.out
'
test_expect_success GDB 'flux job backtrace --tree merges stacks' '
	flux job backtrace -t 30 --tree $jobid >tree.out &&
	test_debug "cat tree.out" &&
	grep "^├─ main \[0-3\]\$" tree.out &&
	test $(grep -c -e "^├─ " -e "^└─ " tree.out) -eq 2 &&
	grep "worker" tree.out &&
	grep ": thread 1\$" tree.out &&
	grep ": thread 2\$" tree.out
'
test_expect_success GDB 'flux job backtrace --color=always colorizes output' '
	flux job backtrace -t 30 --color=always $jobid >color.out &&
	flux job backtrace -t 30 --tree --color $jobid >colortree.out &&
	test_debug "cat color.out colortree.out" &&
	grep "$(printf "\033")\[" color.out &&
	grep "$(printf "\033")\[" colortree.out
'
test_expect_success GDB 'flux job backtrace does not colorize a pipe' '
	test_must_fail grep "$(printf "\033")" bt.out tree.out
'
test_expect_success GDB 'flux job backtrace --tree --json prints a tree' '
	flux job backtrace -t 30 --tree --json $jobid >tree.json &&
	jq -e ".ranks == \"0-3\" and (.children | length == 2)
	    and .children[0].func == \"main\"" tree.json &&
	jq -e "[.. | .threads? // empty | .[]] | sort
	    == [\"thread 1\", \"thread 2\"]" tree.json
'
test_expect_success 'flux job backtrace --tree --no-reduce fails' '
	test_must_fail flux job backtrace --tree --no-reduce $jobid \
	    2>treeopt.err &&
	grep "cannot be used together" treeopt.err
'
test_expect_success GDB 'flux job backtrace leaves the tasks running' '
	$gdbmi $jobid attach detach:all end >after.out &&
	test_debug "cat after.out" &&
	test_must_fail grep error after.out &&
	test_must_fail flux job wait-event -t 0.5 $jobid finish
'
test_expect_success GDB,NO_CHAIN_LINT 'flux job backtrace reports a task held by another' '
	$gdbmi $jobid attach:0 sleep:60 >holder.out &
	pid=$! &&
	test_when_finished "kill $pid; wait $pid || :" &&
	test_wait_until -i 300 "grep -q \"^0: stopped\" holder.out" &&
	test_expect_code 1 flux job backtrace -t 30 $jobid >held.out &&
	test_debug "cat held.out" &&
	grep -A1 "^0:\$" held.out | grep "owned by another" &&
	grep "^1-3 \[thread 1\]:\$" held.out
'
# Usage: shell_pid RANK
# Print the pid of the job shell that runs task RANK.
shell_pid() {
	flux job hostpids -r $1 $jobid >hostpids.out &&
	pid=$(cut -d: -f2 hostpids.out) &&
	ps -o ppid= -p $pid | tr -d " "
}
test_expect_success GDB,NO_CHAIN_LINT 'flux job backtrace times out on a stopped shell' '
	spid=$(shell_pid 2) &&
	kill -STOP $spid &&
	test_when_finished "kill -CONT $spid" &&
	test_must_fail flux job backtrace -t 5 $jobid 2>stopped.err &&
	test_debug "cat stopped.err" &&
	grep "timed out waiting for the job shells" stopped.err
'
# Usage: wait_released
# Wait until no task is attached by another session.
wait_released() {
	for i in $(seq 1 300); do
		$gdbmi $jobid attach detach:all end | grep -q "owned by another" ||
			return 0
		sleep 0.1
	done
	return 1
}
test_expect_success GDB 'the shell detaches its tasks after it continues' '
	wait_released &&
	flux job backtrace -t 30 $jobid >resumed.bt &&
	grep "^0-3 \[thread 1\]:\$" resumed.bt
'
test_expect_success 'flux job backtrace with no job id fails' '
	test_must_fail flux job backtrace 2>usage.err &&
	grep -i usage usage.err
'
test_expect_success 'flux job backtrace --ranks with a bad idset fails' '
	test_must_fail flux job backtrace --ranks=x $jobid 2>badranks.err &&
	grep "ranks=x" badranks.err
'
test_expect_success 'flux job backtrace of unknown ranks fails' '
	test_must_fail flux job backtrace -t 30 --ranks=9 $jobid 2>none.err &&
	grep "no tasks were selected" none.err
'
test_expect_success 'cancel the job if it is still running' '
	{ flux cancel $jobid 2>/dev/null || :; } &&
	flux job wait-event -t 30 $jobid clean
'
test_expect_success GDB 'start a job with named threads' '
	named=$(flux submit -N2 -n4 $TARGET --name) &&
	flux job wait-event -t 30 -p exec $named shell.start
'
test_expect_success GDB 'flux job backtrace labels named threads by name' '
	flux job backtrace -t 30 $named >named.out &&
	test_debug "cat named.out" &&
	grep "^0-3 \[worker\]:\$" named.out
'
test_expect_success GDB 'flux job backtrace groups a thread named per rank' '
	test $(grep -c "^[0-9].*:\$" named.out) -eq 2 &&
	grep "^0-3 \[thread 1\]:\$" named.out
'
test_expect_success GDB 'flux job backtrace --tree labels threads as reduced' '
	flux job backtrace -t 30 --tree $named >namedtree.out &&
	test_debug "cat namedtree.out" &&
	grep ": thread 1\$" namedtree.out &&
	grep ": worker\$" namedtree.out &&
	test_must_fail grep target- namedtree.out
'
test_expect_success GDB 'flux job backtrace --threads selects by name' '
	flux job backtrace -t 30 --threads=worker $named >byname.out &&
	test_debug "cat byname.out" &&
	grep "^0-3 \[worker\]:\$" byname.out &&
	test_must_fail grep "thread 1" byname.out
'
test_expect_success GDB 'flux job backtrace --threads selects by pattern' '
	flux job backtrace -t 30 --threads="target-*" --no-reduce $named \
	    >pattern.out &&
	test_debug "cat pattern.out" &&
	for i in 0 1 2 3; do
		grep "^$i \[target-$i\]:\$" pattern.out || return 1
	done &&
	test_must_fail grep worker pattern.out
'
test_expect_success GDB 'flux job backtrace --threads mixes ids and names' '
	flux job backtrace -t 30 --threads=1,work* --json $named >mixed.out &&
	jq -e "length == 2 and .[0].threads == \"1\"
	    and .[1].names == [\"worker\"] and .[1].threads == \"2\"" mixed.out
'
test_expect_success GDB 'cancel the job with named threads' '
	flux cancel $named &&
	flux job wait-event -t 30 $named clean
'
test_expect_success 'flux job backtrace of an inactive job fails' '
	inactive=$(flux submit true) &&
	flux job wait-event -t 30 $inactive clean &&
	test_must_fail flux job backtrace -t 30 $inactive 2>inactive.err &&
	test_debug "cat inactive.err" &&
	grep "no running tasks" inactive.err
'
test_expect_success 'flux job backtrace of an unknown job fails' '
	test_must_fail flux job backtrace -t 30 f123 2>nojob.err &&
	test_debug "cat nojob.err" &&
	grep "no such job" nojob.err
'
test_expect_success 'flux job backtrace times out waiting for tasks to start' '
	pending=$(flux submit --urgency=hold true) &&
	test_must_fail flux job backtrace -t 0.5 $pending 2>pending.err &&
	test_debug "cat pending.err" &&
	grep "timed out waiting for tasks to start" pending.err &&
	flux cancel $pending
'
test_expect_success GDB,PTRACE_ANY 'flux job backtrace works with stop-tasks-in-exec' '
	jobid=$(flux submit -n1 -o stop-tasks-in-exec $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	flux job backtrace -t 30 $jobid >exec.out &&
	test_debug "cat exec.out" &&
	grep "^0 \[gdbmi-target\]:\$" exec.out &&
	flux job kill -s CONT $jobid &&
	flux cancel $jobid
'
test_have_guest_signing && test_set_prereq GUEST_SIGNING
test_expect_success GUEST_SIGNING 'a job of a guest refuses requests' '
	cat >guest.sh <<-EOF &&
	signed-run $TARGET >/dev/null &
	while ! flux job last >/dev/null 2>&1; do sleep 0.1; done
	jobid=\$(flux job last) &&
	flux job wait-event -t 30 -p exec \$jobid shell.start &&
	flux job backtrace -t 30 \$jobid
	EOF
	test_must_fail env FLUX_IMP_EXEC_USERID=$(($(id -u)+1)) \
	    flux start sh guest.sh 2>guest.err &&
	test_debug "cat guest.err" &&
	grep "only jobs of the instance owner can be debugged" guest.err
'
test_done
