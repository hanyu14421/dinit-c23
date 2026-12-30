# State-machine and graph invariants

This file records what the service state machine in this tree guarantees, why each guarantee is
needed, and which test covers it. It describes the code as it is; where the code and this text
disagree, the code wins.

Reading order for the code: `src/service/service.c` (record, state table, dependency graph,
unload), `src/service/proc-service.c` (process lifecycle, restart limiting, kill paths),
`src/service/load-service.c` (parsing, load, reload, in-place update), `src/core/event-loop.c`
(fd/child/signal/timer watchers), `src/control/control.c` (dinitctl protocol) and
`src/daemon/shutdown.c` (shutdown helpers, `subproc-buffer`).

## Running the coverage

```
meson test                      # in-tree suites (unit + shell tests that need no reference)
DINIT_REF=/path/to/reference/src DINIT_NEW=<build dir> \
    bash tests/state-machine-tests.sh
DINIT_REF=... DINIT_NEW=... bash tests/run5.sh
```

`state-machine-tests.sh` and `run5.sh` are differential: they normalise the output of both
implementations and diff it, so they measure behaviour, not internals. They are not registered
in `meson.build` (they need a reference binary), so they run by hand. `tests/lib.sh` and
`tests/lib2.sh` exit 77 with a "SKIP" line when `DINIT_REF` is unset or does not contain
`dinit`.

Fault injection is in-tree: `tests/unit/failalloc.c` (an `LD_PRELOAD` shim, used by `oom-tests`
and `env-oom-tests`) and `tests/oom-inject.c` + `tests/oom-scan.sh` (end-to-end, drives a real
daemon).

## The state table

Four states: `SS_STOPPED`, `SS_STARTING`, `SS_STARTED`, `SS_STOPPING`
(`src/service/service.h`). `service_set_state()` (`src/service/service.c`) asserts every
changed pair against `service_state_transitions[]` when `NDEBUG` is not defined. That table is
the specification: anything not in it is a defect, not a new edge. In particular

- `SS_STOPPING → SS_STARTING` is legal and has three distinct sources, which `start_kind`
  distinguishes: an automatic restart after an exit (`SVC_START_AUTO_RESTART`, set by
  `service_record_initiate_start()`), an explicit restart (`SVC_START_USER_RESTART`, set when a
  restart propagates to a dependent), and a start that arrives during stopping and cancels it
  (`SVC_START_NORMAL`).
- `SS_STARTING → SS_STARTED` happens through `service_record_started()`, which is also where
  console ownership is released and the `rw-ready` / `log-ready` hooks fire. A service type
  that reports itself started without going through it leaves its dependents waiting forever.
- A stop that can be interrupted (the process was never brought down) goes straight back to
  `SS_STARTED`, bypassing both `SS_STARTING` and `service_set_state()`. Entering `SS_STARTING`
  there would run `bring_up()` again and relaunch a process that never stopped.
- Leaving `SS_STOPPING` for anything else cancels the pending kill-all grace timer
  (`waiting_kill_all` / `kill_all_timer`). Otherwise the deferred `SIGKILL` lands on a service
  that has been restarted in the meantime.

`service_record_start()` takes exactly one user-visible reference: `start_explicit` is a
one-shot token guaranteeing that the matching decrement in `service_record_stop()` /
`service_record_release()` happens once, however many teardown paths inspect the record.

## What the differential cases cover

`tests/state-machine-tests.sh` drives combinations that ordinary start/stop sequences never
reach. Each case runs `two_way <name>`: same script, both binaries, normalised diff.

| case | scenario | invariant it pins |
| --- | --- | --- |
| `start-cancel` | stop while the service is still starting | a stop during `SS_STARTING` cancels the start (`Service 'job' stopped.`), no `STARTING` residue |
| `stop-cancel` | start while a long stop command runs | an interrupted stop leaves the record started, not started twice |
| `dep-fail` | a dependency fails while the dependent waits | the dependent ends `STOPPED (dependency failed/terminated)`, it does not sit in `STARTING` |
| `diamond-fail` | see the caveat below | a description with an unresolvable dependency is refused identically |
| `restart-mid-start` | restart requested while starting | restart during `SS_STARTING` is well defined |
| `stop-dependent` | stop the dependent while its dependency is still starting | the dependency is not left half-started |

