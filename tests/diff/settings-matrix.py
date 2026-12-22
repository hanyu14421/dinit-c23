#!/usr/bin/env python3
"""Compare dinit-check's verdict on every setting against a reference build.

Why a matrix instead of hand-written cases: the interesting failures are not in the
settings someone thought to test. They are in the ones nobody wrote a case for -- an
empty value, a value the reference accepts and this implementation rejects, a setting
whose name is in the table but whose validation was never wired up.

So: every setting name in all_settings[], crossed with a corpus of hostile-ish values,
both binaries run offline on the same service file, verdict (exit status) and text
compared. Anything that differs must be listed in known-divergences.txt with a reason.

The comparison is two-tier on purpose:

  * exit status must always agree, unless the whitelist entry says otherwise ("both");
  * message text may differ where the whitelist says "text" -- for wording-only
    divergences this keeps the verdict assertion, so a real regression in what is
    accepted cannot hide behind an allow-listed message diff.

Usage:
    settings-matrix.py --reference /path/to/upstream/src/dinit-check \\
                       --candidate /path/to/build/dinit-check

Exit status: 0 all good, 1 unexpected differences, 77 no reference binary (skipped).
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
SETTINGS_H = os.path.join(REPO, "src", "service", "dinit-settings.h")
WHITELIST = os.path.join(HERE, "known-divergences.txt")

# Values chosen to hit each parser's edges: empty, whitespace-only, a name, a name that
# cannot be a service name, a number, a number in a base other than ten, an overflow, a
# boolean, and a multi-word value.
VALUES = [
    "",
    " ",
    "bogus",
    "@bad",
    "p1",
    "-1",
    "0x10",
    "999999999999999999999",
    "  p1  ",
    "yes",
    "true",
    "0",
    "1",
    "077",
    "a b",
]


def encode_value(value):
    """A value rendered for the whitelist file: spaces spelled out, empty marked."""
    if value == "":
        return "<empty>"
    return value.replace("\\", "\\\\").replace(" ", "<space>").replace("\t", "<tab>")


def decode_value(token):
    if token == "<empty>":
        return ""
    return token.replace("<space>", " ").replace("<tab>", "\t").replace("\\\\", "\\")


def setting_names():
    text = open(SETTINGS_H, encoding="utf-8").read()
    names = re.findall(r'#define DINIT_SETTING_[A-Z0-9_]+ +"([^"]+)"', text)
    if not names:
        sys.exit("no setting names found in %s" % SETTINGS_H)
    return names


def load_whitelist(path):
    """Entries: `<scope> <setting> <value> <reason>`; scope is text|verdict|both.

    `value` may be `*` to cover the whole corpus for that setting.
    """
    entries = {}
    if not os.path.exists(path):
        return entries
    with open(path, encoding="utf-8") as f:
        for lineno, raw in enumerate(f, 1):
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            parts = line.split(None, 3)
            if len(parts) < 4:
                sys.exit("%s:%d: expected `<scope> <setting> <value> <reason>`" % (path, lineno))
            scope, setting, value, reason = parts
            if scope not in ("text", "verdict", "both"):
                sys.exit("%s:%d: unknown scope '%s'" % (path, lineno, scope))
            entries[(setting, value)] = (scope, reason)
    return entries


def allowed_specific(entries, setting, value):
    return entries.get((setting, encode_value(value)))


def allowed_any(entries, setting):
    return entries.get((setting, "*"))


def run(binary, service_dir):
    proc = subprocess.run([binary, "--services-dir", service_dir, "p1"],
                          capture_output=True, text=True, timeout=60)
    out = (proc.stdout + proc.stderr).replace(service_dir, "<DIR>")
    lines = sorted(l.strip() for l in out.splitlines() if l.strip())
    return proc.returncode, lines


def service_body(setting, value):
    if setting == "type":
        # `type` decides whether `command` is even valid; keep one line, no noise.
        return "type = %s\ncommand = /bin/true\n" % value
    if setting == "command":
        return "type = process\ncommand = %s\n" % value
    return "type = process\ncommand = /bin/true\n%s = %s\n" % (setting, value)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reference", help="reference dinit-check")
    ap.add_argument("--candidate", help="dinit-check under test")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not args.reference or not os.access(args.reference, os.X_OK):
        print("settings-matrix: no reference dinit-check, skipping")
        return 77
    candidate = args.candidate or os.environ.get("DINIT_CHECK") or shutil.which("dinit-check")
    if not candidate or not os.access(candidate, os.X_OK):
        print("settings-matrix: candidate dinit-check not found")
        return 1

    entries = load_whitelist(WHITELIST)
    names = setting_names()
    workdir = tempfile.mkdtemp(prefix="settings-matrix-")
    service_dir = os.path.join(workdir, "services")
    os.makedirs(service_dir)
    path = os.path.join(service_dir, "p1")

    failures = []
    used = set()
    total = 0

    for setting in names:
        for value in VALUES:
            total += 1
            with open(path, "w", encoding="utf-8") as f:
                f.write(service_body(setting, value))
            ref_rc, ref_out = run(args.reference, service_dir)
            new_rc, new_out = run(candidate, service_dir)

            verdict_differs = ref_rc != new_rc
            text_differs = ref_out != new_out
            if not verdict_differs and not text_differs:
                if args.verbose:
                    print("same   %-22s %r" % (setting, value))
                continue

            entry = allowed_specific(entries, setting, value) or allowed_any(entries, setting)
            if entry is None:
                failures.append((setting, value, ref_rc, new_rc, ref_out, new_out,
                                 "not in known-divergences.txt"))
                continue

            scope, reason = entry
            used.add((setting, encode_value(value)) if (setting, encode_value(value)) in entries
                     else (setting, "*"))
            if verdict_differs and scope == "text":
                failures.append((setting, value, ref_rc, new_rc, ref_out, new_out,
                                 "verdict differs but entry is text-only: " + reason))
            elif text_differs and scope == "verdict":
                failures.append((setting, value, ref_rc, new_rc, ref_out, new_out,
                                 "message differs but entry is verdict-only: " + reason))
            elif args.verbose:
                print("known  %-22s %r  (%s)" % (setting, value, reason))

    shutil.rmtree(workdir, ignore_errors=True)

    for setting, value, ref_rc, new_rc, ref_out, new_out, why in failures:
        print("\nFAIL %s = %r  (%s)" % (setting, value, why))
        print("  reference rc=%d candidate rc=%d" % (ref_rc, new_rc))
        for line in ref_out:
            print("    ref: " + line)
        for line in new_out:
            print("    new: " + line)

    stale = set(entries) - used
    for setting, value in sorted(stale):
        print("\nFAIL whitelist entry '%s' %r matched nothing (fix or remove it)"
              % (setting, value))

    print("\n%d setting/value pairs, %d unexpected differences, %d stale entries"
          % (total, len(failures), len(stale)))
    return 0 if not failures and not stale else 1


if __name__ == "__main__":
    sys.exit(main())
