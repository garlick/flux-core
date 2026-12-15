#!/bin/sh

test_description='Test flux thrip'

. $(dirname $0)/sharness.sh

test_under_flux 2 job

TARGET=${FLUX_BUILD_DIR}/t/debug/gdbmi-target

if gdb --version 2>/dev/null | head -1 | grep -qE ' (9\.[1-9]|[1-9][0-9]+\.)'; then
	scope=$(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 0)
	test $scope -le 1 && test_set_prereq GDB
	test $scope -eq 0 && test_set_prereq PTRACE_ANY
fi

# Usage: thrip JOBID CMD...
# Attach the tasks of JOBID, then run each CMD in the same session.
thrip() {
	_jobid=$1; shift
	for _cmd in "$@"; do echo "$_cmd"; done | flux thrip -t 30 attach $_jobid
}

# Usage: thrip_none JOBID CMD...
# Like thrip, but detach the tasks first, and omit the output of attach and
# detach.
thrip_none() {
	_jobid=$1; shift
	{ echo detach; for _cmd in "$@"; do echo "$_cmd"; done; } \
	    | flux thrip -t 30 attach $_jobid | sed 1,2d
}

test_expect_success 'flux thrip with no job starts a session without one' '
	echo info | flux thrip >nojob.out &&
	test_debug "cat nojob.out" &&
	grep "^job: *none" nojob.out
'
test_expect_success 'commands that need a job fail without one' '
	printf "%s\n" status run kill | flux thrip >nojob2.out &&
	test_debug "cat nojob2.out" &&
	test $(grep -c "^error: no job, see .attach JOBID. or .load." nojob2.out) -eq 2 &&
	grep "^error: no program is loaded" nojob2.out
'
test_expect_success 'flux thrip with extra arguments fails with usage' '
	test_must_fail flux thrip attach 1234 extra 2>usage.err &&
	grep -i usage usage.err
'
test_expect_success 'flux thrip with an unknown command fails with usage' '
	test_must_fail flux thrip 1234 2>usage2.err &&
	grep "invalid choice: .1234." usage2.err
'
test_expect_success 'flux thrip attach requires a jobid' '
	test_must_fail flux thrip attach 2>attachusage.err &&
	grep "required: JOBID" attachusage.err
'
test_expect_success 'flux thrip run requires a command' '
	test_must_fail flux thrip run 2>runusage.err &&
	grep "run requires a command" runusage.err
'
test_expect_success 'flux thrip of an unknown job fails' '
	test_must_fail flux thrip attach 12345 2>unknown.err &&
	test_debug "cat unknown.err" &&
	grep "flux-thrip:" unknown.err
'
test_expect_success 'start a 2-node, 4-task job' '
	jobid=$(flux submit -N2 -n4 $TARGET --name) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
test_expect_success 'status shows no attached tasks' '
	thrip_none $jobid status >status.out &&
	test_must_be_empty status.out
'
test_expect_success 'commands fail on tasks that are not attached' '
	thrip_none $jobid "mi -thread-info" >exec0.out &&
	test_debug "cat exec0.out" &&
	grep "^0-3: detached: not attached" exec0.out
'
test_expect_success 'help lists commands with their aliases' '
	thrip_none $jobid help "help where" >help.out &&
	test_debug "cat help.out" &&
	grep "where (backtrace, bt, stack)" help.out &&
	grep "cont (continue, c)" help.out &&
	grep "^where \\[N|-all\\]" help.out &&
	grep "Prefix a command" help.out &&
	grep "\[0:3\] print x" help.out
'
test_expect_success GDB 'attach stops all tasks, and quit detaches them' '
	thrip $jobid status >attach.out &&
	test_debug "cat attach.out" &&
	test "$(cat attach.out)" = "$(printf "0-3: stopped\n0-3: stopped")" &&
	thrip $jobid "focus 0" "attach" >attach2.out &&
	test_debug "cat attach2.out" &&
	grep "^the tasks are attached" attach2.out
'
test_expect_success GDB 'mi runs a command on all tasks' '
	thrip $jobid "mi -data-evaluate-expression 6*7" >exec.out &&
	test_debug "cat exec.out" &&
	grep "^0-3: stopped: {\"value\": \"42\"}" exec.out
'
test_expect_success GDB 'focus limits commands to some tasks' '
	thrip $jobid "focus 2" "print 6*7" >focus.out &&
	test_debug "cat focus.out" &&
	grep "^focus: 2" focus.out &&
	grep "^2: 42" focus.out
'
test_expect_success GDB 'focus accepts HPD set notation' '
	thrip $jobid "focus [1:2,3]" "print 6*7" >focus2.out &&
	test_debug "cat focus2.out" &&
	grep "^focus: 1:2,3" focus2.out &&
	grep "^1-3: 42" focus2.out
'
test_expect_success GDB 'a set prefix applies to one command' '
	thrip $jobid "[0] print 6*7" "print 6*7" >prefix.out &&
	test_debug "cat prefix.out" &&
	grep "^0: 42\$" prefix.out &&
	grep "^0-3: 42\$" prefix.out
'
test_expect_success GDB 'focus can attach a subset of tasks' '
	(echo "focus 1,3"; echo "attach $jobid"; echo status) \
	    | flux thrip -t 30 >subset.out &&
	test_debug "cat subset.out" &&
	test "$(cat subset.out)" = \
	    "$(printf "focus: 1,3\n1,3: stopped\n1,3: stopped")"
'
test_expect_success GDB 'an invalid set is reported' '
	thrip $jobid "[0.x] print 1" "[0 print 1" "focus bogus" "focus [3:1]" \
	    "focus 7" "[*:2] print 1" >badset.out &&
	test_debug "cat badset.out" &&
	grep "^error: invalid set: 0.x" badset.out &&
	grep "^error: the set is missing" badset.out &&
	grep "^error: no set named bogus" badset.out &&
	grep "^error: invalid range: 3:1" badset.out &&
	grep "^error: the set has no tasks of the job" badset.out &&
	grep "^error: a range must name tasks" badset.out
