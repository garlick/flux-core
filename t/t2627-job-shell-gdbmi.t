#!/bin/sh

test_description='Test the job shell GDB/MI service'

. $(dirname $0)/sharness.sh

test_under_flux 2 job

TARGET=${FLUX_BUILD_DIR}/t/debug/gdbmi-target
gdbmi="flux python ${SHARNESS_TEST_SRCDIR}/scripts/gdbmi.py"

# Wait until the job shells own no targets of an exited client.
wait_released() {
	for i in $(seq 1 300); do
		$gdbmi $jobid attach detach:all end | grep -q "owned by another" ||
			return 0
		sleep 0.1
	done
	return 1
}

if gdb --version 2>/dev/null | head -1 | grep -qE ' (9\.[1-9]|[1-9][0-9]+\.)'; then
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0)
	test $scope -le 1 && test_set_prereq GDB
	test $scope -eq 0 && test_set_prereq PTRACE_ANY
fi

test_expect_success 'start a 2-node, 4-task job' '
	jobid=$(flux submit -N2 -n4 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
test_expect_success 'gdbmi.attach requires a streaming request' '
	$gdbmi $jobid "raw:attach:{\"ranks\":\"all\"}" >nostream.out &&
	test_debug "cat nostream.out" &&
	grep "error: EPROTO" nostream.out
'
test_expect_success GDB 'gdbmi.attach of no local tasks fails with ENOENT' '
	$gdbmi $jobid rawattach:0 >noent.out &&
	test_debug "cat noent.out" &&
	test $(grep -c "error: ENOENT" noent.out) -eq 1 &&
	grep "^0: stopped" noent.out &&
	wait_released
'
test_expect_success 'a request without ranks fails with EPROTO' '
	$gdbmi $jobid "raw:command:{\"mi\":\"-thread-info\"}" >noranks.out &&
	grep "error: EPROTO" noranks.out
'
test_expect_success 'gdbmi.detach that expects a response fails with EPROTO' '
	$gdbmi $jobid "raw:detach:{\"ranks\":\"all\"}" >detresp.out &&
	grep "error: EPROTO" detresp.out
'
test_expect_success 'gdbmi.command with a multi-line command fails' '
	$gdbmi $jobid \
	    "raw:command:{\"ranks\":\"all\",\"mi\":\"-thread-info\\n-foo\"}" \
	    >milines.out &&
	test_debug "cat milines.out" &&
	grep "error: EPROTO" milines.out
'
test_expect_success 'gdbmi.command with a leading digit fails' '
	$gdbmi $jobid "raw:command:{\"ranks\":\"all\",\"mi\":\"1-thread-info\"}" \
	    >midigit.out &&
	test_debug "cat midigit.out" &&
	grep "error: EPROTO" midigit.out
'
test_expect_success GDB 'a session attaches and detaches its tasks' '
	$gdbmi $jobid attach detach:all end >session.out &&
	test_debug "cat session.out" &&
	test $(grep -c "^[0-3]: stopped$" session.out) -eq 4 &&
	test $(grep "^[0-3]: detached$" session.out | sort -u | wc -l) -eq 4 &&
	test $(grep -c "^end: ENODATA" session.out) -eq 2
'
test_expect_success GDB 'detach reports state on the session stream' '
	$gdbmi $jobid attach:0 detach:0 next >detnext.out &&
	test_debug "cat detnext.out" &&
	grep "^0: detached$" detnext.out
'
test_expect_success GDB 'detach of a task that is not attached is ignored' '
	$gdbmi $jobid attach:0 detach:1 detach:0 end >detother.out &&
	test_debug "cat detother.out" &&
	test $(grep -c "^1:" detother.out) -eq 0 &&
	grep "^0: detached$" detother.out &&
	grep "^end: ENODATA" detother.out
'
test_expect_success GDB 'attach of a task that is detaching waits' '
	$gdbmi $jobid attach:0 detach:0 attach:0 detach:0 end >reattach.out &&
	test_debug "cat reattach.out" &&
	test $(grep -c "^0: stopped$" reattach.out) -eq 2 &&
	test_must_fail grep "in progress" reattach.out
'
test_expect_success GDB 'a session ends when the client disconnects' '
	$gdbmi $jobid attach:1 &&
	wait_released &&
	$gdbmi $jobid attach:1 detach:1 end >disc.out &&
	test_debug "cat disc.out" &&
	grep "^1: stopped$" disc.out
'
test_expect_success GDB 'a session runs commands on its tasks' '
	$gdbmi $jobid attach:0 command:0:-thread-info detach:0 end >own.out &&
	test_debug "cat own.out" &&
	grep "^0: stopped class=done" own.out
'
test_expect_success GDB 'output written while no command is pending is reported' '
	$gdbmi $jobid attach:0 \
	    command:0:-exec-continue command:0:-exec-interrupt output detach:0 \
	    end >output.out &&
	test_debug "cat output.out" &&
	grep "^output: .*SIGINT" output.out
'
test_expect_success GDB 'commands on tasks not owned by the sender fail' '
	$gdbmi $jobid command:0:-thread-info >notown.out &&
	test_debug "cat notown.out" &&
	grep "^0: detached error=not attached" notown.out
'
test_expect_success GDB 'gdbmi.backtrace combines the stacks of a shell' '
	$gdbmi $jobid attach:0-1 backtrace:0-1 detach:0-1 end \
	    | grep "^{" >bt.out &&
	test_debug "cat bt.out" &&
	jq -e "(.stacks | length == 2)
	    and .stacks[0].ranks == \"0-1\"
	    and (.stacks | map(.threads) | sort == [\"1\",\"2\"])" bt.out
'
test_expect_success GDB 'gdbmi.backtrace selects threads' '
	$gdbmi $jobid attach:0 backtrace:0:2 detach:0 end \
	    | grep "^{" >btsel.out &&
	test_debug "cat btsel.out" &&
	jq -e ".stacks | length == 1 and .[0].threads == \"2\"" btsel.out
'
test_expect_success GDB 'gdbmi.backtrace of tasks not owned by the sender' '
	$gdbmi $jobid backtrace:0 >btnotown.out &&
	test_debug "cat btnotown.out" &&
	jq -e ".stacks[0].error == \"not attached\"" btnotown.out
'
test_expect_success GDB 'a session ends after its last task detaches' '
	$gdbmi $jobid attach:0-1 detach:0 detach:1 end >last.out &&
	test_debug "cat last.out" &&
	grep "^end: ENODATA" last.out
'
test_expect_success GDB 'attach of a task owned by another session fails' '
	$gdbmi $jobid attach:0 attach:0 detach:0 end >busy.out &&
	test_debug "cat busy.out" &&
	grep "^0: detached error=owned by another" busy.out
'
test_expect_success GDB 'combine merges equal command results' '
	$gdbmi $jobid attach "combine:all:-data-evaluate-expression 6*7" \
	    detach:all end >combine.out &&
	test_debug "cat combine.out" &&
	grep "^0-1: stopped class=done" combine.out &&
	grep "^2-3: stopped class=done" combine.out
'
test_expect_success GDB 'a session with combine combines equal results' '
	$gdbmi $jobid cattach detach:all end >cattach.out &&
	test_debug "cat cattach.out" &&
	grep "^ranks 0-1: stopped$" cattach.out &&
	grep "^ranks 2-3: stopped$" cattach.out &&
	test_must_fail grep "^[0-9]*: stopped" cattach.out &&
	test $(grep -c "^end: ENODATA" cattach.out) -eq 2
'
test_expect_success GDB 'a session with combine reports each detach' '
	$gdbmi $jobid cattach detach:all end >cattach.out &&
	sed -n "s/^ranks //p" cattach.out \
	    | flux python ${SHARNESS_TEST_SRCDIR}/scripts/gdbmi-order.py \
	    >cdet.out &&
	test_debug "cat cdet.out" &&
	test $(grep -c "^[0-3]: stopped detached$" cdet.out) -eq 4
'
test_expect_success GDB 'a combined stream keeps the order of each rank' '
	$gdbmi $jobid cattach:0-1 "command:0-1:-exec-continue" \
	    "command:0-1:-exec-interrupt" sleep:0.5 detach:0-1 end \
	    >corder.out &&
	test_debug "cat corder.out" &&
	grep -v " output$" corder.out | sed -n "s/^ranks //p" >corder.ranks &&
	flux python ${SHARNESS_TEST_SRCDIR}/scripts/gdbmi-order.py \
	    <corder.ranks >corder.seq &&
	test_debug "cat corder.seq" &&
	grep "^0: stopped running stopped detached$" corder.seq &&
	grep "^1: stopped running stopped detached$" corder.seq
'
test_expect_success 'gdbmi.attach with a non-boolean combine fails' '
	$gdbmi $jobid \
	    "rawstream:attach:{\"ranks\":\"all\",\"combine\":1}" \
	    >badcombine.out &&
	test_debug "cat badcombine.out" &&
	grep "^error: EPROTO" badcombine.out
'
test_expect_success GDB 'gdbmi.status is not a method' '
	$gdbmi $jobid "raw:status:{\"ranks\":\"all\"}" >status.out &&
	grep "error: ENOSYS" status.out
'
test_expect_success 'a bad ranks idset fails with EPROTO' '
	$gdbmi $jobid "raw:command:{\"ranks\":\"x\",\"mi\":\"-thread-info\"}" \
	    >badranks.out &&
	grep "error: EPROTO" badranks.out
'
# end without detach: the cancel detaches the targets
test_expect_success GDB,NO_CHAIN_LINT 'the job can be canceled while attached' '
	$gdbmi $jobid attach:0 end >cancel.out &
	pid=$! &&
	test_wait_until -i 300 "grep -q \"^0: stopped\" cancel.out" &&
	flux cancel $jobid &&
	flux job wait-event -t 30 $jobid clean &&
	wait $pid &&
	test_debug "cat cancel.out" &&
	grep "^0: detached reason=tasks are being sent SIGTERM" cancel.out &&
	grep "^end: ENODATA" cancel.out &&
	flux job eventlog -p exec $jobid >cancel.exec &&
	test_debug "cat cancel.exec" &&
	test_must_fail grep "wait_status=9" cancel.exec &&
	test_expect_code 143 flux job attach $jobid 2>cancel.err &&
	test_debug "cat cancel.err" &&
	grep "detaching debugger" cancel.err
'
test_expect_success 'cancel the job if it is still running' '
	{ flux cancel $jobid 2>/dev/null || :; } &&
	flux job wait-event -t 30 $jobid clean
'
test_expect_success GDB 'start a 1-task job for the signal tests' '
	jobid=$(flux submit -n1 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
# RFC 55 Job Termination: SIGSTOP and SIGCONT do not detach the targets
test_expect_success GDB 'SIGSTOP and SIGCONT leave the targets attached' '
	$gdbmi $jobid attach:0 kill:STOP kill:CONT sleep:1 \
	    command:0:-thread-info detach:0 end >stopcont.out &&
	test_debug "cat stopcont.out" &&
	grep "^0: stopped class=done" stopcont.out &&
	grep "^0: detached$" stopcont.out &&
	test_must_fail grep "reason=" stopcont.out
'
test_expect_success GDB 'SIGKILL detaches the targets and kills the tasks' '
	$gdbmi $jobid attach:0 kill:KILL end >sigkill.out &&
	test_debug "cat sigkill.out" &&
	grep "^0: detached reason=tasks are being sent SIGKILL" sigkill.out &&
	grep "^end: ENODATA" sigkill.out &&
	flux job wait-event -t 30 $jobid clean &&
	test_expect_code 137 flux job status $jobid
'
test_expect_success GDB,PTRACE_ANY 'a task that gdb kills is reported as exited' '
	jobid=$(flux submit -n1 -o stop-tasks-in-exec -o exit-timeout=none \
	    $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	$gdbmi $jobid attach:0 \
	    "command:0:-interpreter-exec console \"kill\"" \
	    end >gdbkill.out && # end without detach: the shell exits
	test_debug "cat gdbkill.out" &&
	grep "^0: exited reason=killed by SIGKILL" gdbkill.out &&
	flux job wait-event -t 30 $jobid clean &&
	test_expect_code 137 flux job status $jobid
'
test_have_guest_signing && test_set_prereq GUEST_SIGNING
test_expect_success GUEST_SIGNING 'a job of a guest refuses requests' '
	cat >guest.sh <<-EOF &&
	signed-run $TARGET >/dev/null &
	while ! flux job last >/dev/null 2>&1; do sleep 0.1; done
	jobid=\$(flux job last) &&
	flux job wait-event -t 30 -p exec \$jobid shell.start &&
	$gdbmi \$jobid \
	    "raw:command:{\\"ranks\\":\\"all\\",\\"mi\\":\\"-thread-info\\"}"
	EOF
	env FLUX_IMP_EXEC_USERID=$(($(id -u)+1)) \
	    flux start sh guest.sh >guest.out &&
	test_debug "cat guest.out" &&
	grep "error: EPERM" guest.out
'
test_done
