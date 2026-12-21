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

**It should not be the init of a production machine, virtual or physical.** Use
it in a VM you can throw away, in the initramfs tests it ships with, or on a
machine whose loss costs you nothing. Beyond that, it is your risk.

## Commercial use

The licence permits commercial use, and nothing here restricts it. It does mean
that commercial use carries the same defects with more at stake: if this code is
shipped as part of a product or a paid service and it fails in production, the
consequences are entirely your own. There is no support agreement, no warranty,
and no liability on the part of the author: a defect report will be read with
interest, but there is no obligation to fix it, no response time, and no
on-call. Deploying it commercially without your own testing, your own rollback
plan and your own support capacity is a decision only you are making.

## No warranty

The software is provided "AS IS", without warranty of any kind, express or
implied, including but not limited to the warranties of merchantability, fitness
for a particular purpose and noninfringement. In no event shall the authors or
copyright holders be liable for any claim, damages or other liability, whether in
an action of contract, tort or otherwise, arising from, out of or in connection
with the software or the use or other dealings in the software.

This restates the warranty disclaimer of the 0BSD licence (`LICENSE`), which
governs `src/` and the self-written tests.

## What this disclaimer does not do

It does not change the licensing position. `src/` is 0BSD: use it for anything,
no attribution required. The six unit tests translated from upstream's C++ suite
are the one exception and stay Apache-2.0 with the original notices - see
`NOTICE`. A disclaimer limits liability for defects; it does not decide whose
expression a file is.