'
test_expect_success GDB 'where prints the stacks of all threads, combined' '
	thrip $jobid where >stack.out &&
	test_debug "cat stack.out" &&
	grep "^0-3 \[thread 1\]:" stack.out &&
	grep "^0-3 \[worker\]:" stack.out
'
test_expect_success GDB 'where -tree merges stacks into a call tree' '
	thrip $jobid "where -tree" >tree.out &&
	test_debug "cat tree.out" &&
	grep "^├─ main \[0-3\]\$" tree.out &&
	test $(grep -c -e "^├─ " -e "^└─ " tree.out) -eq 2 &&
	grep ": thread 1\$" tree.out &&
	grep ": worker\$" tree.out
'
test_expect_success GDB 'flux thrip --color colorizes stacks' '
	echo where >color.in &&
	echo "where -tree" >>color.in &&
	flux thrip -t 30 --color=always attach $jobid <color.in >color.out &&
	test_debug "cat -v color.out" &&
	grep "$(printf "\033")\[33mmain" color.out &&
	grep "$(printf "\033")\[36m0-3" color.out &&
	test_must_fail grep "$(printf "\033")" stack.out tree.out
'
test_expect_success GDB 'where -threads selects threads by name' '
	thrip $jobid "where -threads work*" >stack2.out &&
	test_debug "cat stack2.out" &&
	grep "^0-3 \[worker\]:" stack2.out &&
	test_must_fail grep "thread 1" stack2.out
'
test_expect_success GDB 'where -threads with no matching threads says so' '
	thrip $jobid "stack -threads nomatch" >stack3.out &&
	test_debug "cat stack3.out" &&
	grep "no threads match nomatch" stack3.out
'
test_expect_success GDB 'where N limits the number of frames' '
	thrip $jobid "thread 2" "where 1" "where -all" >levels.out &&
	test_debug "cat levels.out" &&
	test $(grep -c "#0" levels.out) -eq 2 &&
	test $(grep -c "#1" levels.out) -eq 1
'
test_expect_success GDB 'up and down select a frame' '
	thrip_none $jobid up "up 2" down "down 5" >updown.out &&
	test_debug "cat updown.out" &&
	grep "^frame: 1" updown.out &&
	grep "^frame: 3" updown.out &&
	grep "^frame: 2" updown.out &&
	grep "^error: already at the innermost frame" updown.out
'
test_expect_success GDB 'thread and frame select what print and locals use' '
	thrip $jobid "focus 0" "thread worker" bt \
	    "print debug_counter > 0" "frame 1" locals >thread.out &&
	test_debug "cat thread.out" &&
	grep "worker at" thread.out &&
	grep "^0: 1" thread.out &&
	grep "^frame: 1" thread.out
'
test_expect_success GDB 'gdb runs a gdb CLI command' '
	thrip $jobid "focus 0" "gdb info threads" >gdb.out &&
	test_debug "cat gdb.out" &&
	grep "Target Id" gdb.out
'
test_expect_success GDB 'an unknown command is reported' '
	thrip_none $jobid bogus >bogus.out &&
	grep "unknown command: bogus" bogus.out
'
test_expect_success GDB 'go resumes tasks, and where fails on running tasks' '
	thrip $jobid go "[0] where" status >go.out &&
	test_debug "cat go.out" &&
	grep "^0-3: running" go.out &&
	grep "is running" go.out
'
test_expect_success GDB 'halt stops running tasks' '
	thrip $jobid go halt status >halt.out &&
	test_debug "cat halt.out" &&
	test "$(tail -2 halt.out)" = "$(printf "0-3: stopped\n0-3: stopped")"
'
test_expect_success GDB 'go, halt, and wait say when there is nothing to do' '
	thrip $jobid wait halt go go >nothing.out &&
	test_debug "cat nothing.out" &&
	test $(grep -c "no tasks are running" nothing.out) -eq 2 &&
	grep "no tasks are stopped" nothing.out
'
test_expect_success GDB 'cont waits until tasks stop at a breakpoint' '
	thrip $jobid "focus 1" "break debug_tick" cont status \
	    >bp.out &&
	test_debug "cat bp.out" &&
	grep "^1: breakpoint 1" bp.out &&
	test $(grep -c "^1: stopped: breakpoint 1 in debug_tick" bp.out) -eq 2
'
test_expect_success GDB 'breakpoints can be listed, disabled, enabled, deleted' '
	thrip $jobid "[1] break debug_tick" "[1] actions" \
	    "[1] disable 1" "[1] actions -disabled" "[1] enable -all" \
	    "[1] actions -enabled" "[1] delete -all" "[1] actions" \
	    "[0] delete -all" >bpedit.out &&
	test_debug "cat bpedit.out" &&
	test $(grep -c "1: breakpoint disabled" bpedit.out) -eq 1 &&
	test $(grep -c "1: breakpoint enabled" bpedit.out) -eq 2 &&
	grep "no matching breakpoints" bpedit.out
'
test_expect_success GDB 'breakpoints are numbered across the job' '
	thrip $jobid "[1] break odd_wait" "[0-1] break debug_tick" \
	    "[0-1] cont" "[0-1] actions" "[0-1] disable 2" \
	    "[0-1] actions -disabled" "[1] delete 1" "[1] actions" \
	    "[0-1] delete -all" >bpnum.out &&
	test_debug "cat bpnum.out" &&
	grep "^1: breakpoint 1\$" bpnum.out &&
	grep "^0-1: breakpoint 2\$" bpnum.out &&
	grep "^0-1: stopped: breakpoint 2 in debug_tick" bpnum.out &&
	test $(grep -c "^  1: breakpoint enabled in odd_wait" bpnum.out) -eq 1 &&
	test $(grep -c "^  2: breakpoint enabled in debug_tick" bpnum.out) -eq 2 &&
	test $(grep -c "^  2: breakpoint disabled in debug_tick" bpnum.out) -eq 2
