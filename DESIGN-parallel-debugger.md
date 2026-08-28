# Design: Job-scoped parallel debugger framework for Flux

Status: **Phase 1 — design (this document).** No functional code lands with
this document; see the roadmap in the final section for how the
implementation is phased.

This document describes a parallel-debugging *framework* built into
flux-core, together with a minimal reference front end that exercises every
backend capability. It records the design decisions agreed for the project
and the phased roadmap for building it.

---

## 1. Goals and non-goals

### Goals

- Provide a **job-scoped parallel-debug framework** inside flux-core: the
  distributed machinery needed to attach a debugger to every task of a
  running Flux job, drive those debuggers as a group, and reduce their
  output back to a human-comprehensible summary.
- Ship a **minimal reference front end** — a small Python client — capable
  of exercising *every* backend capability. Its purpose is validation and
  demonstration, not polish.
- Give the operator **full gdb power** (arbitrary gdb commands, not a fixed
  menu), **scalable group control** (target the whole job or an arbitrary
  subset of ranks with one request), and **reduced/merged output** so that a
  10,000-way `backtrace` collapses to a handful of equivalence classes.
- Expose a **reusable node-local gdb service** (tier 2, §2) with a
  documented protocol, so future debug tools — not just this framework's
  front end — can build on the async-MI machinery without reimplementing it.

### Non-goals (this project)

- A polished, interactive `flux-gdb`-style tool is **explicitly out of
  scope**. It is a future, separate subproject that consumes this
  framework's stable command/result protocol. The reference front end here
  is deliberately minimal.
- No pluggable multi-backend abstraction (see decision 1): the framework
  targets gdb/MI only for now.
- No always-on instance-level service: nothing runs when no one is
  debugging (see decision 2).

### Positioning

This framework sits **between STAT and the commercial parallel debuggers**:

- **STAT** (Stack Trace Analysis Tool) gathers and merges stack traces
  across a parallel job into a prefix tree. It is excellent at "where is
  everyone stuck?" but offers only merged stack traces — no interactive
  control, no memory inspection, no breakpoints.
- **TotalView / Linaro DDT** are full commercial parallel debuggers: complete
  gdb-class control at scale, rich GUIs, and commercial licensing.

This project aims for **STAT's scalable reduced output** *plus* **full gdb
control** at the group level — an open, Flux-native middle ground.

---

## 2. Architecture

Four tiers, top to bottom. The middle "shell fabric" is deliberately split
into **two shell plugins** (see decision 6): a fabric/reduction *client*
plugin and a per-shell gdb *service* plugin that owns the async-MI machinery.

```
  +-------------------------------------------------------------+
  |  Reference front end (Python client, minimal)               |
  |  - discovers the shell service from the exec eventlog        |
  |  - sends command requests (rank-set + gdb/MI verb)           |
  |  - renders reduced results (equivalence classes / prefix     |
  |    tree)                                                     |
  +---------------------------|---------------------------------+
                              |  Flux RPC: <uid>-shell-<jobid>.debug
                              v  (leader shell, rank 0)
  ===================== per shell (one per node) ================
  |  TIER 3: Fabric / reduction client plugin (method: debug)   |
  |  - ersatz k-ary tree over flux_shell_rpc_pack (peer shells) |
  |  - broadcast-down / reduce-up; equivalence-class reduction  |
  |  - front-end-facing protocol; rank-set targeting            |
  +---------------------------|---------------------------------+
                              |  local RPC: ..shell..debug-local.*
                              v  (self shell rank; task-set scope)
  +-------------------------------------------------------------+
  |  TIER 2: Per-shell gdb service plugin (methods: debug-local.*)|
  |  - node-local, target-oriented service over local task pids |
  |  - owns the async MI driver object; reusable by other tools |
  +---------------------------|---------------------------------+
                              |  async gdb/MI over pipes (reactor)
                              v
  +-------------------------------------------------------------+
  |  TIER 1: Async gdb/MI driver object (lib; src/shell/debug/) |
  |  - one gdb per task (multi-inferior optional; see §3)       |
  |  - attaches to local task pids from shell task info         |
  |  - non-blocking MI pipes + reactor fd-watchers              |
  |  - tracks per-target stopped/running state                  |
  +-------------------------------------------------------------+
      (unit-tested directly against a toy target)

  Cross-node tree = peer TIER-3 plugins, addressed by shell rank:
       leader r0
        /   |   \
      r1    r2   r3     ersatz k-ary tree over flux_shell_rpc_pack
     ...   ...  ...     broadcast-down / reduce-up
```

Both plugins load into every shell (one per node). Within a shell, tier 3
reaches tier 2 through the shell service; across nodes, peer tier-3 plugins
form the ersatz tree. Tier 2 wraps the tier-1 driver object, which stays a
standalone, unit-testable library.

Key architectural properties, each with its governing decision:

1. **Backend: gdb/MI only.** No backend-abstraction layer; the driver is
   written directly against gdb's Machine Interface. Adding other backends
   later is a deliberate future decision, not something we design around now.
2. **Session lifecycle: job-scoped.** The distributed fabric lives in a
   **shell plugin** that is part of the job, not an instance-level broker
   module. When no job is being debugged, nothing runs. The plugin is only
   active for the lifetime of the job (and only does work once a debug
   session is requested). Living in the shell is also what gives the plugin
   its structural advantage over an external tool — see "Why the shell?"
   below.