Caveat on `diamond-fail`: the case writes `depends-on = left right`. `depends-on` takes exactly
one name per setting (`SETTING_DEPENDS_ON` in `load-service.c` does not split on whitespace, and
neither does the reference implementation), so `left right` is a single name that no service
file matches. Both implementations therefore answer `error loading service (or dependency of
service)` and report nothing loaded. The case is a useful differential check of the load-error
path, but it no longer exercises a half-failed diamond — a diamond needs one `depends-on` line
per dependency. Anything added here should follow the same rule: `depends-on`, `depends-ms`,
`waits-for`, `before` and `after` are single-name settings (`prepared-by` always was).

## Restart limiting

`base_process_service_bring_up()` clears `restart_interval_count` on every non-auto start —
that is, on the `start_kind != SVC_START_AUTO_RESTART` branch, before launching. This is
deliberate and matches the reference implementation: the limiter exists to stop an unattended
crash loop, and an operator touching the service is a fresh decision that restarts the
accounting. A user who keeps stopping and starting a crashing service therefore never trips the
limit.

`process_service_check_restart()` implements the limit: if the time since the last start is
within `restart_interval`, and `restart_interval_count >= max_restart_interval_count`, it logs
`Service <name> restarting too quickly; stopping.`, sets the target state to `SS_STOPPED` and
returns false. Callers must not treat a false return as "keep going": they rely on the target
state having been cleared. Because the check also runs from more than one path (unexpected
termination and the child-status paths), the message can appear more than once for a single
crash; that is cosmetic and intentional.

One deviation from the reference implementation, marked in the code: when the process dies
while the service is `SS_STOPPING` with a pending restart (`stop_pid == -1`,
`waiting_for_deps` set, target `SS_STARTED`), this tree calls
`process_service_check_restart()` and counts that death against the limit. The reference
restarts on that path without consulting the limit, so it can go one restart beyond
`restart-limit-count`. Counting it is what keeps `restart-limit-count` a real upper bound.

## Stop timeout versus process exit

The event loop is single threaded, so a stop timeout expiring while the child exits has only two
orders, and both are correct:

- timeout first: the record is still `SS_STOPPING` and `pid` is still the unreaped child, so the
  `SIGKILL` lands on a zombie and is harmless; the following `SIGCHLD` finishes the stop;
- `SIGCHLD` first: the exit path stops the stop-start timer and clears `waiting_stopstart_timer`,
  so the timer callback never runs.

`base_process_service_kill_with_fire()` guards on `pid != -1` before killing.
`base_process_service_kill_pg()` refuses `pid <= 0` outright — an intentional deviation: with
`pid == -1` the group lookup falls back to the pid and `kill(-(-1), ...)` signals PID 1, and with
`pid == 0` it would signal the daemon's own group. The cgroup kill precedes the guard because it
does not depend on the pid.

## Control connections

Descriptors are registered **level-triggered**: no `EPOLL_*` flag other than `EPOLLIN` is ever
set in `event-loop.c`, matching the reference implementation's event loop. This is load-bearing:
callbacks that perform a single read per wakeup — control connections, log output pipes,
readiness pipes, child status pipes, console input, shutdown helper pipes — are correct only
because a still-readable descriptor is reported again. Under edge triggering each of them is a
latent event loss.

`control_socket_cb()` (`src/daemon/dinit.c`) accepts in a loop until `accept4()` returns
`-1`/`EAGAIN`. Draining is required even with level triggering because the loop delivers one
callback per iteration: a backlog of clients would otherwise be accepted one per loop turn,
which looks like a wedged control channel while the daemon idles in `epoll_wait`. Ten parallel
`dinitctl stop` calls are the regression case; all ten complete and `dinitctl list` answers
immediately.