'
test_expect_success GDB 'watch stops when an expression changes' '
	thrip $jobid "focus 1" "thread 1" \
	    "watch debug_counter -if debug_counter % 50 == 0" "actions -watch" \
	    cont "actions -break" "delete -watch" actions >watch.out &&
	test_debug "cat watch.out" &&
	grep "^1: watchpoint 1\$" watch.out &&
	grep "1: hw watchpoint enabled of debug_counter if debug_counter % 50 == 0" \
	    watch.out &&
	grep "^1: stopped: watchpoint 1 ([0-9]* -> [0-9]*0) in " watch.out &&
	test $(grep -c "watchpoint enabled" watch.out) -eq 1
'
test_expect_success GDB 'watch -read stops when an expression is read' '
	thrip $jobid "focus 1" "watch debug_counter -read" cont \
	    "delete -all" >rwatch.out &&
	test_debug "cat rwatch.out" &&
	grep "^1: stopped: watchpoint 1 ([0-9]*) in " rwatch.out
'
test_expect_success GDB 'watch rejects bad arguments' '
	thrip $jobid "watch -read" "watch x -read -access" \
	    "watch x -if" >wbad.out &&
	test_debug "cat wbad.out" &&
	grep "^error: an expression is required" wbad.out &&
	grep "^error: -read and -access cannot be combined" wbad.out &&
	grep "^error: -if requires a condition" wbad.out
'
test_expect_success GDB 'a stop set halts other tasks when a breakpoint hits' '
	thrip $jobid "[1] break debug_tick -stop [all]" "[1] actions" \
	    cont status "delete -all" >stopset.out &&
	test_debug "cat stopset.out" &&
	grep "hits 0, stop \[all\]" stopset.out &&
	grep "^1: stopped: breakpoint 1 in debug_tick" stopset.out &&
	grep "^0,2-3: stopped\$" stopset.out
'
test_expect_success GDB 'break rejects a bad stop set' '
	thrip $jobid "break main -stop" "break main -stop []" \
	    "break main -stop [nosuch]" >stopbad.out &&
	test_debug "cat stopbad.out" &&
	grep "^error: -stop requires a set" stopbad.out &&
	grep "^error: -stop \[\] is not supported" stopbad.out &&
	grep "^error: no set named nosuch" stopbad.out
'
test_expect_success GDB 'a barrier holds tasks until all of them reach it' '
	thrip $jobid "[0-1] barrier debug_tick" "[0] cont" status \
	    "viewset held" "[0] go" "[1] cont" "viewset held" \
	    "delete -all" >barrier.out &&
	test_debug "cat barrier.out" &&
	grep "^0-1: barrier 1\$" barrier.out &&
	grep "^0: stopped/held: barrier 1 in debug_tick" barrier.out &&
	grep "^held: 0\$" barrier.out &&
	grep "^error: the stopped tasks are held at a barrier" barrier.out &&
	grep "^barrier 1 satisfied" barrier.out &&
	grep "^held: (empty)" barrier.out
'
test_expect_success GDB 'deleting a barrier releases its tasks' '
	thrip $jobid "[0-1] barrier debug_tick" "[0] cont" "delete 1" \
	    status >barrier2.out &&
	test_debug "cat barrier2.out" &&
	grep "^0: released from barrier 1" barrier2.out &&
	test $(grep -c "held" barrier2.out) -eq 1
'
test_expect_success GDB 'barrier rejects bad arguments' '
	thrip $jobid barrier "barrier a b" "barrier main" "barrier main" \
	    "delete -all" >barrier3.out &&
	test_debug "cat barrier3.out" &&
	test $(grep -c "^error: one location is required" barrier3.out) -eq 2 &&
	grep "^error: barrier 1 is at main" barrier3.out
'
test_expect_success GDB 'export writes commands that input sets again' '
	thrip $jobid "[0-1] break debug_tick -count 3 -stop [all]" \
	    "[2] watch debug_counter" "barrier main" "export ap.hpd" \
	    "delete -all" "input ap.hpd" actions "delete -all" >export.out &&
	test_debug "cat export.out ap.hpd" &&
	cat >ap.expected <<-EOF &&
	[0-1] break debug_tick -count 3 -stop [all]
	[2] watch debug_counter
	[all] barrier main
	EOF
	test_cmp ap.expected ap.hpd &&
	grep "^0-1: breakpoint 4\$" export.out &&
	grep "^2: watchpoint 5\$" export.out &&
	grep "^0-3: barrier 6\$" export.out
'
test_expect_success GDB 'export and input require a file' '
	thrip_none $jobid export input "input nonexistent" >input.out &&
	test_debug "cat input.out" &&
	test $(grep -c "^error: a file is required" input.out) -eq 2 &&
	grep "^error: No such file" input.out
'
test_expect_success GDB 'defset names a set for focus and prefixes' '
	thrip $jobid "defset left [0:1]" "defset right 2-3" viewset \
	    "[right] print 1+1" "focus left" "print 2+2" "whichsets all" \
	    "undefset left" "viewset left" "undefset -all" viewset >sets.out &&
	test_debug "cat sets.out" &&
	grep "^left: 0:1\$" sets.out &&
	grep "^left: 0-1 (from 0:1)\$" sets.out &&
	grep "^right: 2-3\$" sets.out &&
	grep "^all: 0-3\$" sets.out &&
	grep "^2-3: 2\$" sets.out &&
	grep "^focus: left\$" sets.out &&
	grep "^0-1: 4\$" sets.out &&
	grep "^0-1: all left stopped runnable\$" sets.out &&
	grep "^2-3: all right stopped runnable\$" sets.out &&
	grep "^error: no set named left" sets.out &&
	test $(grep -c "^right:" sets.out) -eq 2 &&
	tail -4 sets.out | test_must_fail grep "^right:"