3. **Reduction lives in the shell plugin**, over an **ersatz tree among the
   shells** — a k-ary tree built with `kary_parentof` / `kary_childof` and
   gather-up / broadcast-down over `flux_shell_rpc_pack()`, exactly in the
   style of `src/shell/pmi/pmi_exchange.c`. No broker module is loaded to do
   this.
4. **gdb is driven directly inside the shell plugin.** The plugin owns the
   async MI pipes on the shell's reactor. A per-node intermediate agent
   process is a **documented alternative**, not the primary design (see §7.4
   and §3.6). Note the agent's appeal is broader than "the reactor can't keep
   up": it also buys process/fault isolation and lets an otherwise
   license-incompatible MI library (e.g. Python + pygdbmi) be reused, since
   the agent is a separate executable rather than code linked into flux-core.
   It remains secondary because the MI parser is small enough to write in C
   (§3.6), so the primary path keeps everything in one process.
5. **The async gdb/MI driver is a first-class plugin component**, not
   throwaway code: it is a source module in the plugin's own tree (e.g.
   `src/shell/debug/`), and its unit test links that same driver object
   against a toy target. The tested object *is* the driver the plugin uses.
6. **Two plugins, one RPC seam between them** (design-iteration refinement).
   The complex async-MI machinery is isolated in a **per-shell gdb service
   plugin** (tier 2), separate from the **fabric/reduction client plugin**
   (tier 3). Rationale and mechanics:
   - **Code/interface isolation.** The MI driver, command parsing, and
     per-target state are the hairiest part of the project; keeping them out
     of the tree-routing/reduction/protocol code makes both simpler.
   - **Mechanism.** flux-core gives each shell a single service named
     `<uid>-shell-<jobid>`; plugins register *methods* on it via
     `flux_shell_service_register()`. Tier 2 registers node-local,
     target-oriented methods (`debug-local.attach`, `debug-local.command`,
     `debug-local.interrupt`, `debug-local.status`) scoped to *this node's*
     task pids. Tier 3 invokes them with `flux_shell_rpc_pack()` addressed to
     its **own** shell rank.
   - **Reusability.** The node-local gdb service is a stable capability any
     future debug tool can consume — including a direct per-node front end
     that skips the tree entirely (see §9, P3 note).
   - **Positions the fault-isolation move.** Because the seam is an RPC
     boundary, later relocating tier 2 into its own *process* (the per-node
     agent fallback of decision 4, for true fault isolation — see §7.4)
     changes only addressing, not the protocol or tier-3 client. An
     in-process function-call API would not carry that property.
   - **Cost.** A self-addressed RPC round-trips through the broker rather
     than calling in-process; negligible at human-paced debug frequency, and
     an in-process fast path can be added later if streaming volume demands.
7. **Attach uses the shell's native task info, not MPIR** (design-iteration
   refinement). A shell plugin already knows, for each local task, its job
   `rank` and `pid` via `flux_shell_task_info_unpack` (iterating with
   `flux_shell_task_first`/`_next`), plus the global `flux_shell_get_taskmap`
   / `flux_shell_get_hostlist` and per-task lifecycle hooks. The tier-2
   service therefore attaches gdb to local pids directly and needs **none of
   the MPIR proctable/tool-daemon machinery**, which exists to serve an
   *external* debugger the global process table. MPIR is retained only as
   precedent and as a coexistence constraint (§7.5). See "Why the shell?".

### Why the shell? (the structural advantage)

Placing the debugger in a shell plugin gives it the same structural
advantage that Flux's *in-shell* MPIR support enjoys, and for the same
reason: the shell is already the process that launched the tasks, so it sits
where the information and control points are.

- **It already knows rank ↔ pid.** No proctable gather/serialize/serve step
  is needed to find what to attach to; `flux_shell_task_info_unpack` yields
  each local task's `rank` and `pid` directly.
- **It has task lifecycle hooks.** `task.exec`, `task.fork`, `shell.start`,
  `task.exit` let the plugin act at exactly the right moments — e.g. hold a
  task at `execve` to attach before user code, or tear a backend down when a
  task exits.
- **It has native topology.** `flux_shell_get_taskmap` /
  `flux_shell_get_hostlist` / `flux_shell_rank_info_unpack` and shell
  rank/size give everything needed to build the ersatz tree and any rank →
  host mapping — again without the proctable.

This is why MPIR, which was originally assumed to be a key building block, is
**not** on the critical path: MPIR's job is to hand a *external* tool the
things an in-shell plugin already has. See §8 for what genuinely carries over
(the shell task/lifecycle APIs and, optionally, the ptrace freeze) versus
what does not (proctable service, tool-daemon launch, `libdebugged`).

---

## 3. Backend: the gdb/MI driver

The backend is built directly on gdb's **Machine Interface (MI)**, the
line-oriented, machine-parseable protocol gdb exposes with
`--interpreter=mi`. The driver pins one MI version — **`mi2`** — and enforces
a **minimum gdb version**; see §3.7 for why and how.

### 3.1 Required mode: async + non-stop

To drive many targets from one single-threaded reactor without blocking, the
driver must run gdb in **asynchronous** mode and, where multiple targets
share a gdb, in **non-stop** mode:

- `-gdb-set mi-async 1` (formerly `target-async`) makes execution commands
  return immediately (`^running`) and deliver completion later as an
  asynchronous `*stopped` record. It **must be set before** run/attach.
- `-gdb-set non-stop on` lets one thread/inferior be examined while others
  keep running, rather than all-stop semantics where any stop freezes
  everything.

