# State machine flattening tests

`state-machine-tests.sh` drives state/event combinations that ordinary
start/stop sequences never reach, and compares the normalised output of both
implementations.

Current result: **6 passed, 0 failed**.

## Fixed: depends-on split on whitespace

`diamond-fail` uses `depends-on = left right` (two names separated by a space).

- Upstream: fails to load. A dependency name is a single token; `left right`
  is one (invalid) name, so `dinitctl start top` reports
  `error loading service (or dependency of service)`.
- This port: splits the value on whitespace and starts both `left` and `right`,
  reporting `Service started.`

`src/service/load-service.c` iterates `parts` when handling `depends-on`,
`depends-ms` and `waits-for` (and the ordering settings), so a space-separated
list is silently accepted here and rejected upstream. Upstream's own service
files write one `depends-on:` line per dependency.

Fixed: `depends-on`, `depends-ms`, `waits-for`, `before` and `after` now take
the whole value as a single name, matching upstream. The multi-value loop was
removed from all five; `prepared-by` already worked this way. Regression after
the change: 6/6 unit suites, 40/40 dinitctl differential, 6/6 here.

## Restart limiting and manual intervention

`base_process_service_bring_up()` clears `restart_interval_count` on every
non-auto start (the `start_kind != SVC_START_AUTO_RESTART` branch). This looks
like a hole in the restart limiter: a user who keeps stopping and starting a
crashing service never trips the limit.

It is upstream behaviour, not a porting difference. Upstream
`baseproc-service.cc` has the same line in the same branch:

```
    else {
        restart_interval_count = 0;
        ...
    }
```

Measured, both binaries, service `/bin/false`, `restart = yes`,
`restart-limit-interval = 30`, `restart-limit-count = 2`:

| scenario | reference | this port |
| --- | --- | --- |
| no intervention, delay 0 | 3 starts, 2 x "restarting too quickly" | identical |
| `restart` issued after the limit was hit | no effect (record already stopped) | identical |
| stop/start twice during the restart storm | counter reset, 0 "too quickly" | identical |

The base case also reproduces an upstream quirk: "restarting too quickly;
stopping." is printed twice, because the check runs both from the exit path
and from the stop path. Kept as-is for behavioural parity.

Conclusion: intentional upstream semantics. The limiter guards against an
unattended crash loop; an operator touching the service is treated as a
fresh decision and restarts the accounting. No change made.

## stop-timeout expiry versus process exit

The interesting window is the instant where the stop timeout fires while the
child is exiting. The event loop is single threaded, so there are only two
orders:

- timeout first: the record is still SS_STOPPING and pid is still the unreaped
  child, so the SIGKILL lands on a zombie and is harmless; the subsequent
  SIGCHLD finishes the stop normally.
- SIGCHLD first: the exit path clears waiting_stopstart_timer and disarms the
  timer, so the callback never runs.

Both orders are correct. `base_process_service_kill_with_fire()` already
guards on `pid != -1`. The lower level `base_process_service_kill_pg()` did
not, and that is a real hazard: with `pid == -1` the group lookup falls back
to the pid, `bp_kill(-(-1))` becomes `kill(1, ...)`, i.e. PID 1. A guard was
added there refusing `pid <= 0` (after the cgroup kill, which does not depend
on the pid).

Measurements, reference vs this port, service ignoring SIGTERM:

| scenario | reference | this port |
| --- | --- | --- |
| exits at 0.99 s, timeout 1 s, 60 rounds | 60 stopped, 0 killed, fd 9->9 | 60 stopped, 0 killed, fd 8->8 |
| exits at 3 s, timeout 1 s, 40 rounds (sleep killed by the group TERM) | 40 stopped, 37 kill logs | 40 stopped, 40 kill logs |
| ignores TERM forever, timeout 1 s, 25 rounds | 25 stopped, 23 kill logs | 25 stopped, 25 kill logs |

Functional results match in all three: every round stops, the daemon stays
alive, the fd count does not grow. The kill-log count differs by a couple of
rounds in the last two tables; that is a reporting race (whether the exit was
reaped before the timer ran), not a behavioural difference, and it moves
between runs.

## Concurrent control connections (fixed)

Update: the root cause was one level lower. The event loop registered every
fd with EPOLLET, while upstream (dasynq) uses level-triggered. Under edge
triggering, every callback that performs a single read is a latent event
loss: control connections, log output pipes, readiness fds, child status
pipes, console input and the shutdown helper pipes. The accept-queue fix
above was correct but only cured one instance. The loop now registers without
EPOLLET, which restores upstream semantics and removes the whole class.