An allocation failure while servicing a request must produce an answer, not a silent close:
`control_conn_do_oom_close()` sets `oom_close`/`bad_conn_close` and queues `CP_RPLY_OOM`; when
queueing itself fails (`queue_packet_copy()`), the single indicator byte is written directly on
the way out. `oom_replied` records that the indicator is queued, so the connection is kept alive
exactly long enough for it to flush. `dinitctl` prints `the daemon is out of memory`, or
`no response from the daemon (it may be out of memory)` when the socket closes with nothing on
it. `control_conn_create()` failing at accept time is reported by writing `CP_RPLY_OOM` on the
raw socket, since there is no connection object to route through.

## Who closes a descriptor

`dinit_event_loop_remove_fd()` only unregisters; it never closes. The watcher borrows the
descriptor and the owner closes it. This rule exists because the alternative is a double close
that is harmless until the number is reused.

- `fd_dispatch_id()` removes the watcher when a callback returns `DINIT_REARM_NONE`, and does
  nothing else. Callbacks that need the descriptor gone either run their own teardown first
  (control connection, console log watcher — the latter closes its duplicated fd) or are closed
  by their caller afterwards (`run_process()` owns the shutdown subprocess pipe).
- `proc_fd_watch_add()` returns `bool`. The log output, readiness, status and stop pipes fail
  the launch when the event loop refuses the watcher, instead of registering nothing and waiting
  for a callback that cannot arrive.
- `dinit_event_loop_add_child()` and `dinit_event_loop_add_signal()` treat `sigprocmask()`
  and `signalfd()` failures as registration failures: the entry and the loop's mask entry are
  rolled back and `DINIT_WATCHER_INVALID` is returned. The rollback restores the mask that
  `sigprocmask(SIG_BLOCK, ...)` reported, which is the thread's real previous mask — restoring
  `loop->signal_mask` instead would also unblock signals the process had blocked before the
  loop existed. All three child-watcher call sites in `proc-service.c` check the result; at
  launch the already-forked child is killed and reaped rather than left untracked.

## Timer heap

`timer_queue_remove()` replaces the removed entry with the last element and repairs the heap in
the direction the element moved: if it is earlier than its new parent, `timer_sift_up()`,
otherwise `timer_sift_down()`. Sifting down unconditionally leaves a non-root removal able to
break heap order, which would then arm a later deadline ahead of an earlier one.

The invariant is checkable and checked: `dinit_event_loop_timer_heap_is_valid()` (a test-only
export declared in `event-loop.h`) walks the array and requires every node to be no later than
its children. `tests/unit/timer-heap-tests.c` builds eight timers arranged so that removing
index 5 moves the earliest leaf in front of its new parent, asserts the invariant after every
insertion and immediately after that removal, and only then drives the loop. Asserting firing
order alone proves nothing here: a single-threaded loop repairs the heap on the next root pop
before any observer can see the corruption.

## What a reload may change

`check_settings_for_reload()` (`src/service/load-service.c`) is the gate. A stopped service may
be reloaded in place only if its type is unchanged (the type is part of the record layout here,
so a type change cannot be applied in place). A running service may be reloaded only if

- its type is unchanged and its state is `SS_STARTED`;
- every regular/`prepared-by` dependency in the new description is already started (a running
  service cannot begin waiting for something new);
- `starts-on-console` and `shares-console` are unchanged;
- a bgprocess keeps its `pid-file`;
- a process service keeps `inittab-id` and `inittab-line` (utmp builds);
- the log mode is unchanged (process, bgprocess and scripted).

The list matters because the in-place update rewrites only the command, the stop command, the
working directory and the dependencies; anything else that changes would be accepted and then
silently dropped. A refusal is a `NAK` and `dinitctl` prints `could not reload service; service
in wrong state, incompatible change, or bad service description.`; `load_error_reason()` supplies
the log line, since `service_load_error_t` has no message of its own.

## Dependency updates

`update_depenencies()` in `load-service.c` is deliberately three-phase, so that "returned false"
always means "the graph is exactly as it was on entry".