**Empirically validated (gdb 17.1):** both settings are accepted (`^done`)
when issued before run. Under this mode, `-exec-run`/`-exec-continue` return
`^running` immediately and the actual stop arrives later as
`*stopped,reason="breakpoint-hit",...`.

### 3.2 Attach model

The tier-2 service attaches gdb to the **local task pids** on its node,
obtained **directly from the shell's task info** — `flux_shell_task_info_unpack`
gives each local task's `rank` and `pid`, iterated with
`flux_shell_task_first`/`_next`. The MPIR proctable service is **not** used
for this (see decision 7 and §8); the plugin already has the mapping natively.

Freeze-at-launch lets the debugger attach before the target runs a single
instruction of user code. Two ways to get it, both shell-plugin mechanisms
independent of the MPIR protocol: reuse the existing `stop-tasks-in-exec`
shell option (the ptrace plugin holds every task at `execve`), or have the
tier-2 plugin register its own `task.exec` hook and stop the task itself.
Recommendation: reuse `stop-tasks-in-exec` when present for consistency with
existing behavior; keep the self-contained `task.exec` path as a fallback.

### 3.3 The stopped-vs-running constraint (validated)

Most target-accessing MI commands — stack unwinding (`-stack-list-frames`),
memory and register reads — **only work while the relevant thread is
stopped**. This was confirmed empirically: issuing `-stack-list-frames
--thread N` against a running thread returns

```
^error,msg="Selected thread is running."
```

until that thread's `*stopped` async record has arrived.

A second, sharper empirical finding: **blocking gdb's own event loop starves
async delivery.** When the driver issued a synchronous `shell sleep` inside
gdb, the pending `*stopped` was not observed until control returned to gdb's
loop. This is the concrete justification for the whole async design: after
issuing a run/continue, the driver **must return to the reactor** to receive
the stop; it cannot busy-wait or block. The command/result protocol (§6)
therefore tracks, per target, whether it is currently stopped or running,
and refuses (or defers) target-accessing commands against running targets.

### 3.4 gdb granularity per node: multi-inferior vs per-task

This was the open item. Two options:

- **One gdb per node, multiple inferiors.** A single gdb process manages all
  local tasks as separate *inferiors* (thread-groups `i1`, `i2`, ...).
  Execution commands scope to an inferior with `--thread-group iN`
  (e.g. `-exec-continue --thread-group i2`, `-exec-interrupt --all`).
- **One gdb per task.** One gdb process per local task pid. The shell already
  multiplexes async I/O across many task processes, so N more child
  processes with N more pipe pairs is squarely within existing shell
  infrastructure.

**Empirical findings (gdb 17.1), which inform the recommendation:**

- Multi-inferior works: `add-inferior -exec <file>` creates a second
  inferior *with its own executable* (each inferior needs its exec set
  individually), and `-exec-run --thread-group i1` / `--thread-group i2`
  started two independent processes running concurrently under non-stop.
- **There is no `-inferior` MI command** (`Undefined MI command: inferior`).
  Switching the *default* inferior context requires
  `-interpreter-exec console "inferior N"`; execution is best scoped with an
  explicit `--thread-group` on each command. This is real extra bookkeeping.
- **`*stopped` records carry `thread-id`, not the inferior id inline**
  (e.g. `...,thread-id="1",stopped-threads=["1"]`). The inferior a thread
  belongs to is learned from the earlier
  `=thread-created,id="N",group-id="iM"` record, so a multi-inferior driver
  must maintain a **thread-id → inferior map** to route each stop back to the
  right task. Breakpoints apply across inferiors sharing symbols (one
  `bkptno` hit by multiple inferiors with distinct `locno`).

**Recommendation: start with one gdb per task; keep multi-inferior as an
optimization behind the same driver API.** Rationale:

- Per-task gdb gives **clean isolation and trivially unambiguous routing**:
  one MI pipe, one target, no thread↔group map, no per-command
  `--thread-group` scoping, no risk of a bug in one inferior perturbing the
  parsing of another's stream. It maps directly onto the shell's existing
  per-task async-I/O model.
- The typical HPC layout is a **small number of tasks per node** (often one
  rank per NUMA domain or per GPU), so the per-node process/fd count is
  modest — the resource argument for multi-inferior is weak at that scale.
- Multi-inferior's advantage (fewer processes/fds on the reactor) only
  matters at very high task-per-node counts. Because the driver presents a
  target-oriented API, a multi-inferior implementation can be added later
  **without changing the fabric or the protocol** — it becomes a
  per-node-density optimization, and the multi-inferior mechanics are
  already validated above for when it is warranted.

The driver API is therefore specified in terms of **targets** (task ranks),
not gdb processes, so either backing strategy satisfies it.

### 3.5 MI record parsing

The driver parses the MI stream into: result records (`^done`, `^running`,
`^error`), async exec records (`*stopped`, `*running`), async status/notify
records (`=thread-created`, `=thread-group-started`, `=breakpoint-created`,
`=library-loaded`, ...), and console/log streams (`~`, `&`). It maintains
per-target state (stopped/running, current frame, last error) from these
records. Every issued command has a **timeout**; a target that does not
answer in time is marked *unresponsive* rather than stalling the reactor.

### 3.6 Existing MI libraries and the build-vs-reuse decision

A survey of existing GDB/MI libraries, and why the recommendation is to
**hand-write the parser in C** for the in-plugin driver.

