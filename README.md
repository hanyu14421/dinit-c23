# dinit-c23

An independent, pure C23, Linux-only reimplementation of
[dinit](https://github.com/davmac314/dinit) — the service manager and init
system — validated case-by-case against the upstream C++ build using dinit's
own test suites.

The C implementation is Copyright (c) 2026 hanyu14421 and released under 0BSD:
use it for anything, no attribution needed, no warranty (see `LICENSE`).

Upstream: `master` at 0.23.1pre, used as the behavioural reference only. The whole
tree, tests included, is 0BSD - the test cases pin the same scenarios as upstream
because that is what makes a behaviour diff meaningful, and scenarios are not
expression (`NOTICE` has the long version).

> **Research code, not a product.** No guarantee of behavioural equivalence with
> upstream, and **not for use as PID 1 on any machine you care about**. Provided
> "AS IS" without warranty of any kind. Commercial use is permitted but carries
> the same defects with more at stake: if it fails in production, the
> consequences are yours alone — see [`DISCLAIMER.md`](DISCLAIMER.md).

## What this is

The upstream implementation is C++17 with a portable OS abstraction layer
(dasynq). This port keeps the architecture and the observable behaviour, and
replaces the language and the platform layer:

- **C23**, using only the extensions gcc and clang share (cleanup attributes,
  statement expressions, `__builtin_*_overflow`). `meson` probes for `-std=c23`
  and falls back to gcc's `-std=c2x` spelling on gcc 13; gcc >= 14 and clang >= 16
  build the sources as strict C23. The only shim left in `src/core/dinit-compat.h`
  is the `nullptr` keyword for compilers that do not report C23.
- **Linux only.** epoll / signalfd / timerfd / pidfd-free `waitid` replace the
  dasynq event loop; there is no BSD or macOS support and none is planned.
- **Meson** instead of the upstream hand-written makefiles. Three variants:
  glibc dynamic, musl static, and glibc with `libcap`.
- Sources are grouped by function (`core/ env/ service/ control/ daemon/ tools/`),
  one header next to its implementation. See `src/README.md`.

## Build

```sh
meson setup build
ninja -C build
meson test -C build            # unit tests + differential tests
sudo ninja -C build install    # dinit, dinitctl, dinit-check, dinit-monitor, shutdown
```

Strict variant: warnings become errors, which turns the `-Wswitch` guard over
`all_settings[]` from a complaint into a failed build. Use it in CI, not as the
default (a new compiler is allowed to add a warning without breaking a
downloader's build):

```sh
meson setup build-strict -Dwerror=true
ninja -C build-strict && meson test -C build-strict
```

musl static build:

```sh
PATH=/path/to/musl/bin:$PATH meson setup build-musl --cross-file meson-musl.ini
PATH=/path/to/musl/bin:$PATH ninja -C build-musl
```

`test-build.sh` builds every variant and runs the whole suite; `scripts/build-musl.sh`
only does the musl one.

Running the differential tests needs a compiled upstream tree to compare against:

```sh
meson configure build -Dreference_bindir=/path/to/dinit/src
meson test -C build
```

The QEMU case (`qemu-pid1-tests.sh`) needs an initramfs sysroot from
`tests/qemu/setup-qemu.sh`; it boots the binary as a real PID 1 and diffs the
serial transcript against upstream. Without the sysroot it exits 77 (skip).

## How it is verified

The point of the port is not "it compiles", it is "it behaves the same". Every
claim below is a difference of two transcripts, upstream vs. this tree, byte for
byte after normalising pids, timestamps and ANSI escapes.

| Suite | Cases | Result |
| --- | --- | --- |
| upstream `igr-tests` (integration) | 27 | 27 pass |
| `dinitctl` console differential | 40 | 40 identical |
| upstream unit tests (proctests, loadtests, env, iostream, cptests) | 6 binaries | all pass, glibc + musl |
| `dinit-check` (offline and `--online`) | 20 | 20 identical |
| `dinit-monitor` output formats | 20 | 20 identical |
| `--console` interactive menu | 4 | 4 identical |
| PID 1 in QEMU (real kernel, real `reboot()`, real utmp) | 19 | 19 identical |
| long-run / race probes | 4 host + 3 QEMU | no fd, RSS or cgroup growth |

The long-run suite drives 500 start/stop cycles, hundreds of automatic restarts,
start-cancelled-mid-flight, and readiness-notification races, sampling the
daemon's own `/proc/PID/fd` and `VmRSS`. It is tagged `long`; skip it with
`meson test -C build --no-suite long`.

`EXTRACTABLE.md` sorts the tree by engineering asset: what is pure scaffolding
that can be lifted into a new project as-is, what is a fresh C implementation
sitting on an upstream behaviour, and what is a port of an upstream test.

`NOTES-for-a-future-init.md` collects what the port taught about writing a
service manager in C — the layering that survives, the state machine, and the
handful of traps that cost the most time.

`CONVERSION-REPORT.md` documents the whole port: what was rewritten how, the 69
bugs found by differential testing (each with the upstream code path it
disagreed with), and the remaining known differences.

`CLOSED-ITEMS.md` lists every finding filed against this tree and the conclusion
it reached: 87 fixed, five not adopted, and the reason for each of the five. It is
meant to be read before filing a new one — most of what a code reading turns up
has been answered, and the answers are worth more than another copy of the
question. The issue template asks for the commit the code was read from, because
a report quoting an older snapshot costs a verification round and adds nothing.

## Known differences

- **Deliberate improvement, not a copy artefact:** when a shutdown stalls, this
  implementation logs `Shutdown waiting on: <services>` after ten seconds and
  every thirty seconds after that. Upstream stays silent, which is listed in its
  own `TODO` as an open issue. Everything else in this list is a gap; this one is
  an intentional addition and is the only place where behaviour goes beyond the
  reference.
- **Second deliberate addition:** interrupting a shutdown that is already in
  progress sends `SIGKILL` to whatever is still running, so `^C` twice ends a
  shutdown that a stuck service would otherwise hold for its full
  `stop-timeout`. Upstream lists this as an open item in its `TODO`.
- **cgroup descendants are killed on force-stop:** when a service runs inside a
  cgroup (`run-in-cgroup`) and is force-killed, `cgroup.kill` is written first,
  so children that `setsid()`'d out of the process group die too. Upstream
  lists this as an open item. Needs kernel 5.14+; on older kernels the write
  fails silently and the process-group signal still applies.
- **A relative `depends-on.d` / `depends-ms.d` / `waits-for.d` resolves beside the file
  that named it, not beside the service description.** Upstream reads the value against
  `input_stack.current_file_name()`, which for a setting inside an `@include`d fragment is
  the fragment's own path - and it uses that name *lexically*, so a relative `@include`
  path resolved the directory against the working directory. This port anchors the scan to
  the directory descriptor of the file that was actually opened, so a fragment's
  `depends-on.d = dropins` finds `dropins` next to the fragment wherever the daemon was
  started. The scan is still deferred until the whole description is read (the value can be
  overridden later in the file), so the descriptor is duplicated when the setting is seen.
- **A description is recorded against the file that was parsed, not against its path.**
  The modification time `dinitctl status` compares against (`modified since loaded`) is
  taken with `fstat()` from the descriptor the loader read, before parsing, as upstream
  does. Sampling `stat(path)` after the parse recorded the timestamp of whatever the path
  named *by then*, so an atomically replaced description suppressed exactly the warning
  that should have appeared.
- **A description that changes between the two parses is refused.** When the description can
  alter its substitution environment it is parsed twice (an environment cannot be known
  before it is read). The second pass must open the same files, in the same order, with the
  same device/inode/size/mtime/ctime as the first; otherwise the load fails with
  `service description changed while it was being loaded` instead of building a record from
  two versions. Upstream parses once and has no such window; `dinit-check` reaches the same
  verdict as the daemon.
- **`run-in-cgroup` names a parent, and each service gets a cgroup below it.**
  The configured value is resolved once - an absolute value from the cgroup
  root, a relative one below the daemon's own cgroup, with no `..` component
  in either case - and that rule is shared by the child-side entry and by the
  force-stop cleanup, so both reach the same cgroup. The service is then placed
  in a per-service group created at start, named `dinit-<service name>` when the
  name is portable and short (a legal cgroup component: `[A-Za-z0-9._-]`, at most
  76 characters), and `dinit-<sanitised name>+<16-hex hash of the original name>`
  otherwise. Sanitising alone is not enough: `inst/1` and `inst_1` would share a
  group, as would two long names with a common prefix, so the hash keeps them
  apart. The `+` is a namespace marker: a plain name cannot contain it, so a
  literal service name spelled like a hashed component (issue #169) cannot
  collide with the group of a different service. The force-stop `cgroup.kill`
  writes only to that group. Attaching a service to a
  shared group and killing the group would terminate every other workload in
  it, so this implementation does not do that. If the per-service group cannot
  be created (permissions, read-only hierarchy) the service is attached to the
  configured group as before and no cgroup-wide kill is attempted - the
  process-group signal still applies, and nothing outside the service dies.

  The group is decided and created by the daemon **before** the fork, so "this group is ours"
  is a recorded fact rather than something the child reports back: a directory the child made
  could not be told apart from a leftover somebody else owns, and the kill and the removal must
  never be aimed at a group that is not ours. The stop command is put in the same group as the
  service, so the group stays non-empty while the service is still being brought down. When the
  service's own processes are gone the group is removed again - an empty directory that still
  has an escaped descendant or a running stop command in it refuses the removal (`EBUSY` /
  `ENOTEMPTY`) and stays, which is the intended outcome rather than an error. Without this the
  daemon leaked one empty cgroup per service for its whole lifetime. `tests/unit/cgroup-path-tests.c`
  drives the create/reuse/remove/fallback lifecycle over a temporary directory in place of
  `/sys/fs/cgroup`, since a container without a writable hierarchy cannot exercise it for real.

  A value the daemon cannot resolve is refused when the description is read, by the checker and
  the daemon alike: a `..` component, an empty value, and `/` (or any run of slashes - the cgroup
  root, where a cgroup-wide kill would reach every process on the machine). The last one used to
  pass the checker and fail only at start, which is the half that matters least.

  Two details are taken from systemd, which solved the same two problems in
  `cg_trim()` and `cg_kill()`/`cg_kill_recursive()`:

  - Removal walks the **whole subtree**, not just the top directory. A service may create its own
    subgroups inside its group (a nested container runtime, another service manager); a top-level
    `rmdir` alone leaves those behind and then the group cannot be removed for the rest of the
    daemon's life. Like `cg_trim()`, the walk is depth first and tolerates `ENOENT`/`ENOTEMPTY`/
    `EBUSY`, because a directory that still holds something must stay - making a live cgroup
    unreachable is worse than leaving it where it is.
  - The SIGKILL escalation has a fallback for kernels **before 5.14**, which have no
    `cgroup.kill`. There, the pids of the group and of the groups below it are read from
    `cgroup.procs` and signalled one by one, and the walk repeats until it yields nothing new,
    because a single pass loses a process that forks between the read and the kill. The loop is
    bounded; the process-group signal that follows is the backstop.

  Emptiness is not guessed from a failed `rmdir` where the kernel can be asked: on cgroup v2 the
  `populated` field of `cgroup.events` covers the whole subtree, so a group the kernel reports as
  populated is left alone without walking it (and a garbage or missing `cgroup.events` leaves the
  answer unknown rather than reading as "empty" - guessing here would delete a live cgroup). This
  is the same check systemd's `cg_is_empty()` makes. cgroup v1 has no such file, and there the
  depth-first walk alone decides.

  A stale group with the service's own name (a leftover of a previous daemon that was killed
  outright) is adopted rather than refused: the name is the service's, so its processes are the
  service's, and a force-stop kills them together with the current ones. That is the same property
  systemd relies on when a unit's cgroup is found populated from a previous run.

  Because adoption is a decision and not an accident, it is reported. Nothing in a cgroup directory
  can record an owner - the kernel provides the files and nothing else - so the check says only
  what it can: when the daemon first puts a group under a parent it has not used yet, and that
  parent already holds `dinit-*` groups, it warns once, naming the first one, and states both
  readings - a leftover from a killed daemon (adopted, harmless) or a second dinit sharing the
  parent (its services are within reach of a force-stop; give each daemon its own parent cgroup).
  A group that already exists with processes in it is likewise announced when the service starts,
  rather than being taken over silently. This is the one property systemd gets for free by owning
  the whole hierarchy and that a run-in-cgroup design has to check for instead.
  `run-in-cgroup` is therefore launch-time, not reloadable: a running service
  keeps the group its process tree was placed in, and a reload that changes or
  removes the setting is refused until the service is stopped. A `..` component
  is rejected when the description is read.
- **Stale cgroup v1 lines are ignored** (same issue as upstream #587): when
  `/proc/self/cgroup` lists v1 controllers but no v1 hierarchy is actually
  mounted in the namespace, the first (v2) line is used instead of refusing to
  resolve a path. Decided with `statfs` on `/sys/fs/cgroup/*`, not by parsing
  `/proc/self/mountinfo`. Only applies when the first line really is the v2 one.
- **Empty values are read as `0`, exactly as upstream reads them** — including
  `stop-timeout`, where `0` means "wait forever". The port used to refuse the empty form of the
  four time settings (`stop-timeout`, `start-timeout`, `restart-limit-interval`,
  `restart-delay`); that refusal is gone, because a description has to load the same way on both
  implementations. Two empty values are still refused, both because upstream's reading of them
  is demonstrably wrong: an empty `depends-on.d`/`depends-ms.d`/`waits-for.d` (upstream joins the
  parent path with `""` and then loads every sibling service as a dependency, which in the
  checker usually surfaces as a dependency cycle against the service itself) and an empty
  `run-in-cgroup` (upstream resolves it to the cgroup root). Both are recorded in
  `tests/diff/known-divergences.txt` as deliberate refusals rather than left implicit.
- **Value validation is table-driven.** Which settings hold a service name, and
  which kind of name, is a column in `all_settings[]`
  (`SV_NONE`/`SV_SERVICE_NAME`/`SV_CHAIN_TO_NAME`/`SV_DEP_NAME`), and the parser
  enforces it in one place instead of inside each case body. A setting added to
  the table cannot be silently unvalidated; `tests/unit/settings-tests.c`
  asserts the column's contents, and flipping one entry to `SV_NONE` fails it.
- **A process that dies while its service is stopping for a restart counts
  against `restart-limit-count`.** When a restart is under way and the service is
  still waiting for a dependent to stop, an unexpected exit used to go straight
  to `stopped()` and be restarted, so a service that had already exhausted its
  restart limit got one extra run. The exit is now checked against the limit
  first: at the limit the service stays stopped. Upstream restarts without
  checking, so this is a deliberate deviation (a strict improvement).
- **`dinit-check` warns about `prepared-by` + `smooth-recovery`.** The two
  settings do not compose: smooth recovery restarts the process without stopping
  the service, so the preparation service is never re-run. Upstream documents the
  interaction but says nothing at load time. This port prints a warning from
  `dinit-check` (and nothing else changes: the daemon accepts the configuration
  and the checker still exits 0), because a warning is advice, not a rejection.
- **Dependency depth is the *longest* chain, counting only nesting edges.**
  `MAX_DEP_DEPTH` (32) bounds load recursion, so the deepest branch is what
  matters. Upstream's daemon takes the minimum instead (its own `dinit-check`
  takes the maximum), which lets "one short branch + one 40-deep branch" through
  the limit; and it counts `after`/`before`, which are ordering links, so a
  service that merely has to start late gets an inflated depth. Here: `max`,
  ordering links excluded, computed at load time (upstream's daemon never
  initialises it while loading), and a dynamic add/remove that would exceed the
  limit is refused **and rolled back** instead of silently committing a
  half-updated graph.
- **`dinitctl enable svc@arg` writes a *working* link target.** The link entry is
  named `svc@arg` (the dependency name), but its target is `../svc` — the argument
  is not part of the description file name. Upstream appends the full argument
  string, so its target is a dangling link (its own comment concedes the target
  "may be broken"; nothing reads it). Also differs: a name too long to fit in a
  relative target is refused instead of silently truncated.
- **Absolute paths are fixed at configure time, not by `mconfig.h`.**
  `dinit` re-executes itself for a soft reboot and execs `<sbindir>/shutdown`;
  both paths come from `dinit-paths.h`, generated by Meson from `prefix`,
  `bindir` and `sbindir`, so they always agree with where `meson install` puts
  the binaries. `src/mconfig.h` keeps `/usr/bin` and `/usr/sbin` only as
  defaults for builds that do not go through Meson. `tests/install-path-tests.sh`
  compares the paths in the binary against the configured layout.
- **`dinitctl enable` offline and online behave differently, on purpose.**
  Without `--offline` the daemon is told about the new dependency
  (`ENABLESERVICE`/`REM_DEP` with the two service handles) in addition to the
  link being written; with `--offline` only the link is written. Both directions
  are pinned by `tests/dinitctl-enable-tests.sh`.
- **`dinitctl enable/disable` reads the description through the loader.**
  Both run the same parser the daemon runs (`load_service_for_enable()`), so
  `@include` is followed, variables are expanded against the editor's
  environment (the daemon's environment when online, the environment file when
  offline), and anything the daemon would refuse to load is refused here too -
  with dinit's own diagnostics. `@meta enable-via` picks the default holder.
  Two deliberate narrowings: `dinitctl` has no `--env-file` option (upstream has
  none either; offline mode always reads `$DINIT_CS_ENV` / the environment
  file), and a holder given as `name@arg` is refused instead of being looked up.
  `tests/dinitctl-enable-tests.sh` pins all of it.
- **`dinitctl enable/disable` moves the file system side first, and rolls it back
  if the daemon refuses.** Upstream tells the daemon first: if the link then
  cannot be written (or removed), it leaves the two halves disagreeing and adds a
  note ("service was enabled for now; persistent enable failed"). Here the link
  is written/removed first, so a permission or disk error happens before the
  daemon is touched - nothing changes at all - and if the daemon rejects the
  change afterwards the link is put back, with the reason printed. Either way a
  failed command leaves the running graph and the disk describing the same thing.
  `disable-fs-failure` / `enable-fs-failure` in `tests/dinitctl-enable-tests.sh`
  make the directory unwritable and assert both halves.
- **`dinitctl enable/disable` waits for the outcome.** When enabling, the command
  returns only once the service has started (non-zero exit if it fails); when
  disabling, it waits for the stop, or says
  "disabled service is not stopping; it may have other dependents" when the
  service is still needed. The status is the one carried by the v7 command reply
  (`CP_CMD_ENABLE_SERVICE_V7` / `CP_CMD_REM_DEP_V7`); talking to an older daemon
  falls back to a separate status query, which is racy - that race is the reason
  v7 exists. `DINITCTL_CP_VERSION_MAX` (test-only) forces the older path.
- **`options` is applied word by word, never cleared.** The three console
  options are one mutually exclusive group, and later words win: `runs-on-console`
  clears `shares-console`, `shares-console` clears `runs-on-console`,
  `starts-on-console` clears both. Upstream writes each word into the record as
  it is parsed, so `options =` also *adds* to what earlier lines set (a second
  `options =` line does not reset the group). This port used to parse `options`
  into a temporary mask and OR it in, which cannot express "the later mode wins",
  and its `=` branch replaced the whole flag word, losing earlier lines. Both are
  now done the upstream way, and a word the parser does not know fails the whole
  description. `options +=` is refused by both implementations (upstream marks the
  setting `supp_plus_assign=false`).
- **Control-protocol service names keep the documented character set.** Upstream
  `validate_service_name` documents "not empty, not starting with `.` or `@`, and
  before `@` only `[A-Za-z0-9._-]`", but its loop is dead code (`return true`
  above it), so in practice any non-empty name passes. Here the documented rule is
  enforced, which keeps `/` and control bytes out of a string that is later pasted
  into a description-file path; everything after `@` is free-form, including a
  trailing `@` with an empty argument, exactly as upstream behaves. Names that
  could never be description files are refused with `BADREQ` instead of producing
  a confusing "file not found".
- **`dinitctl enable/disable` asks the daemon where its descriptions are.** Online,
  the directory comes from `QUERYSERVICEDSCDIR`, so `dinitctl -d elsewhere enable
  svc` edits the tree the *daemon* reads. Upstream does the same; an earlier
  version of this port trusted its own `-d` and quietly wrote the link into a tree
  the daemon never looks at.

## Scope

This is a study project. The question it answers is not "can a service manager
be written in C" but "where exactly does a hand-rewritten C implementation
diverge from the C++ original, and why" — which is why half the repository is
tests that diff two binaries against each other. The 69 divergences found by
those tests are the actual output; the code is the apparatus.

It is not a drop-in replacement for production systems, it does not track
upstream commits, and the port is Linux-only by design.

This repository is a **finished study snapshot**, not the ancestor of anything.
A from-scratch init would start in a new repository with a clean history —
`NOTES-for-a-future-init.md` is the part meant to travel, the code is not.
