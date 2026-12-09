# Notes for a future init

What this port taught me, written for the version of me that starts an init
system from scratch instead of translating one. Nothing here is about dinit
specifically; it is about where a service manager written in C goes wrong.

## How to use these notes

Read this file. Do not read `src/` of this repository while writing the new one,
and do not copy anything out of it.

That is not packaging advice, it is the licensing condition: the new project gets
a free choice of licence only if it does not inherit the expression of this one.
Copying a function, a comment or a struct layout across, even into a new
repository, makes the result a derived work again and drags Apache-2.0 along
with it. The notes are prose written here, they carry no such constraint — take
them, leave the code.

## Layering that survives

The C++ original organises everything around inheritance: `service_record` →
`base_service` → `base_process_service` → `proc_service`, with virtual calls
resolving at run time. Translating that literally into C produces a struct with
a `const void *vtable` and four function pointers, which is worse than either
language: you pay the indirection without getting the polymorphism.

What actually maps cleanly onto C is five flat layers, in this order:

1. **Event loop** — epoll + signalfd + timerfd, one dispatch table keyed by
   watch id. Nothing above it knows what a service is.
2. **Service graph** — records, states, dependencies, the two queues
   (transition and propagation). Pure bookkeeping, no syscalls except `fork`.
3. **Process supervisor** — launch, console handoff, readiness notification,
   exit status reaping, cgroup attach. The only layer that touches children.
4. **Control protocol** — socket, framed messages, version negotiation.
5. **Front ends** — daemon glue, `dinitctl`, monitor, check.

If two layers need to talk in both directions, the boundary is wrong. Every
place this port got confusing was a place where the supervisor reached into the
graph or the graph reached into the supervisor.

## State machine

Three fields, and they must be enough: `state` (STOPPED / STARTING / STARTED /
STOPPING), `desired_state`, and the two waiting flags (`waiting_for_deps`,
`waiting_for_console`). Everything else is derived.

The hard part is not the states, it is that every state change has to be
**queued**, not applied inline. A service that stops can cause dependents to
start, which can cause another service to fail, which can restart the first one
— and that chain must be walked in order, one step per loop iteration, or you
get reentrancy bugs that only show up with three or more services. Two queues
(transition and propagation) processed at the top of the loop is the simple
answer; dinit does the same thing and it is worth copying.

## Things that bit, that will bite again

**Signal dispatch order.** `SIGCHLD` from signalfd and an EOF on a readiness
pipe can land in the same `epoll_wait` return. Whichever is handled first
decides whether the exit status is visible when the failure is reported. Handle
signalfd entries before fd entries, and inside the readiness handler reap with
`waitid(P_PID, pid, ..., WNOHANG)` before declaring failure. Symptom when you
get it wrong: `Reason: unknown reason` in one code path and the correct status
in another, from the same event.

**Defaults carry the policy.** `failure-conditions` defaulted to "nothing is a
failure", which silently disabled `restart = on-failure` for every service that
did not spell it out. No test failed; the restart just never happened. Pick
defaults that make the documented behaviour true, and write the test that would
fail if the default were wrong.

**Restart rate limiting is two independent knobs.** The delay between restarts
and the "too many restarts within an interval" window are not the same
parameter, and the diagnostic (`restarting too quickly; stopping.`) belongs to
the second one.

**PID 1 is a separate code path, not a flag check.** Console takeover, `reboot()`
vs `SIGINT`, `exec /sbin/shutdown`, utmp writes, orphan reaping. Scattering
`if (getpid() == 1)` through the tree makes both modes harder to reason about;
give system mode its own entry point and let it own those decisions.

**Log output is an interface.** Once someone greps `dinitctl status`, the format
is frozen. Decide early, and version it in the control protocol so you can add
fields without breaking parsers.

**Version negotiation in the control socket.** Cheap to add on day one, expensive
to retrofit once clients are deployed. `QUERYVERSION` first, then speak the
lowest common dialect.

**Readiness notification has three semantics, not one.** A pipe that closes
without a byte, a pipe that carries a byte, and a variable holding an fd number
are different contracts. Decide what "daemonised before ready" means before
writing the code, because the failure path differs for each.

**Socket activation passes descriptors, and the descriptor must stay open.** The
`LISTEN_FDS`-style handoff plus `pass-cs-fd` for control sockets is where most
of the subtle bugs live; write the test that checks the fd number the child
actually sees, not the one you think you passed.

## Build and portability

- Meson over hand-written make, the moment there is more than one variant
  (glibc dynamic, musl static, libcap). Conditional objects in make rot fast.
- musl: no `utmpx`, `strerror_r` with the GNU signature, `getpwnam` without NSS,
  and a different allocator — RSS will look like it jumped once and then stay
  flat, which is not a leak.
- C23 is fine to write, but keep a C18 shim so a machine with gcc 11 can still
  build it; you will not always have a modern toolchain.
- Static linking catches the "fd leaked into the child" class of bug, because
  there is no dynamic loader noise in `/proc/PID/fd`.

## Testing

Differential testing beat unit testing by a wide margin. Two binaries, same
input, diff the transcript after normalising pids, timestamps and ANSI escapes.
Almost every real defect in this port was found that way, and almost none were
found by assertions.

When there is no reference implementation to diff against, freeze the
transcripts: run the scenario once, review the output by hand, then treat it as
golden data. The value is in the *diff being boring* — the day it stops being
boring is the day something changed.

And keep a long-run probe from the beginning: 500 start/stop cycles, a few
hundred automatic restarts, sample `/proc/self/fd` and `VmRSS` at both ends.
Leaks in an init are invisible in a 5-second test and fatal in a month.

## What not to build

- Pluggable backends and platform abstraction layers. If it only runs on Linux,
  write Linux. The portable layer in the original is a tax paid for BSD support;
  a new project can skip the tax and pay it back if it ever needs porting.
- Configuration file formats invented for elegance. `key = value`, one directive
  per line, no nesting. It is boring and it is the reason the parser fits in one
  file.
- Threads. A single-threaded loop with no locks deletes an entire bug class
  (deadlock, lock ordering, lost wakeups, memory ordering) and — less obviously —
  it is what makes differential testing possible at all: with two threads the
  transcripts interleave differently on every run and nothing can be diffed.
  An init does a few dozen forks per second at most; parallelism among children
  is an event-loop problem, not a thread-pool problem.
- A plugin system for service types. Five types (process, bgprocess, scripted,
  internal, triggered) cover everything real; a sixth is a sign of a design
  problem, not a feature request.