**The output grammar is small and fixed — it is not the scary part.** The MI
*output* syntax is ~24 grammar productions with exactly three value shapes:
a C-string constant, a tuple (`{...}`, i.e. a dict), and a list (`[...]`).
The record kinds are a closed set: result records
(`^done|running|connected|error|exit`), three async records (`*` exec,
`+` status, `=` notify), and three stream records (`~` console, `@` target,
`&` log). As a sanity check on size, pygdbmi's whole parser is ~390 lines and
its recursive-descent grammar core is ~80–100 lines; a C equivalent is a
couple hundred lines.

**The "hundreds of elements" fear is about the command set, which we do not
model.** The large, open-ended part of MI is the *command* space (`-exec-*`,
`-stack-*`, `-var-*`, `-break-*`, `-data-*`, ...). But the protocol (§6)
passes the raw MI verb through and returns the parsed result *tree* to the
front end, so the driver parses the **envelope, not the contents** — a
`-stack-list-frames` reply is just a generic tuple/list tree it forwards
without interpreting. The only records the driver understands *semantically*
are the dozen listed in §3.5 (result classes; `*stopped`/`*running` with
`reason`/`thread-id`; `=thread-*`/`=thread-group-*` for the thread→inferior
map; stream records; and the `token` prefix to correlate a result with its
command). A dozen, not hundreds. The grammar is also stable across mi2/mi3/mi4
(versions add fields/records, they do not restructure), so a parser that
ignores unknown fields is forward-compatible.

**Licensing rules out the C libraries for *linking* into flux-core.**
flux-core is LGPL-3.0; a linked dependency must be compatible.

| Library    | Lang   | License   | Verdict for an in-plugin (linked) driver |
|------------|--------|-----------|------------------------------------------|
| gdbwire    | C      | GPLv3+    | No — would relicense the combined work to GPLv3. |
| libmigdb   | C/C++  | GPLv2     | No — GPL, and unmaintained. |
| pygdbmi    | Python | MIT       | License-clean, but Python (not linkable into the C plugin). |

**Conclusion / recommendation.** Because the grammar is small, a reusable
library saves little; the real work in the driver is the **asynchronous state
machine** (token↔command correlation, per-target stopped/running, read
buffering, timeouts, teardown) — which is written regardless of parser
origin. Therefore:

- **Primary (option a): in-plugin C driver with a hand-written MI parser.**
  License-clean, small, forward-compatible, and it keeps everything on the
  shell reactor with no extra process or runtime dependency. This is the P2
  plan.
- **Alternative (option b): a separate per-node agent process** (decision 4)
  written in Python using **pygdbmi** (MIT). Choose this for **fault
  isolation** (§7.4) — *not* to save parser LOC, which is negligible. The
  license question also disappears because the agent is a separate executable,
  not linked into flux-core. Cost: a process per node, a Python runtime
  dependency, and an IPC hop between tier 3 and the agent.

### 3.7 Minimum gdb version and MI protocol pinning

To avoid supporting multiple MI protocol dialects, the driver **pins a single
MI version and enforces a minimum gdb version**, both derived from the oldest
distro in flux-core's CI/docker matrix.

**Pin `--interpreter=mi2`.** GDB's own guidance is that `--interpreter=mi`
always tracks the newest dialect and front ends should instead request a
specific version. The MI versions are: mi1 (gdb 5.x), mi2 (gdb 6.0), mi3
(gdb 9.1), mi4 (gdb 14). Pinning `mi2` yields *one* protocol across the whole
matrix — every gdb from the floor through current speaks mi2 identically —
which is exactly the "don't support multiple protocols" goal.

**Minimum gdb version: 8.2.** The floor is set by the oldest gdb in the CI
matrix, which is **el8 (RHEL/Rocky/Oracle 8), gdb 8.2**. This is not merely a
CI artifact: it coincides with the primary production target. LLNL's current
OS is **TOSS 4, based on RHEL 8** (RHEL 8.2–8.10, whose base-OS gdb is 8.2),
and the flagship system **El Capitan runs TOSS 4** — so the CI floor and the
real deployment floor are the same. (On TOSS 4 a user may opt into a newer
gdb via a `gcc-toolset` module; the version check accepts that transparently.)
All required features exist at 8.2: `non-stop` (gdb 7.0), the `mi-async` set
name (gdb 7.8, renamed from `target-async`), MI `--thread-group` scoping, and
MI attach to a pid. Note that **el8 is the *only* matrix distro without
mi3** — focal ships gdb 9.2, el9 gdb 10.2, and everything newer has mi3+. So
mi2 is required *solely* because of el8/TOSS 4; once TOSS 5 (RHEL 9, gdb
≥10.2) supplants it and el8 leaves the matrix, the floor can rise to 9.1+ and
the pin can move to mi3 with no other design change.

**Enforce it, don't degrade.** At attach the driver reads the gdb version
(from the `--version` banner, or `-list-features` / the version fields in the
startup records) and, if it is below the minimum, **fails with a clear error**
("gdb >= 8.2 required, found X.Y") rather than attempting to speak an
unsupported dialect or silently missing features. Requesting `--interpreter=mi2`
on a gdb too old to provide it also fails fast, but the explicit version check
gives a better message and guards the *feature* floor (8.2), which is higher
than the bare mi2 floor (6.0).

**One mi2 wart to handle.** The output for multi-location breakpoints is
syntactically malformed in mi2 and was corrected in mi3. GDB provides an
opt-in to get the mi3-correct output while staying on mi2 (an MI command in
the `-fix-multi-location-breakpoint-output` family — exact spelling to be
confirmed in P2). The driver should enable it at startup so breakpoint
records parse cleanly on the mi2 pin.