'
test_expect_success GDB 'a set may select threads' '
	thrip $jobid "[1.1] print \$_thread" "[*.2] print \$_thread" \
	    "[0.1,1.2] print \$_thread" "[1.1:2] print \$_thread" \
	    "[0.1,1.2] where 1" "[0.9] print 1" >threads.out &&
	test_debug "cat threads.out" &&
	grep "^1.1: 1\$" threads.out &&
	grep "^0.2,1.2,2.2,3.2: 2\$" threads.out &&
	grep "^0.1: 1\$" threads.out &&
	test $(grep -c "^1.2: 2\$" threads.out) -eq 2 &&
	grep "^0 \[target-0\]:" threads.out &&
	grep "^1 \[worker\]:" threads.out &&
	grep "^0: no threads in the set" threads.out
'
test_expect_success GDB 'a set is evaluated when used, unless it begins with !' '
	thrip $jobid "[1] go" "defset dyn [running]" "defset sta [!running]" \
	    "focus [!stopped]" "[1] halt" "viewset dyn sta" "print 1" \
	    "focus all" >static.out &&
	test_debug "cat static.out" &&
	grep "^sta: 1\$" static.out &&
	grep "^focus: 0,2-3\$" static.out &&
	grep "^dyn: (empty) (from running)" static.out &&
	grep "^sta: 1\$" static.out &&
	grep "^0,2-3: 1\$" static.out
'
test_expect_success GDB 'exec selects tasks by executable' '
	thrip $jobid "defset ex [exec(gdbmi-target)]" "viewset ex" \
	    "[exec($TARGET)] print 1" "[exec(nosuch)] print 1" >exec3.out &&
	test_debug "cat exec3.out" &&
	grep "^ex: 0-3 (from exec(gdbmi-target))" exec3.out &&
	grep "^0-3: 1\$" exec3.out &&
	grep "^error: the set is empty" exec3.out
'
test_expect_success 'a command may be an unambiguous prefix' '
	thrip_none $jobid "stat" "a" "zzz" >prefixcmd.out &&
	test_debug "cat prefixcmd.out" &&
	grep "^error: a is ambiguous: actions, alias, assign, attach" \
	    prefixcmd.out &&
	grep "^unknown command: zzz" prefixcmd.out
'
test_expect_success GDB 'alias defines commands, with a set prefix' '
	thrip $jobid "alias pp \"print 1+1; print 2+2\"" pp "[0] pp" \
	    "[1] alias one \"print 3+3\"" one alias "alias status x" \
	    "unalias pp" pp "unalias nosuch" >alias.out &&
	test_debug "cat alias.out" &&
	grep "^0-3: 2\$" alias.out &&
	grep "^0-3: 4\$" alias.out &&
	grep "^0: 4\$" alias.out &&
	grep "^1: 6\$" alias.out &&
	grep "^one: \[1\] print 3+3\$" alias.out &&
	grep "^error: status is a command" alias.out &&
	grep "^unknown command: pp" alias.out &&
	grep "^warning: no alias named nosuch" alias.out
'
test_expect_success GDB 'history lists commands, and ! runs them again' '
	thrip $jobid "print 1+1" "print 2+2" history "!1" "!-1" "!!" \
	    "!print 1" "!nosuch" "!99" >hist.out &&
	test_debug "cat hist.out" &&
	grep "^    1  print 1+1\$" hist.out &&
	grep "^    3  history\$" hist.out &&
	test $(grep -c "^0-3: 2\$" hist.out) -eq 5 &&
	grep "^error: no command in the history begins with nosuch" hist.out &&
	grep "^error: no command 99 in the history" hist.out
'
test_expect_success GDB 'set changes debugger variables, and unset restores them' '
	thrip $jobid "set MAX_LEVELS = 1" "[0] where" "set MAX_LEVELS" \
	    "unset MAX_LEVELS" "set MAX_LEVELS" "set MODE = bogus" \
	    "set NOSUCH = 1" "set MAX_LIST = 0" set >setvar.out &&
	test_debug "cat setvar.out" &&
	test $(grep -c "^  #" setvar.out) -eq 2 &&
	grep "^MAX_LEVELS = .1.\$" setvar.out &&
	grep "^MAX_LEVELS = .20.\$" setvar.out &&
	grep "^error: MODE may be MULTILEVEL, PROCESSES" setvar.out &&
	grep "^error: no variable named NOSUCH" setvar.out &&
	grep "^error: MAX_LIST requires a positive integer" setvar.out &&
	grep "^STOP_MODEL = .ALL.\$" setvar.out
'
test_expect_success GDB 'log copies commands and output to a file' '
	rm -f log.all log.in log.quiet &&
	thrip $jobid "log log.all" "print 3*3" "log log.all -off" \
	    "log log.in -input" "print 4*4" "log log.quiet -quiet" "print 5*5" \
	    "print nosuch" log "log log.in -off" "log log.quiet -off" \
	    >log.out &&
	test_debug "cat log.out log.all log.in log.quiet" &&
	test "$(head -2 log.all)" = "$(printf "print 3*3\n0-3: 9")" &&
	grep "^print 4\*4\$" log.in &&
	test_must_fail grep "0-3: 16" log.in &&
	grep "^0-3: 25\$" log.quiet &&
	test_must_fail grep "^0-3: 25" log.out &&
	grep "^log.in: input\$" log.quiet
