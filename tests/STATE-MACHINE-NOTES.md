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