1. **Everything that can fail, before touching anything.** Resolve `depends-on` / `waits-for`
   names into records (a failure clears `pd->to`, records `load_first_error` and marks
   `load_error_was_dep`); load the `before` / `after` targets; snapshot the record's own
   dependency array (it is the record's storage and is reallocated by the additions below); and
   snapshot the dependents via `service_record_get_dependents()`. The dependents snapshot is
   taken here, not in phase 3, precisely because `get_dependents()` allocates — a failure there
   would otherwise skip the cleanup while still reporting success. An ordering target that
   cannot be loaded is only logged; the service still starts, which is what the reference
   implementation does.
2. **Add the new links, remembering each one.** Plain dependencies and ordering links are
   recorded in an undo list as they are added; on the first failure the additions of this call
   are undone in reverse order. No stale link has been removed yet, so entry and exit states are
   identical. `service_record_add_dep()` returning NULL is a failure, never something to ignore.
3. **Remove the stale links, which cannot fail.** `DT_REGULAR`, `DT_MILESTONE`, `DT_WAITS_FOR`,
   `DT_SOFT` and `DT_AFTER` entries that are no longer wanted are removed from the record
   itself; `DT_BEFORE` entries are handled separately because of their direction (below).

Watch the direction of `before`: `b` with `before = a` stores a `DT_BEFORE` dependency in **`a`'s**
`depends_on` array pointing back at `b`. It is therefore visible from `b` as a dependent whose
`from` is `a`, and clearing it means walking `b`'s dependents and removing the entries whose
owner is no longer listed. An assertion written against `a`'s dependents passes whatever the
code does. `tests/unit/load-tests.c` (`case_ordering_reload`) asserts both directions with
`count_before_dependents()` / `count_after_deps()`: replace, repeat, and remove, for `before` and
`after`.

Between phases 2 and 3, `service_record_compute_dep_depth()` is checked against `MAX_DEP_DEPTH`
while the additions can still be undone; the depth is recomputed after phase 3 has dropped
links, and a failure to propagate the new depth is logged rather than turned into a refused
reload, since the graph is already correct at that point. During a reload the old links are
still attached when the limit is applied, so a reload that both removes and adds can be refused
for a depth it would not really end up with — a loud refusal, never a wrong number.

`update_command_and_dependencies()` runs the dependency update **first** and only then writes the
command, stop command and working directory: the dependency step allocates and can fail, and a
command already written into a live record cannot be put back. `base_process_service_set_command()`
takes ownership of the parts array produced by `separate_args()` (it becomes `exec_arg_parts`);
freeing it afterwards leaves the record with a dangling argv.

Coverage: `tests/run5.sh` (5 differential cases — `after-replace`, `after-remove`,
`before-replace`, `repeat-reload`, `swap`) uses a bgprocess whose `pid-file` never appears as a
"stuck starting" service, which makes an ordering link observable from outside.
`before` alone has no externally visible effect (an ordering link never forces its target to
start), so the `before` cases are regression guards; the graph itself is asserted in
`case_ordering_reload`.

## Unload

`service_set_unload_service()` treats the dependency graph as something that must be accounted
for, not repaired afterwards.

- `service_record_unload_preconditions_ok()` is a read-only pass over the record and the whole
  service set: every link must have `from ==` its owner, a live target, and must be referenced
  from that target's `dependents` (and the mirror image, which is the case that hides: a
  referrer pointing at a link its owner no longer has, visible only from the dependents side).
  If anything disagrees, the unload is refused and the record stays exactly as it is — the
  defect stays observable instead of becoming a dangling pointer.
- `create_placeholder()` refuses to return a record the set will not track, and destroys the
  shell otherwise. A placeholder that nobody can find by name would never be freed and would
  keep pointing at migrated dependencies.
- `service_record_migrate_ordering_links()` moves the links that outlive the record — `DT_AFTER`
  entries out of `dependents`, `DT_BEFORE` entries out of `depends_on` — into the placeholder.
  Both capacities are reserved before the first link is touched, the objects are *moved* (both
  directions of a link keep pointing at the same dependency), and if the space runs out the
  already-moved links are put back. Either every eligible link moves or none does.