Ten dinitctl clients issuing stop in parallel wedged the control channel: the
daemon stayed alive and idle in epoll_wait, `dinitctl list` hung, and only two
of the ten services had stopped.

Cause: the listener is registered edge-triggered (event-loop.c uses EPOLLET)
but control_socket_cb() accepted exactly one connection per wakeup. When
several clients connect between two wakeups, the extra connections stay in the
kernel queue and no further edge is reported, so they are never accepted.

Fixed by draining the accept queue until EAGAIN. Measured after the fix:
10 parallel stops -> 10 STOPPD, `dinitctl list` returns immediately.

Reference binary did not exhibit this in the same test (it accepts in a loop).

## Long run: no fd or memory growth

Two soak runs, reference and this port side by side, sampling /proc/<pid>/fd
and VmRSS of the daemon itself.

Restart storm: `/bin/true`, `restart = yes`, `restart-limit-count = 0`,
`restart-delay = 0`.

| binary | restarts reached | fd | VmRSS |
| --- | --- | --- | --- |
| this port | 1163 | 8 -> 9 | 1792K -> 1792K |
| reference | 1309 | 10 | 3712K -> 3712K |

Start/stop loop: 300 rounds of `dinitctl start` + `stop` on a short-lived
process service.

| binary | starts | fd | VmRSS |
| --- | --- | --- | --- |
| this port | 300 | 8 -> 8 | 1792K -> 1792K |
| reference | 300 | 9 -> 9 | 3584K -> 3584K |

Neither loop grows. The one-fd difference between the two binaries is present
from start-up (console handling) and does not change across a run.

## Unload: allocation failure must leave the graph intact

The reference builds the placeholder with a `unique_ptr` and calls `add_service()`,
which can throw; `unload_service()` is therefore all-or-nothing, and the control
channel would see an exception rather than a false success. The port is written in
C and used to report success unconditionally, so the three places below were
hardened.

1. `create_placeholder()` returned the record even when `service_set_add_service()`
   (void) had failed to grow the set, leaving a placeholder known to nobody: never
   found by name, never freed, yet already the target of migrated links. It now
   checks that `records_count` actually advanced and destroys the record otherwise.

2. `service_set_unload_service()` wrote `dept->to = &placeholder->base` *before*
   `ensure_dependent_capacity()`, so an allocation failure left three disagreeing
   views of the same link (the old record still lists it, `dept->to` already points
   at the placeholder, the placeholder does not contain it), and any links moved
   earlier in the loop stayed moved. All the work that can fail -- the two capacity
   reservations and the `service_dep_t` copies for the BEFORE side -- is now done up
   front; only then is the first link touched. On failure the placeholder is removed
   from the set and destroyed, and the graph is exactly as before.

3. `process_unload_service()` dropped the client handles and then acknowledged
   unconditionally. It now calls the unload first and answers NAK (restoring the
   service listener) when it fails; the handle table and the ACK follow only on
   success. Handles are matched by integer value, since the service pointer is
   dangling by then.

The success path is unchanged: `unload` after `stop` succeeds, `list` no longer
shows the service, and a later `start` reloads it. Verified with a service that
another service references through `after` (the placeholder path) -- identical
output to the reference. The allocation-failure branches themselves are argued from
the code, not triggered: there is no fault-injection harness here, and a `malloc`
failing inside dinit is close to the reference's `std::terminate` in outcome.

## Reload over a placeholder: the pipe handoff assumed a process record

When a service with a log consumer is unloaded, its output pipe moves to the
placeholder; loading the description again moves the pipe onto the new record.
That handover guarded on `vtable->transfer_output_pipe != nullptr`, and the
default vtable carries that callback for *every* record type, so the guard was
always true and the record was cast to `base_process_service_t` regardless of what
it actually was.

Reproduction: process service with `log-type = pipe`, a `consumer-of` client,
start both, stop both, unload the consumed service (a placeholder takes the pipe),
rewrite the description as `type = internal`, reload. The reference refuses the
reload. This port accepted it and wrote `log_input_fd` / `log_output_fd` at
process-service offsets inside an internal record:

    ==9662==ERROR: AddressSanitizer: heap-buffer-overflow
    WRITE of size 4
    #0 base_process_service_set_output_pipe_fds ../src/service/proc-service.c:837
    #1 service_record_absorb_placeholder ../src/service/service.c:648
    #2 load_reload_inner ../src/service/load-service.c:3160
    allocated by create_service_from_settings ../src/service/load-service.c:2451

