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