**The mi2 pin is not tech debt with a clock on it.** Two facts make this a
low-stakes, low-urgency choice rather than something to migrate off quickly:

- *The mi2→mi3 delta is tiny.* mi3 (gdb 9.1) has essentially one breaking
  change over mi2 — the multi-location breakpoint output format above — plus
  one added optional frame field (`addr_flags`). The output envelope and
  value grammar are otherwise identical. Since the parser handles the generic
  envelope and **ignores unknown fields** (so `addr_flags` is a non-issue),
  and since enabling the multi-location fix above already makes gdb emit the
  *mi3-format* breakpoint output on mi2, **the parser is effectively
  mi3-shaped already.** A future move to mi3 is then a one-flag change
  (`mi2`→`mi3`) with no parser change.
- *There is no forced deadline.* GDB retains old MI versions ~indefinitely —
  mi1 (gdb 5.x) still works in gdb 17. mi2 will keep working for the
  foreseeable future, so the upgrade is something we do only to *gain* a
  later-MI feature, not because mi2 expires. Given the pass-through protocol
  depends on little that is MI-version-specific, that day may never come.

**Do not require a newer gdb than the base OS provides.** Users on TOSS 4
often have access to a newer gdb via `gcc-toolset`/modules, and any newer gdb
speaks mi2 fine — but the driver must work with the **base** gdb (8.2) out of
the box. Requiring a `module load` to debug would be a usability tax and a
support burden on the very system (El Capitan) this targets. Newer gdb in
PATH is a bonus, not a prerequisite.

**Policy:** the minimum tracks the oldest supported CI distro / deployment
target. Bump it (and, if desired, flip the MI pin to mi3) whenever the oldest
distro changes — e.g. when TOSS 4 / el8 ages out in favor of TOSS 5 (RHEL 9).
State the required version in the man page and in the runtime error message.

---

## 4. Distributed fabric

The fabric connects the per-node drivers into a single addressable group,
using an **ersatz k-ary tree among the shells**.

### 4.1 Transport

Shell-to-shell communication uses `flux_shell_rpc_pack(shell, method,
shell_rank, flags, fmt, ...)`, which sends an RPC to a named shell service
**addressed by shell rank** (the shell layer maps shell rank → broker rank
and routes over the broker overlay). The `debug` plugin registers its
service with `flux_shell_service_register()` so peers and the front end can
reach it.

### 4.2 Tree construction

Following `src/shell/pmi/pmi_exchange.c`, each shell computes its position in
a configurable k-ary tree over `[0, shell_size)`:

- parent: `kary_parentof(k, rank)`
- children: iterate `kary_childof(k, size, rank, j)` for `j` in `[0, k)`,
  skipping `KARY_NONE`.

Fanout `k` is a tunable (see §7). `src/common/libutil/kary.h` also provides
`kary_child_route` / `kary_parent_route`, useful if we later route a message
toward an arbitrary rank rather than strictly up/down.

### 4.3 Collective operations

- **Broadcast-down.** The leader (shell rank 0), which the front end talks
  to, sends a command to each of its children via `flux_shell_rpc_pack`;
  each child forwards to its children; leaves apply the command to their
  local targets. A rank-set in the message (see §6) lets a command target an
  arbitrary subset — a shell prunes forwarding to subtrees that contain no
  targeted rank.
- **Reduce-up.** Each leaf returns its local result to its parent; each
  internal shell **merges** its own local result with the results from its
  children (using the reduction of §5) and returns the merged result upward.
  The leader returns the fully merged result to the front end.

This is the same gather/broadcast shape as the PMI exchange, reused for
debug commands and results instead of KVS key/value pairs.

---

## 5. Reduction semantics

Reduction is what makes the output scalable. The unit of reduction is an
**equivalence class**: a mapping `{result -> rank idset}`. Instead of N
per-rank answers, the user sees the distinct answers, each labeled with the
set of ranks that produced it (Flux `idset` notation, e.g. `[0-1023,2048]`).

### 5.1 Generic equivalence-class merge

For any command whose per-rank result is comparable (a status code, a
register value, a short string), the merge at each tree node is:

- group incoming `(result, idset)` pairs by `result`,
- union the idsets of equal results,
- forward the grouped map upward.

Because union of idsets is associative and commutative, the merge **composes
correctly up the tree**: the leader's final map is identical regardless of
tree shape or fanout.

### 5.2 Backtrace call-prefix tree (the STAT-like capability)

For stack backtraces, the "result" is a call stack, and naive
string-equality would fragment classes (differing addresses, args). Instead
we build a **call-prefix tree** (a la STAT):

- Each backtrace is a path from `main`(-ish) outward through frame
  *signatures* (function name; optionally file:line; addresses/args
  normalized out by a configurable canonicalization).
- Paths are merged into a tree; each tree **edge carries the idset** of ranks
  whose stack follows that edge.
- Merging two prefix trees unions them edge-by-edge, unioning idsets on
  shared edges — again associative/commutative, so it composes up the tree.

The result is the classic STAT picture: a tree that shows, at a glance,
where every rank is, with divergences visible as branch points labeled by
rank set. The raw material is the per-task `-stack-list-frames` output
(validated in §3), canonicalized into frame signatures before merging.

### 5.3 Partial results