with the daemon aborting. After the fix the same scenario refuses the reload, the
daemon survives, and ASan is clean.

Three changes:

1. `load_reload_inner` refuses the reload when the placeholder still has a log
   consumer and the replacement cannot own the pipe -- the replacement must be a
   process, bgprocess or scripted service with `log-type = pipe`. The new record is
   rolled back and the placeholder stays in the set. The refusal is reported as a
   load error, so `dinitctl` prints the same text as the reference ("error loading
   service (or dependency of service)").
2. A failed `service_record_absorb_placeholder()` no longer destroys the
   placeholder: the call returned false without moving anything, so destroying it
   left every link it held dangling.
3. `service_record_absorb_placeholder()` itself checks `record_type` before the
   cast, closing the fds instead of writing them when the replacement is not a
   process-like record.

Reloads that keep the type still succeed with identical output on both binaries.

## Reload validation: settings that must be refused, not dropped

The in-place update only rewrites the command, stop-command, working directory and
dependencies (that is what the reference does as well). Everything else in a
description is therefore either applied by nothing or must be *refused* when it
changes. The reference refuses four of them for a running service; the port checked
only the type, the state, the log mode and newly added regular dependencies, so a
changed setting was accepted and then quietly lost.

Added to `check_settings_for_reload()`, matching the reference:

- `starts-on-console` / `shares-console` changed
- `pid-file` changed on a bgprocess
- `inittab-id` / `inittab-line` changed on a process service (utmp builds)

Verified with a running bgprocess: rewrite `pid-file` from `bg1.pid` to `bg2.pid`
and reload. Both binaries now answer `could not reload service; service in wrong
state, incompatible change, or bad service description.` Before the change the port
answered `Service 'bg' reloaded.` and kept running with the old pid file. A
legitimate reload (running process service, new `command`) still succeeds on both.

Not addressed, from the same review round: `service_record_add_dep()` returns a
pointer that `update_depenencies()` ignores, and the update sequence is
parse -> remove old -> add new with no rollback if an allocation fails in the last
step. Both are allocation-failure paths; the reference wraps the same sequence in
its exception machinery.

## Dependency updates: insert first, then clear, and undo on failure

`update_depenencies()` used to remove the stale dependencies and only then add the
new ones, ignoring `service_record_add_dep()`'s NULL return. A failure in the add
step therefore left a service that had already lost dependencies it still needed,
with the new links missing and nothing restored.

It now follows the same shape as the reference (insert, then clear):

1. snapshot the current dependencies -- a real copy, because the record's array is
   reallocated by the additions that follow (the old code walked the record's own
   array while adding to it);
2. add every new dependency, remembering each `service_dep_t` in a scratch array;
   the first failure undoes exactly the additions of this call and returns false,
   with nothing else touched;
3. only once every addition succeeded, remove the dependencies no longer wanted;
4. report ordering-link (`before`/`after`) allocation failures instead of
   dropping them silently.

The callers propagate the result: a failed dependency update on a reload refuses
the reload, and on a fresh load the partially built record is removed from the set
and destroyed.

Behaviour is unchanged on the normal paths: a running service can still gain a
dependency that is already started (both binaries answer `Service 'b' reloaded.`),
and reloading into a dependency that is not started is still refused by both.
The rollback branch itself is not exercised by these tests -- it needs malloc to
fail -- but it is the only path that can now leave the graph untouched by
construction rather than by luck.

Two gaps remained after the first version of this change, both closed here:

- an ordering-link (`before`/`after`) allocation failure only incremented the
  error counter while the function still returned true, so a reload reported
  success with the link missing. The function now returns whether the counter is
  where it was on entry, which also covers failed dependency resolution.
- `update_command_and_dependencies()` wrote the command, stop-command and working
  directory before updating dependencies, so a dependency failure refused the
  reload with the new command already installed on the live record. Dependencies
  are updated first; the command is only touched once that has succeeded.

Ordering does not make the pair transactional in every sense -- commands are not
snapshotted and restored -- but it puts the failing step before the destructive
one, which is the same shape as the reference.

A third review round pointed out that returning false at the end of the function is
not the same as undoing what happened before it. The function is now split into
three phases:

1. everything that can fail without touching the graph -- dependency resolution and
   loading the `before`/`after` targets. A resolution failure returns false here,
   with the old graph intact. A target that cannot be loaded is only logged, which
   is what the reference does (a service with `after = nonexistent` still starts).
2. adding the new links: plain dependencies and ordering links, each recorded in an
   undo list. Any failure undoes them in reverse order; since no stale link has been
   removed yet, entry and exit states are identical.
3. removing the stale links, which cannot fail.

The distinction that matters: phases 2 and 3 are only reachable once every allocation
in phase 1 and 2 has succeeded, so "return false" now always means "nothing changed".

Verified against the reference on the normal paths: adding a started dependency
(`reloaded`), reloading onto an unstarted one (refused), `after = nonexistent`
(starts), `before = nonexistent` (starts). All 40 differential cases and 6 unit
binaries unchanged.

## Ordering links: replacing `before`/`after` must remove the old link

The three-phase dependency update had a hole in phase 3: the loop that drops
stale dependencies only looked at `DT_REGULAR`, `DT_MILESTONE`, `DT_WAITS_FOR`
and `DT_SOFT`, and skipped `DT_BEFORE` and `DT_AFTER` by construction. So

```
after = network     ->  reload  ->  after = storage
```

added the link to `storage` and kept the one to `network` forever. Repeated
reloads accumulated links without bound.

`before` is worse, because the link is not stored on the service that names it.
`b` with `before = a` puts a `DT_BEFORE` dependency on **`a`'s** `depends_on`
array (pointing back at `b`), so it appears in `b`'s dependents. Clearing it
means walking `b`'s dependents, keeping the `DT_BEFORE` entries whose `from` is
still in the new `before` list, and removing the rest from their owner.

Phase 3 now does both: old `DT_AFTER` entries whose target is no longer listed
are removed from the service itself, and old `DT_BEFORE` dependents whose owner
is no longer listed are removed from that owner. Both are plain `rm_dep` calls,
so they stay in the "cannot fail" phase.

### Reproducing it

A `bgprocess` whose `pid-file` never appears stays in `STARTING` indefinitely,
which makes an ordering link observable from outside:

```
a: type = bgprocess, command = /bin/sleep 300, pid-file = <dir>/a.pid
b: type = process,    command = /bin/sleep 300, after = a
```

1. start `a` (never becomes ready), start `b` -- `b` waits in `STARTING`.
2. stop `b`, rewrite its description to `after = e`, `dinitctl reload b`.
3. start `b` again.

Before the fix `b` was still `STARTING` (blocked by the stale link to `a`);
the reference and the fixed build both report `b` running immediately. Removing
the option entirely (`after` deleted) behaves the same way.

### A dangling argv on the same path

Turning that reproduction green exposed a second, older bug in the same
function: `update_command_and_dependencies()` did

```c
const char **cmd_parts = separate_args(&settings->command, settings->command_offsets);
base_process_service_set_command(service, &settings->command, cmd_parts);
...
free(cmd_parts);
```

but `base_process_service_set_command()` takes ownership of the array (it becomes
`bps->exec_arg_parts`). The free left the record pointing at released memory, so
the next start of the service -- after any reload that changed the command, or
just reloaded it -- forked a child that died with `SIGSEGV` before `exec`:

```
[STOPPD] b
dinit: Service b terminated due to signal 11
```

The fix is to drop the `free()` and let the record own the array; the string
itself is already re-initialised by `set_command()`.

### Coverage

`tests/run5.sh` (5 differential cases): `after` replaced, `after` removed,
`before` replaced, the same reload repeated three times, and swapping the two
targets in one reload. Against the pre-fix build 3 of the 5 fail, which is what
makes them worth keeping; `before` has no externally visible effect here because
an ordering link never forces the target to start, so that case is a regression
guard rather than a reproduction.

One known divergence surfaced while doing this: the reload path loads the
`before`/`after` target records and keeps them in the set, so `dinitctl list`
shows them (as `STOPPED`) where the reference does not. It does not change any
state transition, and the tests filter it out.

### The cleanup had its own allocation, and its own blind spot

Phase 3 was described as "cannot fail", but the `before` half of it called
`service_record_get_dependents()`, which does a `malloc`. On failure it returns a
null array and a zero count with no error, so the loop was simply skipped and the
reload still reported success -- a stale `before` link and an accurate-looking
"Service 'b' reloaded.".

The snapshot now happens in phase 1, next to the dependency snapshot, where a
failure returns false and takes the normal "nothing was changed" exit. Taking it
before the additions is safe: everything added in phase 2 is in the new `before`
list and therefore survives the cleanup by definition.

### Verifying the ordering graph directly

`before` cannot be observed from outside: an ordering link never forces its
target to start, so a stale one has no visible effect on any state transition --
which is why the shell cases in `tests/run5.sh` for `before` only guard against
regression. The graph itself is checked in `tests/unit/load-tests.c`
(`case_ordering_reload`, 20 checks): load `b` with `before = a`, count the
`DT_BEFORE` dependents, reload onto `before = e`, and require that the count
for `a` has gone to zero and the count for `e` is one; then the same for `after`
through `service_record_get_dependencies()`, plus a repeated-reload case for each.

Against the 7ada5ca build the same test binary **segfaults**: the stale link stays in
the old record's `dependents`, and the graph is already inconsistent by the time the
set is torn down. So the defect was not only "links accumulate" -- left alone it
ends in a wild pointer, which the shell-level cases could not show.

Note the direction, which is easy to get wrong: `b` with `before = a` stores the
dependency on **`a`**, so from `b`'s side it is a dependent with `from = a`, and
that is the list the cleanup has to walk. An assertion written against `a`'s
dependents silently passes whatever the code does.

## Allocation failure: the hook, the sweep, and the crash it found

`tests/oom-inject.c` is an `LD_PRELOAD` shim that makes the Nth counted allocation
return `NULL` exactly once. Counting only starts once `OOM_GATE_FILE` exists, so the
daemon gets to come up normally and the injected failure lands in the path under test
instead of the startup allocator. `tests/oom-scan.sh` sweeps N and records, per run,
whether the reload was acknowledged, whether the daemon survived, and whether `b`
followed `a` when `a` was stopped afterwards.

    cc -shared -fPIC -O1 -g -o /tmp/liboom.so tests/oom-inject.c -ldl
    bash tests/oom-scan.sh 400

The scenario: `b` depends on `a`; the file is rewritten to depend on `c`; `reload b`;
then `stop a`. A reload that took effect means `b` keeps running.

Before the fix, N=7 took the daemon down with `segfault at 8`. The seventh counted
allocation is `daemon_settings_init() -> environment_build() -> env_map_init()`; when
that `malloc` for the lookup table fails, `env_map_init()` leaves `var_map_opaque` as
`NULL` and returns. `env_map_free()` and `env_map_lookup()` already checked for that,
but the three `env_map_table_insert()` calls in `environment_build_excluding()` did
not, and `bucket_count` sits eight bytes into the table struct, which is exactly what
the fault address says.

The fix is `env_map_ensure_table()`: before touching the table, retry `env_map_init()`
once, and treat a table that still cannot be allocated as "no table" rather than
dereferencing it. This is a general defect, not a reload-only one: any service load
that pins its environment hits the same window. Older revisions (`e6d6cae`,
`7ada5ca`) crash identically under the same injection.

Sweep result after the fix, N=1..400: 395 ok, 5 no-reply (N=1..5), no crash.

N=1..5 is the control-connection path: the reload never reaches the loader, the daemon
stays up, the client gets no reply and exits 1. The reference implementation behaves
the same way at those points (`dinitctl: protocol error.`), so this is inherited
behaviour in the control layer, not something this port introduced.

### Known divergence under sustained allocation failure

The retry buys one recovered allocation. If the table still cannot be obtained, the
map degrades to an empty environment rather than aborting the load; upstream instead
lets the failure propagate out of the load and refuses the reload. Single-failure
injection cannot tell the two apart (the retry always succeeds), so this shows up as
`ok` where the reference reports `protocol error`. Making the port refuse the reload
would mean threading an error flag out of `environment_build_excluding()`, which has
six call sites that do not all care; not done.

## Who closes the descriptor: watchers borrow, callers own

`dinit_event_loop_remove_fd()` used to `close(e->fd)` behind the caller's back. Every call
site had then to be written against that rule, and most were, with comments saying so. The
service layer was not: `proc_fd_watch_deregister()` was followed by `bp_close(fd)` in a
dozen places, so the second close hit an already-released number, and
`base_process_service_transfer_output_pipe()` handed the caller a read end that had just
been closed underneath it.

The watcher now only unregisters (upstream's dasynq watchers behave the same way), and the
owner closes. Concretely:

- `fd_dispatch_id()` closes the fd only when the callback returned `DINIT_REARM_NONE` and
  did *not* remove the watcher itself; if the callback already unregistered and closed (the
  control connection and console watcher both do) the entry is gone and nothing is closed.
- `control_conn_free()`, `close_control_socket()`, `log_console_watch_cb()`,
  `subproc_buffer_destroy()` and the subprocess-output path each close what they registered.
- `proc_fd_watch_add()` returns `bool`; the status pipe, notification pipe and stop pipe
  now fail the launch instead of registering nothing and waiting forever for a callback.
  The `TODO: deregister readiness watcher` on the launch error path is gone.

`tests/fd-leak-loop.sh` runs 100 start/stop cycles plus 20 reloads and prints the daemon's
`/proc/<pid>/fd` count every 20 iterations: 8 fds throughout, before and after.

## Out of memory gets an answer

An allocation failure inside a request used to drop the connection: `process_packet()`
returned false, `control_conn_data_ready()` returned "close", and the client saw a closed
socket with no bytes — `dinitctl` exited 1 printing nothing. The daemon already had an
`CP_RPLY_OOM` indicator and `control_conn_do_oom_close()`; the request paths never called it.

Now every `queue_packet_copy()` failure, a failed service-handle allocation, and a failed
request-name extraction all go through `control_conn_do_oom_close()`. The connection is kept
alive just long enough for the indicator to flush (`oom_replied` tracks whether it is
queued, since queueing is itself an allocation), and `wait_for_reply()` in `dinitctl`
prints `the daemon is out of memory`, or `no response from the daemon (it may be out of
memory)` when the socket closes with nothing on it.

Sweep after both changes, N=1..400: **400 ok, 0 crashes**. The five points that previously
produced no reply (N=1..5) now print the OOM message, leave the daemon running and leave
`b` on its old dependency — the reload is refused, not half-applied.

## What the OOM sweep actually asserts

The first version of `tests/oom-scan.sh` recorded only "is `b` still running after `a` was
stopped", and read a running `b` as success in every branch. That is the wrong question.
Stopping `a` is itself the measurement: with the dependency intact it is *refused*, and the
service stays up. The two outcomes therefore differ in the stop, not in `b`:

| reload | stop a | b | means |
|---|---|---|---|
| took effect | succeeds | still running | the dependency on `a` was replaced |
| refused / OOM | refused: "cannot stop service 'a' due to the following dependents: b" | still running | the old dependency survived the failed reload |

The script now records both and requires one of those two pairs; anything else is reported.
N=1..400 gives exactly two combinations: 395 × (reload ok, stop succeeds) and 5 × (OOM,
stop refused by dependent). The five are N=1..5, the control-connection allocations.

## Sustained allocation failure

`tests/oom-inject.c` grew `OOM_FAIL_REPEAT=<k>` (default 1, `0` = never recover) so the
daemon can be run with no allocator left at all. With `OOM_FAIL_REPEAT=0` from N=1, 3, 7, 20
and 60: the daemon never dies, `reload` is refused, `dinitctl` says either "the daemon is
out of memory" or the ordinary "could not reload", and the old dependency stays in place.
Nothing degrades into a half-applied reload.

`env_map_ensure_table()` was described in the previous commit as degrading to an empty
environment. That was wrong: the table is only an index; `env_list` still holds every
`NAME=value`, so the child gets a complete environment either way. What is lost is name
lookup and the reuse-an-existing-slot path — a repeated name can end up twice in the list,
and `env_map_lookup()` finds nothing. Measured with `OOM_FAIL_REPEAT=2` at the table
allocation: the reload succeeds and the restarted child still has all 226 variables.

## Removal and closure are now fully separated

`fd_dispatch_id()` no longer closes anything, even when the callback returns
`DINIT_REARM_NONE`: it unregisters and nothing more. Every callback that returns `NONE`
either runs its own teardown first (control connection, console watcher) or is closed by its
caller afterwards (the shutdown subprocess pipe, by `run_process`). Closing from the
dispatcher as well would have closed the shutdown pipe twice, since `run_process` also
releases it once the child exits.

## When the loop never comes back

Two places could register a watcher and then wait for a notification that the event loop
could never deliver.

`shutdown.c:run_process()` used to fork, register a child watcher, and then spin on
`while (!st.terminated) dinit_event_loop_run(loop)`. If `fork()` failed, or
`dinit_event_loop_add_child()` refused the watcher, nothing would ever set `terminated` and
shutdown would hang with no message. A failed fork now reports a warning and marks the
process as finished; a refused watcher reaps the child synchronously through
`wait_child_status_blocking()` (`waitid(P_PID, ..., WEXITED)`, filled the same way as the
signalfd path) and then finishes. A shutdown script that cannot be started is a reportable
condition, not a reason to stop responding.

`service.c:service_record_all_deps_started()` calls `bring_up()` and ignores its result. So
every failure inside a service type's `bring_up()` had to be reported by that type itself,
and `base_process_service_bring_up()` did not: `open_socket()` failing and the launch's
`fork()` failing both returned `false` and left the record in `STARTING` for good. The
service then shows as starting, and `dinitctl start` waits for an event that will never be
sent. Both paths now go through `service_record_failed_to_start()`, guarded by a
`service_state == SS_STARTING` check because the auto-restart branch already reports its own
failure and moves the state first.

Found by fault injection rather than review: a preload shim that makes `fork()` fail on its
Nth call. With `N=1`, the old binary printed "could not fork", left `a` in `{X}`-forever
state, and `dinitctl start a` never returned; the same test now shows `[FAILED] a` and the
daemon shuts down cleanly. The upstream C++ daemon hangs in the same place and also never
clears the state, so `dinitctl start` still waits — that part is inherited, but the state
machine no longer lies about it.

## Registering a signal can fail too

Both `dinit_event_loop_add_child()` and `dinit_event_loop_add_signal()` used to call
`sigprocmask()` and `signalfd()` without looking at the result. If either failed, the
watcher was registered and returned a valid id, but the signal would never appear in the
signalfd mask and the callback would never run — a watcher that silently does nothing is
worse than a failed registration. Both now save the old mask, roll back the entry and the
mask on failure, and return `DINIT_WATCHER_INVALID`. `proc-service.c` checks that return at
all three child-watcher call sites (launch, stop command, pid-file polling); at launch it
kills and reaps the already-forked child rather than leave an untracked process behind.

## The timer heap: an invariant fix that changes no observed behaviour

`dinit_event_loop_remove_timer()` used to `sift_down()` only. Removing a non-root node
replaces it with the last element, which can be earlier than the new parent's deadline, so
the heap property needs `sift_up()` in that case. The new code compares the moved node with
its parent and picks the direction, plus a bounds check on the index.

`tests/unit/timer-heap-tests.c` builds eight timers and deletes the one at index 5 to
construct exactly that case. In a single-threaded timer loop the corruption is invisible in
firing order: removal never touches the root that `arm()` reads, and a root pop repairs the
heap before anything observes the order. So checking "which timers fired" proved nothing —
the first version of this test passed 25/25 against the old code as well.

It now asks the heap itself: `dinit_event_loop_timer_heap_is_valid()` walks the array and
reports whether every node is no later than its children (a test-only export, declared in
`event-loop.h`). Every insertion is checked, and the removal at index 5 is checked right
after it. 34 checks. Reversing the fix to plain `sift_down()` and rebuilding makes the test
fail on exactly the heap-order assertion, which is the difference between a test that guards
an invariant and a test that merely exercises the code.

## A blocking wait still has to read

The fallback added for "the child watcher could not be registered" was a blocking
`waitid()`. The child's stdout and stderr are the pipe whose only reader was the watcher that
just failed to register, so a shutdown script writing more than the pipe buffer would block
in `write()` while the parent blocked in `waitid()` — each waiting for the other. The wait
now polls the pipe every 100 ms, appends whatever arrives to the subprocess buffer and
flushes it, and only then checks `waitid(..., WNOHANG)`. A child that exits silently costs a
few extra wakeups; a chatty one no longer deadlocks.

This path is only reachable from the system-manager shutdown sequence (`shutdown-hook`,
`umount`, `swapoff`), which needs PID 1 and the real hook paths, so it could not be
exercised end to end here — the reasoning is in the code comment and the pipe is drained by
construction rather than by a test.

## Rolling back a signal mask without clobbering the rest

The rollback for a failed `signalfd()` restored `loop->signal_mask`, which is the loop's own
list of managed signals, not the thread's mask. `SIG_SETMASK` with it would also unblock
anything the process had blocked before the loop existed. Both `add_child()` and
`add_signal()` now take the thread's real previous mask from the `sigprocmask(SIG_BLOCK)`
call itself and restore that on failure; when `sigprocmask()` is the call that failed, the
mask is untouched and only the entry and count are rolled back.

## The pipe had a non-blocking writer

The previous note claimed that a shutdown script writing more than the pipe holds would block
in `write()` and deadlock against the blocking wait. That premise was wrong:
`run_process()` creates the pipe with `pipe2(pipefds, O_NONBLOCK)`, and `O_NONBLOCK` lives on
the open file description, so the child inherited a non-blocking writer as well. Measured
with a 4 MiB writer and a parent that does not read: `write()` succeeds for 65536 bytes,
then returns `EAGAIN` every time, and 98% of the output is silently lost.

The fix is to clear `O_NONBLOCK` on the writer in the child, right before `dup2()`. The
parent end stays non-blocking so the event loop can still read opportunistically, and the
child gets the usual blocking-writer semantics. Same measurement after the change: 4 MiB
written, 0 `EAGAIN`, 4 MiB read by the parent.

Two consequences for the fallback wait path, both now handled in
`wait_child_status_blocking()`:

- It must respect the ring buffer's capacity. `subproc_buffer_append_raw()` does not check
  the free space, so a 4096-byte read appended to an already-full buffer could push `len`
  past `SUBPROC_BUFSIZE` and desynchronise `pos`/`len`. The read is truncated to the free
  space and `append_raw()` now clamps as well. Dropping output is acceptable; leaving bytes
  unread is not, because with a blocking writer unread bytes stop the child.
- It must stop polling once the child closes its end. With the writer blocked on the pipe,
  a child that closes stdout early and keeps running made `poll()` report `POLLHUP` and
  `read()` return 0 every 100 ms until it exited. EOF now closes the read end and the wait
  switches to a plain blocking `waitid()`.

`subproc_buffer_init()` also keeps a failed `add_fd()` as an invalid watcher instead of
pretending it registered one: `flush_to_fd()` writes directly and `destroy()` skips the
removal in that state, so output still works with only the notification missing.

Note on reachability: this whole path runs only from the system-manager shutdown sequence
(`shutdown-hook`, `umount`, `swapoff`), which needs PID 1. The 4 MiB measurement above is a
standalone reproduction of the pipe semantics, not an end-to-end shutdown run.

## Ownership in the fallback wait, once more

Two follow-ups on the same path, both about who owns what:

The EOF branch in `wait_child_status_blocking()` closed the read end, but `run_process()`
also closes it while cleaning up. Two closes of the same number are harmless only until the
number is reused in between, so the wait now only stops polling and leaves closure to
`run_process()`.

Clearing `O_NONBLOCK` on the child's end can fail (`F_GETFL`/`F_SETFL`). Ignoring that would
exec the program with a non-blocking writer again — the exact silent-truncation case the
change exists to prevent. The child now reports it on its own stderr (already the pipe by
then) and continues, because refusing to run a shutdown script is worse than running it with
possible truncation.

## Overflow keeps the lines, not the whole buffer

`subproc_buffer_append()` used to answer "no room" by resetting `len` and `pos`, so one message
too many erased every line already collected — exactly the lines that explain why a shutdown
failed. The overflow scheme from the C++ original is now in place:

- when a message does not fit, `mark_overflow()` truncates the buffer back to its last
  newline, leaving a complete-line prefix, and stores a 16-bit marker at the end;
- draining emits the kept lines, then `[Some output has not been shown due to buffer
  overflow]`, then continues after the marker;
- repeated overflow rewrites the previous marker instead of appending another, so noise
  cannot fill the buffer with markers;
- a message longer than the whole buffer fills it first, so the marker still has something to
  mark (an empty buffer cannot hold one).

The code moved to `src/daemon/subproc-buffer.{c,h}` for one reason: it was static inside
`shutdown.c`, and everything in that file is only reachable from the PID 1 shutdown sequence,
which made the behaviour untestable. `tests/unit/subproc-buffer-tests.c` (17 checks) covers
plain output, overflow keeping complete lines with exactly one notice, ten consecutive
overflows collapsing into one notice, and an oversized single message keeping its head.

Against the old "reset len and pos" behaviour the same test reports 8 failures, so it does
distinguish the two implementations rather than merely running the code.
