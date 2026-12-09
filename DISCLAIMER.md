# Disclaimer

This is a research project. It is not a supported product, and it is not
intended to run on any system you care about.

## No guarantee of behavioural equivalence

This tree is an independent C reimplementation of dinit's behaviour, checked
against the upstream C++ build with dinit's own test suites. That testing is
substantial — 40 differential cases on `dinitctl`, 19 cases booting the binary
as a real PID 1 in QEMU, the upstream `igr` integration suite, six ported unit
test binaries — but it is not exhaustive, and it is not a proof.

Known divergences are listed in `CONVERSION-REPORT.md` (69 items) and summarised
in the README. Further divergence certainly exists in paths nobody has exercised
yet. **Do not assume that anything behaves exactly as upstream dinit does.**

## Not for production

An init system is PID 1. A defect in it does not produce an error message, it
produces a machine that will not boot, services that do not start, or processes
that are never reaped. This code has never been run as the init of a real
installed system, has no security review, and has no maintenance commitment.

**Do not use it as PID 1 on any machine, virtual or physical, that holds data
you want to keep.** If you ignore this, you do so at your own risk.

## Commercial use

The licence permits commercial use, and nothing here restricts it. It does mean
that commercial use carries the same defects with more at stake: if this code is
shipped as part of a product or a paid service and it fails in production, the
consequences are entirely your own. There is no support agreement, no warranty,
no liability on the part of the author, and no obligation to fix anything,
respond to an incident, or accept a bug report. Deploying it commercially
without your own testing, your own rollback plan and your own support capacity
is a decision only you are making.

## No warranty

The software is provided "AS IS", without warranty of any kind, express or
implied, including but not limited to the warranties of merchantability, fitness
for a particular purpose and noninfringement. In no event shall the authors or
copyright holders be liable for any claim, damages or other liability, whether in
an action of contract, tort or otherwise, arising from, out of or in connection
with the software or the use or other dealings in the software.

This restates section 7 and section 8 of the Apache License 2.0 (`LICENSE`),
which govern.

## What this disclaimer does not do

It does not change the licensing position. Attribution to upstream dinit and the
Apache-2.0 licence are requirements, not choices; see `NOTICE`. A disclaimer
limits liability for defects, it does not affect whose expression the code is.