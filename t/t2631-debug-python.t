#!/bin/sh

test_description='Test the flux.debug Python package

Python versions of flux job backtrace and flux job gcore, written with
flux.debug, must agree with the C commands.'

. $(dirname $0)/sharness.sh

test_under_flux 2 job

TARGET=${FLUX_BUILD_DIR}/t/debug/gdbmi-target
pybt="flux python ${SHARNESS_TEST_SRCDIR}/scripts/debug-backtrace.py"
pygcore="flux python ${SHARNESS_TEST_SRCDIR}/scripts/debug-gcore.py"

if gdb --version 2>/dev/null | head -1 | grep -qE ' (9\.[1-9]|[1-9][0-9]+\.)'; then
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0)
	test $scope -le 1 && test_set_prereq GDB
fi

# Each backtrace stops the tasks anew, and gdb gives a source line for
# the innermost frame only if the task stopped on one.  Compare frames
# by function.
functions() {
	sed -e "s/^\(  #[0-9]* [^ ]*\) .*/\1/" $1
}

test_expect_success 'start a 2-node, 4-task job' '
	jobid=$(flux submit -N2 -n4 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
test_expect_success GDB 'a Python backtrace matches flux job backtrace' '
	flux job backtrace -t 30 $jobid >c.bt &&
	$pybt -t 30 $jobid >py.bt &&
	test_debug "cat py.bt" &&
	functions c.bt >c.fn &&
	functions py.bt >py.fn &&
	test_cmp c.fn py.fn
'
test_expect_success GDB 'a Python call tree matches flux job backtrace --tree' '
	flux job backtrace -t 30 --tree $jobid >c.tree &&
	$pybt -t 30 --tree $jobid >py.tree &&
	test_debug "cat py.tree" &&
	test_cmp c.tree py.tree
'
test_expect_success GDB 'a Python backtrace selects threads' '
	flux job backtrace -t 30 --threads=2 $jobid >c.bt2 &&
	$pybt -t 30 --threads=2 $jobid >py.bt2 &&
	functions c.bt2 >c.fn2 &&
	functions py.bt2 >py.fn2 &&
	test_cmp c.fn2 py.fn2
'
test_expect_success GDB 'a Python gcore writes one core per group of stacks' '
	$pygcore -t 30 -o core.{{rank}} $jobid >gcore.out &&
	test_debug "cat gcore.out" &&
	test $(grep -c "^wrote: " gcore.out) -ge 1 &&
	grep "^wrote: .*core.0 (ranks 0" gcore.out &&
	test -s core.0
'
test_expect_success GDB 'a Python gcore --all writes a core of every task' '
	$pygcore -t 30 --all -o all.{{rank}} $jobid >gcoreall.out &&
	test_debug "cat gcoreall.out" &&
	test $(grep -c "^wrote: " gcoreall.out) -eq 4
'
test_expect_success GDB 'the Python clients leave the tasks running' '
	flux job backtrace -t 30 $jobid >after.bt &&
	functions after.bt >after.fn &&
	test_cmp c.fn after.fn
'
test_expect_success 'cancel the job' '
	flux cancel $jobid
'
test_done
