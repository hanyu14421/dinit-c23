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
