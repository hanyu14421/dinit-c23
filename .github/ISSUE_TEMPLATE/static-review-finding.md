---
name: Static-review finding
about: A defect found by reading the code, with the commit it was read from
labels: static-review
---

<!--
This repository has 90+ findings, all produced by reading the code rather than by using it.
CLOSED-ITEMS.md lists every conclusion already reached, including the ones that were refused
or turned out to be false positives. Read it first: a repeat costs a full verification round.

The four fields below exist because they are where past findings lost their value.
-->

## Commit read
<!--
`git rev-parse --short HEAD` on the tree you opened, or the SHA shown next to the file.
Findings that quote an older snapshot are the single largest source of duplicate reports:
the code moved, the line numbers did not.
-->

## Location
`file:line`

## What the code does
<!-- The smallest snippet that shows the problem. -->

## Expected / actual

## Minimal reproduction
<!--
Paste-able commands, or "not run" - saying so is fine and is worth more than an implied test.
A finding reproducible in three commands is worth three times one that is not.
-->

## Confidence
- [ ] I followed the whole path, not just the call site
- [ ] I grepped for an existing guard - including the caller and the phase before this one
- [ ] I checked CLOSED-ITEMS.md for the same root cause under another number
- [ ] I ran the reproduction

## Relation to closed findings
<!-- Same root as an earlier issue? Name it. Many findings here are the second half of a
     question already answered (#59 and #91 were both "no check at the call site", and the
     check existed one level up). -->