Every merge tolerates missing contributors. A rank (or whole subtree) that
times out contributes an *unresponsive* pseudo-class carrying its idset, so
the final output always accounts for all N ranks as either a real result or
"unresponsive" — never a silent drop and never a stall (see §7).

---

## 6. Command/result protocol

This is the **stable API the future front-end subproject consumes**. It is
the most important long-lived artifact of the framework, so it is specified
independently of the current reference front end.

The protocol has **two tiers** that share message shapes (see §6.5): the
cross-node tier (front end ↔ tier-3 fabric, rank-set scoped) and the
node-local tier (tier-3 ↔ tier-2 gdb service, task-set scoped). The request
and response shapes below are the cross-node tier; the node-local tier is the
same minus the tree fan-out.

### 6.1 Transport and framing

The front end sends requests to the leader shell's registered debug service
(`<uid>-shell-<jobid>.debug`, discovered per §8) as Flux RPC messages with a
JSON payload. Requests fan out and reduce over the fabric (§4); the response
to the front end is the reduced result (§5). Each tier-3 plugin, at a tree
leaf, satisfies its local portion by calling the co-located tier-2 gdb
service (`debug-local.*`) rather than driving gdb itself.

### 6.2 Request shape

```
{
  "op":      "attach" | "detach" | "command" | "interrupt" | "status",
  "ranks":   "<idset>",        # target rank set, e.g. "0-1023" or "all"
  "mi":      "<gdb/MI verb>",  # for op=command, e.g. "-stack-list-frames"
  "reduce":  "eqclass" | "prefix-tree" | "none",
  "timeout": <seconds>         # per-request deadline for partial results
}
```

- **Rank-set targeting** (`ranks`) is first class: one request addresses the
  whole job or any subset. Shells prune forwarding to subtrees with no
  targeted rank.
- `mi` carries the raw gdb/MI verb, preserving **full gdb power** rather than
  a fixed command menu. The framework does not interpret it beyond routing
  and reduction.
- `reduce` selects the reduction strategy (§5). `prefix-tree` is the
  backtrace call-prefix tree; `eqclass` is the generic merge; `none` returns
  per-rank results (used by the star-fan-out milestone and for debugging the
  framework itself).

### 6.3 Response shape

```
{
  "classes": [
     { "ranks": "<idset>", "result": <value-or-frametree>,
       "state": "stopped" | "running" | "unresponsive" }
  ],
  "errors":  [ { "ranks": "<idset>", "code": "...", "msg": "..." } ],
  "covered": "<idset>",   # union of all ranks accounted for
  "missing": "<idset>"    # targeted but unaccounted (should be empty)
}
```

- **Stopped/running state** is reported per class, so the front end knows
  which results are authoritative snapshots vs targets still in motion
  (§3.3).
- **Partial results / timeouts:** `covered` and `missing` make coverage
  explicit; unresponsive ranks appear as a class with `state:
  "unresponsive"`. A slow subtree never blocks the response past `timeout`.
- **Errors** are carried per rank-set (grouped like any other equivalence
  class) rather than failing the whole request — one rank's `^error` does
  not sink the collective.

### 6.4 Ordering and idempotency

`attach`/`detach` are idempotent per rank (re-attaching an already-attached
rank is a no-op that reports current state). `command` results are only
meaningful for ranks currently `stopped`; issuing a target-accessing command
against a `running` rank yields that rank in an error/`running` class rather
than blocking.

### 6.5 The two protocol tiers

The same request/response vocabulary is used at both seams, which keeps
reduction composable and the codebase small:

- **Cross-node tier (front end ↔ tier-3):** targets a **rank-set**
  (`"ranks"`), fans out over the ersatz tree, and returns reduced results
  (equivalence classes / prefix tree).
- **Node-local tier (tier-3 ↔ tier-2, `debug-local.*`):** targets a
  **task-set** local to one node, drives the tasks' gdb backends, and returns
  the *unreduced* per-task results for that node.

A tier-3 plugin at a tree leaf turns the node-local response into its leaf
contribution to the reduction; the node-local result is simply the leaf input
to the §5 merge. Because the shapes match, a client can talk to a single
tier-2 service directly and get well-formed (if unreduced) results without
the tree — the basis for the P3 note in §9.

---

## 7. Constraints and risks

### 7.1 Single-threaded shell reactor (the sharpest constraint)

The shell runs one reactor thread that already services PMI, task I/O,
signals, and the shell's other duties. The debug plugin must not monopolize
it. Therefore:

- All gdb/MI I/O uses **non-blocking pipes with reactor fd-watchers**; the
  driver never blocks reading an MI response (validated: blocking starves
  async `*stopped` delivery — §3.3).
- All tree RPCs are event-driven futures, never synchronous waits.
- **Every request has a timeout**, and reduction is **partial-result** by
  construction (§5.3): a hung or slow rank reports *unresponsive* and is
  merged in as such — it never stalls the collective or starves the shell's
  other responsibilities.

### 7.2 Ersatz tree vs real TBON

The logical shell parent/child edges are **routed over physical TBON hops**.
A poor mapping between the ersatz tree and the real broker topology causes
cross-tree traffic (a logical parent→child hop may traverse several physical
links). Mitigations to carry into implementation:

- **Recommend running the target job in a sub-instance co-sized to the job**
  so shell ranks map ~1:1 onto broker ranks, keeping logical and physical
  topologies aligned.
