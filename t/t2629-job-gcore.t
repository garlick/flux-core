#!/bin/sh

test_description='Test flux job gcore'

. $(dirname $0)/sharness.sh

test_under_flux 2 job

TARGET=${FLUX_BUILD_DIR}/t/debug/gdbmi-target
gdbmi="flux python ${SHARNESS_TEST_SRCDIR}/scripts/gdbmi.py"

if gdb --version 2>/dev/null | head -1 | grep -qE ' (9\.[1-9]|[1-9][0-9]+\.)'; then
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0)
	test $scope -le 1 && test_set_prereq GDB
fi

# Usage: core_has CORE FUNC
# Succeed if the stack of thread 1 in CORE includes FUNC.
core_has() {
	gdb -batch -ex bt $TARGET $1 2>/dev/null | grep -q " $2 "
}

test_expect_success 'start a 2-node, 4-task job whose odd tasks differ' '
	jobid=$(flux submit -N2 -n4 $TARGET --split) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
test_expect_success GDB 'flux job gcore --dry-run writes nothing' '
	flux job gcore -t 30 --dry-run -o dry.{{rank}} $jobid >dry.out &&
	test_debug "cat dry.out" &&
	grep "^would write: .*:dry.0 (ranks 0,2)\$" dry.out &&
	grep "^would write: .*:dry.1 (ranks 1,3)\$" dry.out &&
	test_must_fail ls dry.*[0-9]
'
test_expect_success GDB 'flux job gcore writes one core per group' '
	flux job gcore -t 30 -o core.{{rank}} $jobid >group.out &&
	test_debug "cat group.out" &&
	test $(wc -l <group.out) -eq 2 &&
	grep "^wrote: .*:core.0 (ranks 0,2)\$" group.out &&
	grep "^wrote: .*:core.1 (ranks 1,3)\$" group.out &&
	ls core.0 core.1 &&
	test_must_fail ls core.2 core.3
'
test_expect_success GDB 'the cores are of the tasks that were dumped' '
	core_has core.0 main &&
	test_must_fail core_has core.0 odd_wait &&
	core_has core.1 odd_wait
'
test_expect_success GDB 'flux job gcore uses the job id in the default name' '
	flux job gcore -t 30 --ranks=0 $jobid >default.out &&
	test_debug "cat default.out" &&
	f58=$(flux job id --to=f58 $jobid) &&
	grep "^wrote: .*:core.$f58.0 (rank 0)\$" default.out &&
	ls core.$f58.0
'
test_expect_success GDB 'flux job gcore --all over the threshold fails' '
	test_must_fail flux job gcore -t 30 --all --threshold=3 \
	    -o all.{{rank}} $jobid </dev/null 2>threshold.err &&
	test_debug "cat threshold.err" &&
	grep "not writing 4 core files (-f to confirm)" threshold.err &&
	test_must_fail ls all.*
'
test_expect_success GDB 'flux job gcore --all --force writes every task' '
	flux job gcore -t 30 --all --force --threshold=3 --max-active=1 \
	    -o all.{{rank}} $jobid >all.out &&
	test_debug "cat all.out" &&
	for i in 0 1 2 3; do
		grep "^wrote: .*:all.$i (rank $i)\$" all.out &&
		ls all.$i || return 1
	done
'
test_expect_success GDB 'flux job gcore reports a truncated core' '
	test_must_fail flux job gcore -t 30 --ranks=0 -o /dev/full \
	    $jobid >full.out &&
	test_debug "cat full.out" &&
	grep "^truncated: .*:/dev/full (rank 0)\$" full.out
'
test_expect_success GDB 'flux job gcore reports a core it cannot open' '
	test_must_fail flux job gcore -t 30 --ranks=0 -o nodir/core \
	    $jobid 2>nodir.err &&
	test_debug "cat nodir.err" &&
	grep "0: Failed to open" nodir.err
'
test_expect_success GDB 'flux job gcore needs {{rank}} for several cores' '
	test_must_fail flux job gcore -t 30 -o core $jobid 2>norank.err &&
	test_debug "cat norank.err" &&
	grep "must contain {{rank}}" norank.err
'
test_expect_success GDB 'flux job gcore leaves the tasks running' '
	$gdbmi $jobid attach detach:all end >after.out &&
	test_debug "cat after.out" &&
	test_must_fail grep error after.out &&
	test_must_fail flux job wait-event -t 0.5 $jobid finish
'
test_expect_success 'flux job gcore with no job id fails' '
	test_must_fail flux job gcore 2>usage.err &&
	grep -i usage usage.err
'
test_expect_success 'flux job gcore --max-active=0 fails' '
	test_must_fail flux job gcore --max-active=0 $jobid 2>active.err &&
	grep "max-active" active.err
'
test_expect_success 'cancel the job' '
	flux cancel $jobid &&
	flux job wait-event -t 30 $jobid clean
'
test_done
