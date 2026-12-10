# State machine flattening tests

`state-machine-tests.sh` drives state/event combinations that ordinary
start/stop sequences never reach, and compares the normalised output of both
implementations.

Current result: **5 passed, 1 failed**.

## The failure is a real difference, not a harness bug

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

Not fixed yet: changing the parse affects four settings at once and every
service description in the tree would need re-checking. Recorded rather than
patched in a hurry.
