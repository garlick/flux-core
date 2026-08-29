#!/bin/sh
#
test_description='Test flux-shell debug (tier-2 gdb service) plugin'

. `dirname $0`/sharness.sh

test_under_flux 1 job

# Extract the leader shell rank and service name from the shell.init exec
# event, exactly as t2610-job-shell-mpir.t does.
shell_leader_rank() {
	flux job wait-event -f json -p exec $1 shell.init | \
	    jq '.context["leader-rank"]'
}
shell_service() {
	flux job wait-event -f json -p exec $1 shell.init | \
	    jq -r '.context["service"]'
}

# A gdb-independent client: RPC <service>.debug-local.status with
# {"ranks":"all"} to the leader shell and require an empty "targets" array
# (nothing has been attached).  This proves the debug builtin registered its
# service and responds end-to-end, without needing gdb or ptrace.
test_expect_success 'create debug-local.status client script' '
	cat >status.py <<-\EOF
	import sys
	import flux
	h = flux.Flux()
	service = sys.argv[1]
	rank = int(sys.argv[2])
	topic = service + ".debug-local.status"
	resp = h.rpc(topic, {"ranks": "all"}, nodeid=rank).get()
	targets = resp["targets"]
	assert isinstance(targets, list), "targets not a list: %r" % (resp,)
	assert len(targets) == 0, "expected empty targets, got: %r" % (resp,)
	print("debug-local.status OK:", resp)
	EOF
'

test_expect_success 'debug-local.status responds with an empty target list' '
	id=$(flux submit -n1 -N1 sleep 300) &&
	flux job wait-event -vt 15 -p exec $id shell.start &&
	rank=$(shell_leader_rank $id) &&
	service=$(shell_service $id) &&
	flux python status.py "$service" "$rank" &&
	flux cancel $id &&
	flux job wait-event -vt 15 $id clean
'

test_done