'
test_expect_success GDB 'input reads continued lines, and .hpdinit is read' '
	printf "print 1 \\\\\n+ 2\nalias seven \"print 7\"\n" >cmds.hpd &&
	cp cmds.hpd .hpdinit &&
	thrip $jobid "input cmds.hpd" seven >input2.out &&
	rm .hpdinit &&
	test_debug "cat input2.out" &&
	test $(grep -c "^0-3: 3\$" input2.out) -eq 2 &&
	grep "^0-3: 7\$" input2.out
'
test_expect_success GDB 'info shows the debugger environment' '
	thrip_none $jobid info >info.out &&
	test_debug "cat info.out" &&
	grep "^standard: *HPD Version 1" info.out &&
	grep "^job: .*4 tasks" info.out
'
test_expect_success GDB 'list shows source lines' '
	thrip $jobid "[1] break debug_tick" "[1] cont" "[1] list -length 3" \
	    "[1] list -length 2" "[1] list debug_tick -length 2" \
	    "[1] list 88 -length 1" "[1] list #gdbmi-target.c#55 -length 1" \
	    "[1] list \$EXEC -length -2" "[1] list 9999" "[0-1] list nosuch" \
	    "delete -all" >list.out &&
	test_debug "cat list.out" &&
	test "$(sed -n 4,8p list.out | cut -c1-2)" = "$(printf "40\n41\n42\n43\n44")" &&
	grep "^40	{\$" list.out &&
	grep "^39	void debug_tick (void)\$" list.out &&
	grep "^88	        debug_tick ();" list.out &&
	grep "^55	    while (!debug_exit) {" list.out &&
	grep "^(no lines)" list.out &&
	grep "^error: .*nosuch" list.out
'
test_expect_success GDB 'what shows the type and storage of a name' '
	thrip $jobid "[1] what debug_counter" "[1] what nosuch" "what" >what.out &&
	test_debug "cat what.out" &&
	grep "type = volatile unsigned long" what.out &&
	grep "static storage" what.out &&
	grep "No symbol \"nosuch\"" what.out &&
	grep "^error: a name is required" what.out
'
test_expect_success GDB 'assign sets a scalar' '
	thrip $jobid "assign debug_exit 0" "[1] assign debug_counter 7" \
	    "[1] print debug_counter" "assign nosuch 3" "assign debug_exit" \
	    "[1] assign main 1" >assign.out &&
	test_debug "cat assign.out" &&
	grep "^0-3: 0\$" assign.out &&
	test $(grep -c "^1: 7\$" assign.out) -eq 2 &&
	grep "nosuch is not a variable" assign.out &&
	grep "^error: a target and a value are required" assign.out
'
test_expect_success GDB 'print -name, -index, and -format' '
	thrip $jobid "[1] print 255 -format x" "[1] print 5 -format b" \
	    "[1] print 7 -name -format d4" "[1] print 2.5 -format f6.2" \
	    "[1] print \"ab\" -index" "[1] print 1 -format z" >pfmt.out &&
	test_debug "cat pfmt.out" &&
	grep "^1: 0xff\$" pfmt.out &&
	grep "^1: 101\$" pfmt.out &&
	grep "^1: 7 =    7\$" pfmt.out &&
	grep "^1: 2.50  \$" pfmt.out &&
	grep "^1: \"ab\"" pfmt.out &&
	grep "^error: invalid format: z" pfmt.out
'
test_expect_success GDB 'where -args shows the arguments of each frame' '
	thrip $jobid "[1] break debug_tick" "[1] cont" "[1] thread none" \
	    "[1] where -args" "where -args -tree" "delete -all" >wargs.out &&
	test_debug "cat wargs.out" &&
	grep "#0 debug_tick () at" wargs.out &&
	grep -E "#1 (main \(argc=.*, argv=.*\)|worker \(arg=.*\)) at" \
	    wargs.out &&
	grep "^error: -args cannot be combined" wargs.out
'
test_expect_success GDB 'step N steps N lines' '
	thrip $jobid "[1] break debug_tick" "[1] cont" "[1] delete -all" \
	    "[1] step 2 -over" "[1] step 0" "[1] step 2 -finish" >stepn.out &&
	test_debug "cat stepn.out" &&
	grep "^1: stopped: step in" stepn.out &&
	grep "^error: the count must be positive" stepn.out &&
	grep "^error: -finish does not take a count" stepn.out
'
test_expect_success GDB 'status -mpi lists hosts, pids, and executables' '
	thrip $jobid "status -mpi" "status -bogus" >smpi.out &&
	test_debug "cat smpi.out" &&
	grep "^ TASK STATE" smpi.out &&
	test $(grep -c "stopped .*gdbmi-target\$" smpi.out) -eq 4 &&
	grep "^error: unknown option: -bogus" smpi.out
'
test_expect_success GDB 'state sets select tasks by state' '
	thrip $jobid "[1] go" "viewset running" "[running] halt" \
	    "[running] status" "viewset stopped" >statesets.out &&
	test_debug "cat statesets.out" &&
	grep "^running: 1\$" statesets.out &&
	grep "^error: no tasks are running" statesets.out &&
	grep "^stopped: 0-3\$" statesets.out
'
test_expect_success GDB 'defset rejects bad names and sets' '
	thrip $jobid "defset all 1" "defset stopped 1" "defset x" \
	    "defset y nosuch" "undefset nosuch" "[nosuch] status" >setbad.out &&
	test_debug "cat setbad.out" &&
	test $(grep -c "^error: invalid set name" setbad.out) -eq 2 &&
	grep "^error: a name and a set are required" setbad.out &&
	test $(grep -c "^error: no set named nosuch" setbad.out) -eq 3