- **Make fanout `k` configurable** so it can be tuned to the deployment.
- Optionally **derive the ersatz tree from the real topology** (via the
  `overlay.topology` RPC / `tbon.*` attributes) so logical edges follow
  physical ones. This is an enhancement, not required for the first working
  tree.

### 7.3 Attach permissions and teardown

- **Attach/permissions:** attaching a debugger requires the right to ptrace
  the task pids. Within a job the tasks are the user's own processes on the
  same node as the shell, so this is the ordinary same-uid ptrace case; the
  design must still handle `ptrace_scope` and container/namespace
  restrictions gracefully (reporting a clear per-rank error, not hanging).
- **Clean teardown:** gdb backends must be detached/killed and pipes closed
  on session end, job completion, or exception. Teardown hangs off the
  shell's `shell.finish` / `shell.exit` lifecycle so backends never outlive
  the job, and a mid-session front-end disconnect triggers detach so tasks
  are not left stopped.

### 7.4 Plugin separation and the two isolation axes

The tier-2 / tier-3 split (decision 6) is worth stating precisely because it
buys one kind of isolation but not the other:

- **Code/interface isolation — obtained now.** The async-MI machinery lives
  behind an RPC seam, separate from tree routing and reduction. This is the
  reason for the split and it is fully realized by two plugins.
- **Process/fault isolation — NOT obtained by the split alone.** Both plugins
  load into the same shell process and share the one reactor (§7.1). A gdb
  driver bug or a wedged MI pipe can therefore still perturb the shell's
  other duties (PMI, task I/O, signals). Guarding against that requires
  moving tier 2 into a **separate process** — the per-node agent fallback of
  decision 4 (`coprocess.c` pattern).

These axes are connected by the seam: because tier 2 is already an RPC
service, promoting it to its own process later changes only *addressing*
(the client sends to a per-node agent endpoint instead of self shell rank),
not the protocol or the tier-3 client. The split thus makes the eventual
fault-isolation step cheap without committing to it now. Until then, the
tier-1 driver's strict non-blocking discipline (§7.1) remains the primary
defense for the shared reactor.

A secondary benefit of the separate-process form: it removes the licensing
barrier to reusing an existing MI library. A GPL C library cannot be linked
into LGPL-3.0 flux-core, but an MIT-licensed Python library (pygdbmi) inside
a standalone agent process is fine. As noted in §3.6, this is a reason to
*consider* the agent, not a reason to build it first — the C parser is small
enough that the primary in-plugin path does not need a library at all.

### 7.5 Coexistence with external debuggers (ptrace exclusivity)

On Linux a process can have **only one ptrace tracer at a time**. This
framework's gdb backends become that tracer for the job's tasks, which
creates two mutual-exclusion concerns to design around:

- **External MPIR tools.** An operator could still attach TotalView/DDT or
  another MPIR-based tool to the same job via Flux's existing MPIR path.
  That tool and this framework cannot both trace the same task. The design
  must detect an already-attached state and refuse cleanly (a clear per-rank
  error), not hang or race.
- **Concurrent debug sessions.** Two front ends targeting overlapping ranks
  must not both attach. The tier-2 service is the natural arbiter: it tracks
  per-task attach ownership and rejects a second attach to an
  already-attached task.

This is the one place MPIR still meaningfully touches the design — as a
*coexistence constraint*, not a dependency.

---

## 8. Reuse map (existing flux-core building blocks)