- The consumer hand-off (output pipe, `log_consumer` back pointer) is the last step, after the
  only fallible one. Re-pointing a consumer at a placeholder that then had to be thrown away
  would leave the process service reading from a record that no longer exists.
- `service_record_prepare_for_unload()` runs afterwards and cannot fail. It is also the loader's
  teardown path for records whose load failed, so it must tolerate a corrupted graph: it logs
  `Dependency graph inconsistency during unload: ...` and drops what it cannot account for
  (a link with no owner, a link its owner does not list), and it removes dependency entries by
  object identity, never by a stale index. The dependents array is detached and iterated from a
  private snapshot, because `remove_dep_at_index()` can release a record and run stop
  propagation that re-enters and rewrites dependency lists.
- Ownership of a destroyed placeholder sits in exactly one place: `prepare_for_unload()`
  removes and destroys a placeholder whose last referrer is gone, and the vtable destructor owns
  the free.

`process_unload_service()` (`src/control/control.c`) detaches the connection's listener before
the attempt because the record is destroyed on success. On failure it restores the listener and
answers `NAK`; only on success does it answer `ACK` and drop the handles, which are matched by
integer value because the record's address is dangling by then. If the listener cannot be
re-attached, the connection is dropped rather than left holding handles whose events never
arrive.

## Placeholders and the log pipe

A placeholder can own the output pipe of an unloaded service, so that a `consumer-of` client
keeps reading across the unload.

`service_record_absorb_placeholder()` adopts a placeholder's links when the service is loaded
again, and moves the pipe and the consumer back reference onto the replacement. The type is
checked before any pipe field is written: every record's vtable carries a
`transfer_output_pipe` callback, so testing the callback proves nothing, and casting an internal
service to a process service writes past its allocation. A record that cannot own the pipe has
the descriptors closed instead.

`load_reload_inner()` refuses a reload whose replacement cannot carry the pipe — the placeholder
has a log consumer, and the new record is not a process, bgprocess or scripted service with
`log-type = pipe`. The partially built record is rolled back, the consumer links are undone, the
placeholder stays in the set, and the refusal is reported as a load error (so `dinitctl` prints
the same text as any other load failure). A failed absorb likewise keeps the placeholder: it
returned false without moving anything, so destroying it would leave every link it holds
dangling.

Known divergence from the reference implementation: the reload path loads the `before` / `after`
target records and keeps them in the service set, so `dinitctl list` shows them (`{-}`, stopped)
where the reference does not. It changes no state transition. The shell cases only print the
reloaded service's line, which is why they do not see it.

## Allocation failure

Two injectors live under `tests/`:

- `tests/unit/failalloc.c`, an `LD_PRELOAD` shim with `failalloc_arm(n)` /
  `failalloc_arm2(a, b)` / `failalloc_disarm()` / `failalloc_count()`. It fails exactly the
  indicated allocations, so the recovery path runs with a working allocator afterwards — which
  is what makes "did it roll back cleanly?" testable. Works on glibc and musl alike.
- `tests/oom-inject.c` (`OOM_FAIL_AT`, `OOM_FAIL_REPEAT`, `OOM_GATE_FILE`, `OOM_BACKTRACE`),
  driven by `tests/oom-scan.sh` against a real daemon: rewrite `b`'s dependency from `a` to `c`,
  reload, then try to stop `a`.

`tests/unit/oom-tests.c` is the systematic check. It runs a load/reload/unload/dependency
sequence, records how many allocations the baseline makes, and then fails each one in turn in a
fresh process (a crash is reported, not fatal to the suite). After every step it re-checks the
graph: no NULL records, no record without a name, valid states, `dep->from` agrees with its
owner, both directions of every link agree, and the consumer back reference is symmetric in
both directions (`b->consumer_for == a` **and** `a->log_consumer == b`). The permitted number of
inconsistent injection points is `KNOWN_INCONSISTENT_MAX`, currently 0, and it may only go down.

`tests/oom-scan.sh` states its expectation explicitly, because "is `b` still running" is the
wrong question — stopping `a` is the measurement:

| reload | `stop a` | meaning |
| --- | --- | --- |
| took effect | succeeds | the dependency on `a` was replaced |
| refused / OOM | refused: `cannot stop service 'a' due to the following dependents: b` | the old dependency survived the failed reload |

`b` must be running in both cases. Anything else is reported as `CRASH`,
`INCONSISTENT_DEP_GONE` or `INCONSISTENT_OTHER`. The control-connection allocations at the very
start of the sweep are the points where the client gets an OOM reply instead of a refusal; the
script treats `oom` + a blocked stop as success, because that pair still means "nothing was
applied".

Environment building follows the same rule: `env_map_t` carries a `failed` flag
(`env_map_fail()` / `env_map_failed()`), and callers treat a failed build as a hard failure —
`proc-service.c` sets `errno = ENOMEM` and aborts the exec, the loader reports
`out of memory building the environment` and fails the load. A failed build is not an empty
environment: exec'ing with one would drop the service's configured environment (or keep a
variable it excluded).

## The shutdown helper path

`run_process()` (`src/daemon/shutdown.c`) runs `umount`, `swapoff` and `shutdown-hook` with their
output on a pipe drained by the event loop.

- A failed `fork()` marks the state terminated and appends a warning; a refused child watcher
  reaps the child synchronously through `wait_child_status_blocking()`. Either way the caller's
  loop terminates: without that, shutdown would spin on a notification that can never arrive.
- `wait_child_status_blocking()` polls the output pipe every 100 ms and appends what arrives
  before checking `waitid(..., WNOHANG)`. It truncates each read to the ring buffer's free space
  (`subproc_buffer_append_raw()` clamps as well) — dropping output is acceptable, leaving bytes
  unread is not, because an unread byte stops a blocking child. On EOF it stops polling and
  leaves the descriptor open: `run_process()` closes it once, and a second close could hit an
  unrelated descriptor that reused the number.
- The pipe is created with `pipe2(pipefds, O_NONBLOCK)`, and `O_NONBLOCK` lives on the open file
  description, so the child would inherit a non-blocking writer and see `EAGAIN` — silently
  losing output beyond the pipe buffer. The child therefore clears `O_NONBLOCK` on its own end
  before `dup2()`, and reports on stderr (already the pipe) if `F_GETFL`/`F_SETFL` fails, because
  refusing to run a shutdown script is worse than running it with possible truncation.

`src/daemon/subproc-buffer.c` holds the output ring. When a message does not fit it does not
reset the buffer: `subproc_buffer_mark_overflow()` truncates back to the last newline (keeping a
complete-line prefix), writes a 16-bit marker, and draining emits the kept lines, then
`[Some output has not been shown due to buffer overflow]`, then continues after the marker.
Repeated overflow rewrites the previous marker instead of appending another, so noise cannot
consume the buffer with markers; a single message longer than the buffer fills it first, so the
marker has something to mark. `tests/unit/subproc-buffer-tests.c` covers plain output, one
overflow keeping complete lines with exactly one notice, ten consecutive overflows collapsing
into one notice, and an oversized message keeping its head.

Reachability: this path runs only from the PID 1 shutdown sequence. `tests/qemu-pid1-tests.sh`
drives a real one but compares its output rather than the pipe mechanics, hence the unit tests.

## Long runs

`tests/longrun-tests.sh` is the leak and race probe. Scenarios (`startstop`, `restart`,
`cancel`, `readiness`) each keep a daemon alive with a resident service, hammer it, and sample
the daemon's own `/proc/<pid>/fd` count and RSS every 100 iterations; the assertion is that the
growth stays within `FD_LIMIT` (2 descriptors) and `RSS_LIMIT` (4096 kB) across the run.
`tests/fd-leak-loop.sh` is the small manual version: 100 start/stop cycles plus 20 reloads,
printing the descriptor count every 20 iterations and after the reloads. A leak is invisible in a
functional test — the daemon keeps working while the clock runs out — so a new watcher needs
exactly one owner that closes it.