'
test_expect_success GDB 'delete requires an argument' '
	thrip $jobid "[1] delete" >bpdel.out &&
	grep "^error: a breakpoint list" bpdel.out
'
test_expect_success GDB 'cont -waitany returns when any task stops' '
	thrip $jobid "[1] break debug_tick" "[0-1] cont -waitany" \
	    >any.out &&
	test_debug "cat any.out" &&
	grep "^1: stopped: breakpoint 1 in debug_tick" any.out
'
test_expect_success GDB 'step enters, finishes, and steps over a call' '
	thrip $jobid "focus 1" "thread 1" "break debug_tick" cont \
	    "delete -all" step step finish next "step -bogus" >step.out &&
	test_debug "cat step.out" &&
	grep "^1: stopped: step in main () at .*:88" step.out &&
	grep "^1: stopped: step in debug_tick () at .*:41" step.out &&
	grep "^1: stopped: step in main () at .*:89" step.out &&
	grep "^1: stopped: step in main () at .*:87" step.out &&
	grep "^error: unknown option: -bogus" step.out
'
test_expect_success GDB 'break -count and -if set an ignore count and condition' '
	thrip $jobid "focus 1" \
	    "break debug_tick -count 3 -if debug_counter >= 0" actions \
	    cont actions "delete -all" >bpcount.out &&
	test_debug "cat bpcount.out" &&
	grep "if debug_counter >= 0, ignore next 2 hits, hits 0" bpcount.out &&
	grep "^1: stopped: breakpoint 1 in debug_tick" bpcount.out &&
	grep "if debug_counter >= 0, hits 3$" bpcount.out
'
test_expect_success GDB 'break -if stops only where the condition is true' '
	thrip $jobid "focus 1" "print debug_counter = 0" \
	    "break debug_tick -if debug_counter >= 5" cont \
	    "print debug_counter >= 5" "delete -all" >bpif.out &&
	test_debug "cat bpif.out" &&
	grep "^1: stopped: breakpoint 1 in debug_tick" bpif.out &&
	grep "^1: 1\$" bpif.out
'
test_expect_success GDB 'break rejects a bad -count' '
	thrip $jobid "break debug_tick -count 0" \
	    "break debug_tick -count x" "break -if x" >bpbad.out &&
	test_debug "cat bpbad.out" &&
	test $(grep -c "^error: -count requires a positive integer" bpbad.out) -eq 2 &&
	grep "^error: one location is required" bpbad.out
'
test_expect_success GDB 'step with no stopped tasks says so' '
	thrip_none $jobid step >nostep.out &&
	grep "no tasks are stopped" nostep.out
'
test_expect_success GDB 'detach resumes tasks with breakpoints removed' '
	thrip $jobid "break debug_tick" detach status >detach.out &&
	test_debug "cat detach.out" &&
	grep "^0-3: detached\$" detach.out &&
	test $(wc -l <detach.out) -eq 3 &&
	test_wait_until "test \$(flux jobs -no {state} $jobid) = RUN"
'
test_expect_success GDB 'a task held by another session is reported' '
	(echo "focus 0"; echo "attach $jobid"; sleep 5) \
	    | flux thrip -t 30 >held1.out &
	pid=$! &&
	test_wait_until "grep -q stopped held1.out" &&
	(echo "focus 0-1"; echo "attach $jobid") \
	    | flux thrip -t 30 >held2.out &&
	wait $pid &&
	test_debug "cat held1.out held2.out" &&
	grep "^0: detached: owned by another" held2.out &&
	grep "^1: stopped" held2.out
'
test_expect_success GDB 'cancel the job' '
	flux cancel $jobid &&
	flux job wait-event -t 30 $jobid clean
'
test_expect_success GDB 'flux thrip of an inactive job fails' '
	test_must_fail flux thrip attach $jobid </dev/null 2>inactive.err &&
	grep "no running tasks" inactive.err