The framework is assembled from mechanisms flux-core already has — though
**fewer than first assumed.** The MPIR infrastructure, initially treated as
central, turns out to be largely bypassed because an in-shell plugin already
has what MPIR exists to provide to *external* tools (decision 7, "Why the
shell?"). The genuine building blocks:

- **Shell task + topology APIs (the real pillar).** Per-task `rank`/`pid`
  and iteration via `flux_shell_task_info_unpack` /
  `flux_shell_task_first`/`_next`; global mapping via
  `flux_shell_get_taskmap` / `flux_shell_get_hostlist` /
  `flux_shell_rank_info_unpack`; shell rank/size via
  `flux_shell_info_unpack`. This is how tier 2 finds local pids to attach
  and how tier 3 builds the tree — **replacing the MPIR proctable entirely**
  for our purposes. (`src/shell/shell.h`.)
- **Task lifecycle hooks.** `task.exec`, `task.fork`, `shell.start`,
  `task.exit`, `shell.finish`, `shell.exit` (`src/shell/builtins.h`) let the
  plugin act at the right moments — freeze at `execve`, tear down on exit.
- **Freeze-at-launch (ptrace plugin).** The `stop-tasks-in-exec` shell
  option stops every task at `execve` (and adds `sync=true` to the
  `shell.start` event): `src/shell/mpir/ptrace.c` (see `ptrace_set_sync`),
  documented in `doc/man7/flux-shell-options.rst`. Useful as a *capability*
  (attach before user code); it is a shell-plugin/ptrace mechanism, separable
  from the MPIR protocol, and tier 2 can alternatively use its own
  `task.exec` hook (§3.2).
- **MPIR — precedent and coexistence only, not a dependency.** The proctable
  service (`src/shell/mpir/mpir.c`, `proctable.{c,h}`), the tool-daemon
  launch path (`src/cmd/job/attach.c`, `src/cmd/job/mpir.c` —
  `mpir_setup_interface`, `launch_tool_daemons` via `flux_rexec_ex` on
  `<shell>.rexec`), and `src/common/libdebugged/` (`MPIR_Breakpoint`,
  `MPIR_being_debugged`) exist to serve an *external* debugger the global
  process table and a launch rendezvous. Our debugger is in-shell, so none of
  these are on the critical path. They remain worth reading as precedent for
  how Flux attaches debuggers, and they define the coexistence constraint of
  §7.5.
- **Ersatz-tree template:** `src/shell/pmi/pmi_exchange.c` — gather/broadcast
  on an ephemeral k-ary tree; k-ary math in `src/common/libutil/kary.h`
  (`kary_parentof`, `kary_childof`, `kary_levelof`, `kary_*_route`,
  `KARY_NONE`).
- **Shell service / RPC API:** `src/shell/shell.h` —
  `flux_shell_service_register` (register `debug` / `debug-local.*` methods),
  `flux_shell_rpc_pack` (tree edges and the tier-3→tier-2 seam),
  `flux_shell_get_flux`. (Task/topology unpack and lifecycle hooks are listed
  above.)
- **Per-node auxiliary process pattern** (only if the fallback per-node agent
  of §2/decision 4 is ever needed): `src/shell/coprocess.c`
  (`flux_local_exec` + completion refs + `shell.start` / `shell.finish`
  lifecycle).
- **Service discovery:** the shell service name is published in the
  `shell.init` exec-eventlog event; the front end reads it to learn where to
  send RPCs (`src/shell/svc.c`, `src/shell/events.c`). The `debug` plugin
  publishes its service name the same way.

---

## 9. Phased roadmap

- **P1 — Design document.** This document. (Output of this run.)
- **P2 — Async gdb/MI driver object + per-shell gdb service plugin (tiers 1
  and 2).** The tier-1 driver *object* (mi-async / non-stop, attach to local
  task pids, per-request timeouts, a **hand-written C MI-output parser**
  (§3.6), per-target stopped/running state) plus the tier-2 gdb *service*
  plugin that wraps it and registers the node-local `debug-local.*` methods
  (task-set scoped). The driver pins `--interpreter=mi2` and **checks the gdb
  version at attach, failing cleanly below the 8.2 minimum** (§3.7). **Unit
  test** links the driver object directly against a toy target (standard
  `src/.../test/*.c` → `test_*.t` convention); the parser is separately
  unit-testable on captured MI transcripts. Retires the async-MI risk in
  isolation. No fabric, no front end, no cross-node work yet.
- **P3 — Basic remote debugging, end-to-end.** The tier-3 fabric client
  plugin (initially a simple leader→follower **star** fan-out) + a **minimal
  Python reference front end**: attach and drive gdb across the job's tasks;
  results shown per-rank (`reduce: none`, no reduction). Yields a usable,
  non-scaled debugger.
  - *Note:* because tier 2 is a self-sufficient node-local service with a
    well-formed (if unreduced) protocol (§6.5), P3 — or a client built on it
    — can talk to the tier-2 `debug-local.*` services more or less directly.
    That yields a **functional tool that does not scale to huge rank counts**
    but is entirely **serviceable when the job is small, or when the targeted
    rank subset is small**, even before the tree (P4) and reduction (P5)
    land. It is a useful early deliverable and a good exerciser of tier 2.
- **◆ REVIEW GATE.** Stop and re-evaluate the parallel plan with a human. The
  design may be revised here before proceeding. Each later phase gets its own
  fresh WORKPLAN after review.
- **P4 — Ersatz k-ary tree.** Replace the star with a `pmi_exchange`-style
  tree among the shells: broadcast-down / reduce-up, with trivial reduction
  first. The P3 service, protocol, and shell-to-shell RPC plumbing carry
  forward — the star is a stepping stone, not waste.
- **P5 — Equivalence-class reduction + backtrace call-prefix tree** (the
  STAT-like capability); extend the front end to render merged output
  (equivalence classes and the prefix tree).
- **P6 — Polish.** Man page (stating the minimum gdb version, §3.7),
  end-to-end sharness tests, and build integration. Ensure gdb is present in
  the CI/docker images the tests run under; gate the sharness tests on gdb
  availability and version so they skip cleanly where gdb is absent.

---

## Appendix A: gdb/MI validation summary

Empirical checks run during P1 against GNU gdb 17.1 (throwaway, uncommitted;
run outside the repo). They ground §3 and confirm the core constraints. These
were run with `mi3`, but production pins `mi2` (§3.7); the findings carry over
because the output *envelope* grammar is identical across mi2/mi3 (they differ
only in a few field/record additions, e.g. the mi2 multi-location-breakpoint
wart noted in §3.7). Re-validate on the 8.2 floor during P2:

1. `-gdb-set mi-async 1` and `-gdb-set non-stop on` are accepted before run.
2. One gdb can drive multiple inferiors; each needs its exec set
   individually (`add-inferior -exec <file>`), and execution scopes with
   `--thread-group iN`. Two inferiors ran concurrently under non-stop.
3. There is no `-inferior` MI command; inferior context is switched via
   `-interpreter-exec console "inferior N"` or, preferably, scoped per
   command with `--thread-group`.
4. `*stopped` records carry `thread-id` (and `stopped-threads`), not the
   inferior id inline; the thread→inferior mapping comes from
   `=thread-created,...,group-id="iM"`. A multi-inferior driver must
   maintain that map.
5. Target-accessing commands (e.g. `-stack-list-frames --thread N`) return
   `^error,msg="Selected thread is running."` until the thread's `*stopped`
   arrives; **blocking gdb's event loop starves that delivery.** This
   validates the reactor-driven, stopped-vs-running design.
