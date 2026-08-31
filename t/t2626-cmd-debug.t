#!/bin/sh
#
test_description='Test the flux debug command against the tier-2 gdb service'

. `dirname $0`/sharness.sh

test_under_flux 2 job

export FLUX_PYCLI_LOGLEVEL=10

# Set the GDB prereq when a usable gdb (>= 9.1, for mi3) is on PATH.
test_expect_success 'setup: detect usable gdb' '
	if gdb --version 2>/dev/null | head -1 | grep -q "GNU gdb"; then
		ver=$(gdb --version | head -1 | grep -oE "[0-9]+\.[0-9]+" | tail -1) &&
		maj=${ver%.*} &&
		min=${ver#*.} &&
		if test "$maj" -gt 9 || { test "$maj" -eq 9 && test "$min" -ge 1; }; then
			test_set_prereq GDB
		fi
	fi
'

# Set PTRACE_SCOPE0 when the kernel permits unrestricted ptrace, so the
# freeze-at-launch case runs where it can and skips on hardened hosts.
test_expect_success 'setup: detect ptrace_scope' '
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0) &&
	if test "$scope" = "0"; then test_set_prereq PTRACE_SCOPE0; fi
'

# A cooperating debug target: it opts into being ptraced (this box may be
# ptrace_scope=1, where the shell-spawned gdb is a sibling of the task) and
# then spins.  Only this throwaway test process is made traceable.
test_expect_success 'setup: create cooperating debug target' '
	cat >target.py <<-\EOF &&
	#!/usr/bin/env python3
	import ctypes
	import time

	PR_SET_PTRACER = 0x59616D61
	libc = ctypes.CDLL(None, use_errno=True)
	libc.prctl.argtypes = [ctypes.c_int] + [ctypes.c_ulong] * 4
	libc.prctl(PR_SET_PTRACER, ctypes.c_ulong(-1).value, 0, 0, 0)
	while True:
	    time.sleep(0.2)
	EOF
	chmod +x target.py
'

# Poll flux debug status until it matches a pattern (state transitions that
# follow a command arrive on a later async record, §3.3).
wait_status() {
	for i in $(seq 1 50); do
		flux debug status "$1" 2>/dev/null | grep -q "$2" && return 0
		sleep 0.1
	done
	return 1
}

test_expect_success 'flux debug --help lists the subcommands' '
	flux debug --help >help.out &&
	grep -q stackdump help.out &&
	grep -q status help.out &&
	grep -q interrupt help.out
'

test_expect_success 'flux debug status reports nothing attached' '
	id=$(flux submit -n1 sleep 300) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug status $id >st.out &&
	test_debug "cat st.out" &&
	grep -q "No tasks are attached" st.out &&
	flux cancel $id
'

test_expect_success 'flux debug status --json on nothing attached is []' '
	id=$(flux submit -n1 sleep 300) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug status --json $id >stj.out &&
	test_debug "cat stj.out" &&
	test "$(cat stj.out)" = "[]" &&
	flux cancel $id
'

test_expect_success GDB 'flux debug stackdump collects a per-rank backtrace' '
	id=$(flux submit -n1 ./target.py) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug stackdump $id >sd.out 2>&1 &&
	test_debug "cat sd.out" &&
	grep -q "=== rank 0" sd.out &&
	grep -qE "#[0-9]+" sd.out &&
	flux debug status $id >sd2.out &&
	grep -q "No tasks are attached" sd2.out &&
	flux cancel $id
'

test_expect_success GDB 'flux debug attach/exec/cont/interrupt/detach cycle' '
	id=$(flux submit -n1 ./target.py) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug attach $id >at.out &&
	test_debug "cat at.out" &&
	grep -q "rank 0: stopped" at.out &&
	flux debug status $id >ats.out &&
	grep -q "stopped" ats.out &&
	flux debug exec --mi "-data-evaluate-expression 21+21" $id >ev.out &&
	test_debug "cat ev.out" &&
	grep -q "42" ev.out &&
	flux debug cont $id >cont.out &&
	grep -q "running" cont.out &&
	wait_status $id running &&
	flux debug interrupt $id &&
	wait_status $id stopped &&
	flux debug detach $id &&
	flux debug status $id >det.out &&
	grep -q "No tasks are attached" det.out &&
	flux cancel $id
'

test_expect_success GDB 'flux debug fans out across multiple shells' '
	id=$(flux submit -N2 -n2 ./target.py) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug stackdump $id >mn.out 2>&1 &&
	test_debug "cat mn.out" &&
	grep -q "=== rank 0" mn.out &&
	grep -q "=== rank 1" mn.out &&
	flux debug status $id >mns.out &&
	grep -q "No tasks are attached" mns.out &&
	flux cancel $id
'

test_expect_success GDB 'flux debug --reduce collapses identical replies' '
	id=$(flux submit -N2 -n2 ./target.py) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug attach $id >/dev/null &&
	flux debug status --reduce $id >red.out &&
	test_debug "cat red.out" &&
	grep -qE "0-1 .*stopped" red.out &&
	flux debug exec --reduce --mi "-data-evaluate-expression 21+21" \
	    $id >rede.out &&
	test_debug "cat rede.out" &&
	grep -q "ranks 0-1" rede.out &&
	grep -q "42" rede.out &&
	flux debug detach $id &&
	flux cancel $id
'

# Requires a permissive ptrace policy: with stop-tasks-in-exec the task is
# frozen before it can opt in, so the sibling gdb can only attach when the
# kernel already allows it (ptrace_scope=0, as on typical compute nodes).
test_expect_success GDB,PTRACE_SCOPE0 'flux debug works under stop-tasks-in-exec' '
	id=$(flux submit -n1 -o stop-tasks-in-exec ./target.py) &&
	flux job wait-event -t 20 -p exec $id shell.start >/dev/null &&
	flux debug attach $id >fz.out &&
	grep -q "rank 0" fz.out &&
	flux debug stackdump --keep $id >fzs.out &&
	grep -q "=== rank 0" fzs.out &&
	flux debug detach $id &&
	flux job kill -s CONT $id &&
	flux cancel $id
'

test_done