'
test_expect_success GDB 'a task stopped by a signal is reported' '
	jobid=$(flux submit -n1 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	pid=$(flux job hostpids $jobid | cut -d: -f2) &&
	(echo go; sleep 1; kill -SEGV $pid; sleep 1; echo status) \
	    | flux thrip attach $jobid >segv.out &&
	test_debug "cat segv.out" &&
	grep "^0: stopped: SIGSEGV in " segv.out &&
	flux job wait-event -t 30 $jobid clean &&
	test_expect_code 139 flux job status $jobid
'
test_expect_success GDB 'start a job to cancel' '
	jobid=$(flux submit -n1 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start
'
test_expect_success GDB,NO_CHAIN_LINT 'a canceled job is reported as detached with the signal' '
	(test_wait_until -i 600 "test -f canceled.done"; echo status) \
	    | flux thrip attach $jobid >canceled.out &
	pid=$! &&
	test_wait_until "grep -q stopped canceled.out" &&
	flux cancel $jobid &&
	flux job wait-event -t 30 $jobid finish &&
	touch canceled.done &&
	wait $pid &&
	test_debug "cat canceled.out" &&
	grep "^0: detached: tasks are being sent SIGTERM" canceled.out &&
	flux job wait-event -t 30 $jobid clean
'
test_expect_success GDB 'a job completes normally if it exits while attached' '
	jobid=$(flux submit -n1 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	thrip $jobid "print debug_exit = 3" cont >exit.out &&
	test_debug "cat exit.out" &&
	grep "^0: exited: exit code 3" exit.out &&
	flux job wait-event -t 30 $jobid clean &&
	test_expect_code 3 flux job status $jobid
'
test_expect_success GDB,PTRACE_ANY 'a task stopped in exec can be continued' '
	jobid=$(flux submit -n1 -o stop-tasks-in-exec $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	thrip $jobid "break main" c >exec2.out &&
	test_debug "cat exec2.out" &&
	grep "^0: stopped: breakpoint 1 in main " exec2.out &&
	flux cancel $jobid
'
test_expect_success GDB 'flux thrip load starts tasks stopped and attached' '
	echo "status" | flux thrip -t 30 load -N2 -n4 $TARGET >load.out &&
	test_debug "cat load.out" &&
	grep "gdbmi-target: job .*, 4 tasks loaded" load.out &&
	grep "^0-3: stopped" load.out &&
	flux job wait-event -t 30 $(flux job last) clean
'
test_expect_success GDB 'run starts the tasks at the actionpoints of the session' '
	cat >run.in <<-EOF &&
	break debug_tick
	watch debug_counter
	disable 2
	run
	wait
	actions
	print debug_exit = 4
	delete -all
	cont
	EOF
	flux thrip -t 30 load -n2 $TARGET <run.in >run.out &&
	test_debug "cat run.out" &&
	grep "^0-1: stopped: breakpoint 1 in debug_tick " run.out &&
	grep "^  2: .*watchpoint disabled" run.out &&
	grep "0-1: exited: exit code 4" run.out &&
	flux job wait-event -t 30 $(flux job last) clean &&
	test_expect_code 4 flux job status $(flux job last)
'
test_expect_success GDB 'load -copies sets the number of tasks' '
	echo status | flux thrip -t 30 load $TARGET -copies 3 >copies.out &&
	test_debug "cat copies.out" &&
	grep "3 tasks loaded" copies.out &&
	grep "^0-2: stopped" copies.out
'
test_expect_success GDB 'load at the prompt finds the executable in PATH' '
	cat >loadp.in <<-EOF &&
	set EXECUTABLE_PATH = $(dirname $TARGET)
	load gdbmi-target -copies 2
	info
	EOF
	flux thrip -t 30 <loadp.in >loadp.out &&
	test_debug "cat loadp.out" &&
	grep "^$TARGET: job .*, 2 tasks loaded" loadp.out &&
	grep "^job: .*, 2 tasks, launched by the session" loadp.out
'
test_expect_success 'load of an unknown executable fails' '
	echo "load nosuch-executable" | flux thrip >loadbad.out &&
	grep "nosuch-executable: executable not found" loadbad.out
'
test_expect_success 'load -copies requires a positive integer' '
	echo "load $TARGET -copies 0" | flux thrip >loadbad2.out &&
	grep "positive integer" loadbad2.out
'
test_expect_success GDB 'run fails while tasks of the launched job are attached' '
	jobid=$(flux submit -n1 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	cat >rerunbusy.in <<-EOF &&
	run
	run
	load $TARGET
	attach $jobid
	info
	EOF
	flux thrip -t 30 load -n1 $TARGET <rerunbusy.in >rerunbusy.out &&
	test_debug "cat rerunbusy.out" &&
	test $(grep -c "are attached, see .detach. or .kill." rerunbusy.out) \
	    -eq 3 &&
	test $(grep -c "1 tasks loaded" rerunbusy.out) -eq 1 &&
	flux cancel $jobid
'
test_expect_success GDB 'load fails while tasks of an attached job are attached' '
	jobid=$(flux submit -n1 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	thrip $jobid "load $TARGET" detach "load $TARGET" >loadatt.out &&
	test_debug "cat loadatt.out" &&
	grep "are attached, see .detach. or .kill." loadatt.out &&
	grep "1 tasks loaded" loadatt.out &&
	test "$(flux jobs -no {state} $jobid)" = RUN &&
	flux cancel $jobid
'
test_expect_success GDB 'submit a held job' '
	jobid=$(flux submit --urgency=hold -n1 $TARGET)
'
test_expect_success GDB,NO_CHAIN_LINT 'attach JOBID reports a pending job until it starts' '
	(sleep 1; flux job urgency $jobid default) &
	pid=$! &&
	echo status | flux thrip -t 30 attach $jobid >pending.out &&
	wait $pid &&
	test_debug "cat pending.out" &&
	grep "^job .* is pending, waiting for it to start" pending.out &&
	grep "^job .* started, waiting for its tasks" pending.out &&
	grep "^0: stopped" pending.out &&
	flux cancel $jobid
'
test_expect_success GDB 'submit another held job' '
	jobid=$(flux submit --urgency=hold -n1 $TARGET)
'
test_expect_success GDB,NO_CHAIN_LINT 'attach JOBID of a job canceled while pending fails' '
	(sleep 1; flux cancel $jobid) &
	pid=$! &&
	test_must_fail flux thrip -t 30 attach $jobid </dev/null \
	    >pendcancel.out 2>pendcancel.err &&
	wait $pid &&
	test_debug "cat pendcancel.out pendcancel.err" &&
	grep "is pending" pendcancel.out &&
	grep "has no running tasks" pendcancel.err
'
test_expect_success GDB 'a set prefix selects the tasks that attach JOBID attaches' '
	jobid=$(flux submit -n4 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	printf "[1,3] attach $jobid\nstatus\n" | flux thrip -t 30 >prefixatt.out &&
	test_debug "cat prefixatt.out" &&
	test "$(cat prefixatt.out)" = "$(printf "1,3: stopped\n1,3: stopped")" &&
	flux cancel $jobid
'
test_expect_success GDB 'detach of a launched job lets it run to completion' '
	printf "detach\nquit\n" >detload.in &&
	flux thrip -t 30 load -n2 sh -c "exit 4" <detload.in >detload.out &&
	test_debug "cat detload.out" &&
	grep "^0-1: detached" detload.out &&
	flux job wait-event -t 30 $(flux job last) clean &&
	test_expect_code 4 flux job status $(flux job last)
'
test_expect_success GDB 'run with arguments replaces a job that has not run' '
	printf "run --name\ninfo\n" >notrun.in &&
	flux thrip -t 30 load -n1 $TARGET <notrun.in >notrun.out &&
	test_debug "cat notrun.out" &&
	test $(grep -c "1 tasks loaded" notrun.out) -eq 2
'
test_expect_success GDB 'a run after kill restarts the job, keeping actionpoints' '
	cat >rerun.in <<-EOF &&
	break debug_tick
	run
	wait
	kill
	run
	wait
	info
	EOF
	flux thrip -t 30 load -n1 $TARGET <rerun.in >rerun.out &&
	test_debug "cat rerun.out" &&
	test $(grep -c "1 tasks loaded" rerun.out) -eq 2 &&
	test $(grep -c "^0: stopped: breakpoint 1 in debug_tick" rerun.out) -eq 2 &&
	flux jobs -a -o "{id.f58} {result}" >rerun.jobs &&
	test_debug "cat rerun.jobs" &&
	test $(grep -c CANCELED rerun.jobs) -ge 2
'
test_expect_success GDB 'run passes new arguments and redirects output' '
	cat >args.in <<-\EOF &&
	run -c "echo $1 $2" x a b >args.stdout
	wait
	EOF
	flux thrip -t 30 load -n1 /bin/sh <args.in >args.out &&
	test_debug "cat args.out args.stdout" &&
	grep "^0: exited: exit code 0" args.out &&
	test "$(cat args.stdout)" = "a b"
'
test_expect_success GDB 'the output of a launched job is shown' '
	printf "run\nwait\n" | flux thrip -t 30 \
	    load -n2 --label-io sh -c "echo hello" >output.out &&
	test_debug "cat output.out" &&
	grep "^0: hello" output.out &&
	grep "^1: hello" output.out
'
test_expect_success GDB 'proginput sends standard input to the tasks' '
	printf "run\nproginput\nline1\nline2\n" >proginput.in &&
	flux thrip -t 30 load -n2 cat <proginput.in >proginput.out &&
	flux job eventlog -p guest.input $(flux job last) >proginput.log &&
	test_debug "cat proginput.log" &&
	grep "rank=\"all\" data=\"line1" proginput.log &&
	grep "rank=\"all\" data=\"line2" proginput.log &&
	grep "eof=true" proginput.log
'
test_expect_success GDB 'proginput TEXT and -eof send a line and close input' '
	printf "run\nproginput hi\nproginput -eof\nwait\n" >proginput2.in &&
	flux thrip -t 30 load -n1 cat <proginput2.in >proginput2.out &&
	test_debug "cat proginput2.out" &&
	grep "^hi" proginput2.out &&
	grep "^0: exited: exit code 0" proginput2.out
'
test_expect_success GDB 'proginput fails if the job reads input from a file' '
	printf "proginput hi\n" >proginput3.in &&
	flux thrip -t 30 load -n1 --input=/dev/null cat \
	    <proginput3.in >proginput3.out &&
	test_debug "cat proginput3.out" &&
	grep "the job does not take input from flux thrip" proginput3.out
'
test_expect_success GDB 'kill of some tasks kills them through gdb' '
	cat >kill.in <<-EOF &&
	[1] kill
	status
	EOF
	flux thrip -t 30 load -n2 $TARGET <kill.in >kill.out &&
	test_debug "cat kill.out" &&
	grep "^1: exited: killed by SIGKILL" kill.out &&
	grep "^0: stopped" kill.out
'
test_expect_success GDB 'kill of all tasks cancels the job' '
	printf "kill\nstatus\ninfo\n" >killall.in &&
	flux thrip -t 30 load -n2 $TARGET <killall.in >killall.out &&
	test_debug "cat killall.out" &&
	flux job wait-event -t 30 $(flux job last) clean &&
	test "$(flux jobs -no {result} $(flux job last))" = CANCELED
'
test_expect_success GDB 'kill of tasks of an attached job warns of exit-timeout' '
	jobid=$(flux submit -n2 $TARGET) &&
	flux job wait-event -t 30 -p exec $jobid shell.start &&
	thrip $jobid "[0] kill" >killatt.out &&
	test_debug "cat killatt.out" &&
	grep "^0: exited: killed by SIGKILL" killatt.out &&
	grep "warning: the job ends when its exit-timeout expires" killatt.out &&
	flux cancel $jobid
'
test_expect_success GDB 'flux thrip run starts the job and exits when it does' '
	echo wait | flux thrip -t 30 run -n2 sh -c "exit 5" >cmdrun.out &&
	test_debug "cat cmdrun.out" &&
	grep "^0-1: exited: exit code 5" cmdrun.out
'
test_expect_success GDB 'quit cancels a job that the session launched' '
	echo quit | flux thrip -t 30 load -n1 $TARGET >quit.out &&
	test_debug "cat quit.out" &&
	flux job wait-event -t 30 $(flux job last) clean &&
	test "$(flux jobs -no {result} $(flux job last))" = CANCELED
'
# A guest job: the IMP reports an instance owner other than the job user.
test_have_guest_signing && test_set_prereq GUEST_SIGNING
test_expect_success GUEST_SIGNING 'flux thrip reports a job of a guest' '
	cat >guest.sh <<-EOF &&
	signed-run $TARGET >/dev/null &
	for i in \$(seq 1 300); do
		flux job last >/dev/null 2>&1 && break
		sleep 0.1
	done
	jobid=\$(flux job last) &&
	flux job wait-event -t 30 -p exec \$jobid shell.start &&
	flux thrip attach \$jobid </dev/null
	EOF
	env FLUX_IMP_EXEC_USERID=$(($(id -u)+1)) \
	    flux start sh guest.sh >guest.out 2>guest.err;
	test_debug "cat guest.out guest.err" &&
	grep "only jobs of the instance owner can be debugged" guest.out
'
test_done
