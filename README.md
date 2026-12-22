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

- **C23**, with a small C18 compatibility shim (`src/core/dinit-compat.h`) so the
  tree still builds on older compilers; `-std=c18` is what the CI here uses
  because the build host has gcc 11.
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
- **New setting `run-once`** (scripted services only, upstream has no
  equivalent): once the start command has succeeded, later start requests
  report success without running it again. Meant for operations that cannot be
  undone, such as mounting a filesystem. Defaults to off, so service
  descriptions that do not use it behave exactly as upstream.
- **cgroup descendants are killed on force-stop:** when a service runs inside a
  cgroup (`run-in-cgroup`) and is force-killed, `cgroup.kill` is written first,
  so children that `setsid()`'d out of the process group die too. Upstream
  lists this as an open item. Needs kernel 5.14+; on older kernels the write
  fails silently and the process-group signal still applies.
- **Stale cgroup v1 lines are ignored** (same issue as upstream #587): when
  `/proc/self/cgroup` lists v1 controllers but no v1 hierarchy is actually
  mounted in the namespace, the first (v2) line is used instead of refusing to
  resolve a path. Decided with `statfs` on `/sys/fs/cgroup/*`, not by parsing
  `/proc/self/mountinfo`. Only applies when the first line really is the v2 one.
- **An empty `stop-timeout` is refused.** Upstream parses an empty value as `0`,
  and `0` means "wait forever", so a line truncated by an editor turns into a
  stop that never completes without anything in the log to explain it. Every
  other malformed value is rejected by both implementations with the same text.
- **Value validation is table-driven.** Which settings hold a service name, and
  which kind of name, is a column in `all_settings[]`
  (`SV_NONE`/`SV_SERVICE_NAME`/`SV_CHAIN_TO_NAME`/`SV_DEP_NAME`), and the parser
  enforces it in one place instead of inside each case body. A setting added to
  the table cannot be silently unvalidated; `tests/unit/settings-tests.c`
  asserts the column's contents, and flipping one entry to `SV_NONE` fails it.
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
- **`dinitctl enable` offline and online behave differently, on purpose.**
  Without `--offline` the daemon is told about the new dependency
  (`ENABLESERVICE`/`REM_DEP` with the two service handles) in addition to the
  link being written; with `--offline` only the link is written. Both directions
  are pinned by `tests/dinitctl-enable-tests.sh`.
- **`dinitctl enable/disable` refuses descriptions it cannot resolve.**
  Both read `via` / `waits-for.d` / fixed-dependency settings out of the
  description as plain text. Upstream instead runs the full loader (following
  `@include`, expanding variables against the daemon's environment and
  `--env-file`). A text scan cannot see a setting that an included file sets or
  overrides, and cannot expand `$VAR`, so rather than writing the dependency
  entry into the wrong directory and reporting success, we refuse with an
  explanation when the description uses `@include` or when a value we need
  contains a variable reference. `--env-file` is accepted but warns that it has
  no effect. `tests/dinitctl-enable-tests.sh` pins both refusals and checks that
  a plain description still works.
- **`known-divergences.txt` is the only list of intentional differences.**
  `tests/diff/settings-matrix.py` (meson test `settings-matrix`) runs every
  setting in the table against 19 edge-case values on both binaries and compares
  three things separately: exit status, message content (as a multiset, so order
  cannot mask it) and message order. A whitelist entry declares which of those
  may differ; anything undeclared fails, and a declared dimension that never
  differs fails as over-broad -- so `both` cannot be used as "either may differ",
  and a `text` entry still asserts the exit status. Both streams are captured
  merged, because capturing them apart invents an ordering neither binary
  produced, and each line is compared verbatim (only genuinely empty lines are
  dropped, so a moved leading space is a difference).
  The matrix runs in two phases: 1121 single-setting pairs (59 settings x 19
  values) plus 29 whole-file scenarios, because one setting per file cannot see
  `depends-on` + `after`, a repeated setting, or substitution interacting with
  dependency resolution -- which is exactly where `command += ...` was silently
  replacing the command instead of extending it. `--only settings|scenarios`
  runs one phase, and the whitelist checks only police the phases that ran.
  Currently 1150 cases, no unexpected differences.
- Settings that differ from upstream on purpose, beyond those above: an empty
  `start-timeout` is refused for the same reason as `stop-timeout`; an empty
  `X.d` setting means "no directory" (upstream concatenates the service's own
  directory with nothing and then treats every neighbour as a dependency, which
  usually reports a dependency cycle against the service itself); `chain-to` is
  checked by `dinit-check` (upstream's checker drops it before looking, because
  its record type never copies the value).
- Two upstream message bugs are not reproduced: the reference prints just the
  setting name for a malformed `socket-permissions`/`logfile-permissions` (its
  message has no format specifier), and it reports an unreadable `X.d` directory
  with a comma where every other description-level error uses a colon. Both are
  message text only; the verdicts match. Substitution errors carry the file and
  line here (`Service 'x' (<dir>/x:3): depends-on: invalid/missing variable name
  after '$'`); upstream drops the position and writes `setting 'depends-on'`.
- The `shutdown` binary is compared as far as exec, arguments and exit path; the
  scripts it then runs belong to the host system and are out of scope.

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
