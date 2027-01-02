#!/usr/bin/env python3
"""Compare dinit-check's behaviour against a reference build.

Two phases, because configuration has two kinds of edges:

  1. settings matrix -- every setting name in all_settings[] crossed with a corpus of
     hostile values, one setting per service file. This is where an empty value, a value
     in a base other than ten, or a setting whose validation was never wired up shows up.
  2. scenarios -- whole service files where settings interact: repeated settings, `+=`
     accumulation, ordering links plus dependencies, variables, real dependency
     directories, several errors in one file (so the sequence and the line numbers are
     compared, not just the set of messages). A matrix of single settings cannot see a
     combination that only misbehaves together.

Both phases run the same two binaries on the same input and compare three things
separately: exit status, message content (as a multiset) and message order -- with the
lines kept verbatim, since indentation is part of the diagnostic. A whitelist entry
declares which of those may differ; anything undeclared is a failure, and a dimension an
entry declares but that never differs anywhere is also a failure, so an over-broad entry
cannot sit there hiding a future regression.

Usage:
    settings-matrix.py --reference /path/to/upstream/src/dinit-check \\
                       --candidate /path/to/build/dinit-check [--verbose]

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
# boolean, a multi-word value, a sign, and the exact edges of the numeric range.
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
    "+1",
    "+077",
    "2147483648",
    "-2147483649",
]

# Whole-file scenarios. Each entry is (name, target service, {filename: content},
# {extra file under a subdirectory: content}). `deps.d/` entries exercise the directory
# settings against a directory that exists.
SCENARIOS = [
    # Ordering link and real dependency naming the same service.
    ("dep+after", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on = p2\nafter = p2\n",
      "p2": "type = process\ncommand = /bin/true\n"}, {}),

    # The same dependency named twice: one edge or two?
    ("dup-dep", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on = p2\ndepends-on = p2\n",
      "p2": "type = process\ncommand = /bin/true\n"}, {}),

    # Ordering links in both directions: a cycle that is not a dependency cycle.
    ("after-cycle", "p1",
     {"p1": "type = process\ncommand = /bin/true\nafter = p2\n",
      "p2": "type = process\ncommand = /bin/true\nafter = p1\n"}, {}),

    # Four errors in one file: the sequence and the line numbers matter here, which is
    # exactly what a sorted comparison cannot see.
    ("multi-error", "p1",
     {"p1": "type = bogus\nbogus-setting = 1\ncommand =\nstop-timeout = abc\n"}, {}),

    # Repeated scalar setting: last one wins, no diagnostic.
    ("repeat-scalar", "p1",
     {"p1": "type = process\ncommand = /bin/true\ncommand = /bin/false\n"}, {}),

    # `+=` accumulation on the settings that support it.
    ("plus-command", "p1",
     {"p1": "type = scripted\ncommand = /bin/echo a\ncommand += b\n"}, {}),
    ("plus-command-json", "p1",
     {"p1": "type = scripted\ncommand = /bin/echo 'a  b'\ncommand += c\n"}, {}),

    # `+=` on a setting that does not accumulate.
    ("plus-invalid", "p1",
     {"p1": "type = process\ncommand = /bin/true\npid-file += /tmp/x\n"}, {}),

    # Variable substitution, defined and undefined, including inside a name.
    ("var-ok", "p1",
     {"p1": "type = process\ncommand = ${BIN}/true\n"}, {}),
    ("var-undefined", "p1",
     {"p1": "type = process\ncommand = ${NOPE}/true\n"}, {}),
    ("var-in-name", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on = ${DEPNAME}\n"}, {}),
    ("var-lone-dollar", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on = $\n"}, {}),

    # Settings-level diagnostics that upstream carries the setting name *in a field of their
    # own*: rendered as `... for 'p1': setting '<name>' (file ..., line N): <msg>`. Gluing the
    # name onto the message (the old shape) sorted the same but did not read the same, so the
    # per-line text is what this case locks.
    ("setting-error-shape", "p1",
     {"p1": "type = process\ncommand = /bin/true\nlog-type = bogus\nrestart = bogus\n"
            "smooth-recovery = bogus\nterm-signal = 999\nload-options = bogus\n"
            "ready-notification = bogus\nioprio = 99\noptions = bogus\n"}, {}),

    # Substitution errors carry *no* position upstream (shape 3) and the include pseudo-setting
    # has an empty name, so the two lines differ only in that field.
    ("subst-error-shape", "p1",
     {"p1": "type = process\ncommand = /bin/true\nenv-file = $\n",
      "p2": "type = process\ncommand = /bin/true\n@include $\n"}, {}),

    # The same dependency-directory setting twice. Upstream resolves each occurrence while the
    # line is read, so both directories contribute; storing one path per setting meant the second
    # silently replaced the first, and the dependencies in "base.d" were never seen (issue #183).
    ("depdir-repeat", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on.d = base.d\n"
            "depends-on.d = local.d\n",
      "base.d/p2": "type = process\ncommand = /bin/true\n",
      "local.d/p3": "type = process\ncommand = /bin/true\n", "deps.d/p2": ""}, {}),

    # A dependency directory named between two inline dependencies: the directory's entries must be
    # listed at the position of the .d setting, not after every inline name (#183 follow-up). The
    # order of the "Checking service:" lines is what this compares.
    ("depdir-inline-order", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on.d = d1\ndepends-on = mid\n"
            "depends-on.d = d2\n",
      "d1/alpha": "type = process\ncommand = /bin/true\n",
      "d2/beta": "type = process\ncommand = /bin/true\n",
      "mid": "type = process\ncommand = /bin/true\n"}, {}),

    # The two dependency kinds interleaved. The loader keeps them in separate lists but upstream
    # appends both to one preliminary list as it reads the file, so the checked order (and the
    # order the record's dependency list comes out in) is the file's, not "all depends-on, then
    # all waits-for".
    ("dep-order-cross-kind", "p1",
     {"p1": "type = internal\nwaits-for = ocw1\ndepends-on = ocd1\nwaits-for = ocw2\n"
            "depends-on = ocd2\n",
      "ocw1": "type = internal\n",
      "ocd1": "type = internal\n",
      "ocw2": "type = internal\n",
      "ocd2": "type = internal\n"}, {}),

    # Same rule for a dependency directory: its entries sit where the setting stood, including
    # relative to the other kind's inline names (the directory only names them; the descriptions
    # are resolved against the service directory).
    ("depdir-cross-kind-order", "p1",
     {"p1": "type = internal\nwaits-for = odw1\ndepends-on.d = odw.d\nwaits-for = odw2\n",
      "odw1": "type = internal\n",
      "odw2": "type = internal\n",
      "odwd": "type = internal\n",
      "odw.d/odwd": "type = internal\n"}, {}),

    # An env-file that cannot be read, with problems after it. Upstream reads the env-file in
    # finalise(), after the whole description, so the file's own diagnostics are still reported (in
    # order) and the env-file failure comes last. Reporting the failure and abandoning the real
    # parse pass, as the port did, made a mistyped env-file hide every problem below that line.
    ("envfile-missing-later-errors", "p1",
     {"p1": "type = process\ncommand = /bin/true\nenv-file = /nonexistent-xyz/env\n"
            "stop-timeout = abc\nbogus-name = 1\n"}, {}),

    # A value below a broken env-file is still substituted (upstream carries on with the rest of
    # finalise after recording the failure), from the environment that exists - the env-file's own
    # variables are not there, so ${FROM_ENV_FILE} expands to nothing and the working directory
    # cannot be opened. Only the position of dinit-check's own "may differ" warning differs here
    # (see known-divergences.txt): the port substitutes while reading the line, upstream later.
    ("envfile-missing-var-subst", "p1",
     {"p1": "type = process\ncommand = /bin/true\nenv-file = /nonexistent-xyz/env\n"
            "working-dir = ${FROM_ENV_FILE}/x\n"}, {}),

    # 'consumer-of' is only meaningful for a service that produces output. Upstream checks the
    # type in finalise() and refuses the description; accepting it and quietly dropping the link
    # left an internal service "consuming" another's log with nothing behind it.
    ("consumer-of-non-proc-type", "p1",
     {"p1": "type = internal\nconsumer-of = p2\n",
      "p2": "type = internal\n"}, {}),

    # Two finalise() failures at once: only the first is reported, and the order is upstream's
    # ('command' before kill-all-on-stop), not the order the port happened to check them in.
    ("finalise-first-error-order", "p1",
     {"p1": "type = process\noptions = kill-all-on-stop\n"}, {}),

    # A '$' in a setting the reference implementation does not substitute. Only six settings are
    # resolved (the five paths it opens or chdir's to, plus command and stop-command); everywhere
    # else the character is ordinary text. Resolving all of them turned each of these into a
    # substitution error and hid the real diagnostic.
    ("dollar-in-non-subst", "p1",
     {"p1": "type = process\ncommand = /bin/true\nterm-signal = $\n"
            "restart-limit-count = $(nproc)\nrlimit-nofile = $HOME/x\nnice = ${X:-y}\n"
            "options = $x\nstart-timeout = 5$\n"}, {}),

    # A command that expands to nothing. Upstream's finalise checks command.empty() on a value it
    # never substituted in this case -- `${X+}` with X unset leaves an empty token that survives the
    # emptiness test -- so it accepts a command that cannot be executed; the service then fails at
    # start with exec("") and ENOENT. Rejecting it at load time is the deliberate difference.
    ("command-subst-empty", "p1",
     {"p1": "type = scripted\ncommand = ${X+}\n"}, {}),

    # A dependency directory that exists, one that is empty, one that is missing.
    ("depdir-real", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on.d = deps.d\n",
      "p2": "type = process\ncommand = /bin/true\n",
      "deps.d/p2": ""}, {}),
    ("depdir-missing", "p1",
     {"p1": "type = process\ncommand = /bin/true\nwaits-for.d = nope.d\n"}, {}),

    # Missing dependency, with and without a chain-to target that does not exist.
    ("missing-dep", "p1",
     {"p1": "type = process\ncommand = /bin/true\ndepends-on = nosuch\n"}, {}),
    ("chain-missing", "p1",
     {"p1": "type = triggered\nchain-to = nosuch\n"}, {}),

    # Type-specific finalise errors.
    ("bgprocess-no-pidfile", "p1",
     {"p1": "type = bgprocess\ncommand = /bin/true\n"}, {}),
    ("scripted-no-command", "p1",
     {"p1": "type = scripted\n"}, {}),
    # Upstream rejects kill-all-on-stop outside scripted/internal services. The port had no
    # finalise() at all, so it silently ignored the setting on a process service.
    ("kill-all-on-stop-process", "p1",
     {"p1": "type = process\ncommand = /bin/sleep 5\noptions = kill-all-on-stop\n"}, {}),
    ("kill-all-on-stop-scripted", "p1",
     {"p1": "type = scripted\ncommand = /bin/true\noptions = kill-all-on-stop\n"}, {}),
    ("internal-with-command", "p1",
     {"p1": "type = internal\ncommand = /bin/true\n"}, {}),

    # Logging combinations that produce lint.
    ("logfile-with-buffer", "p1",
     {"p1": "type = process\ncommand = /bin/true\nlog-type = buffer\nlogfile = /tmp/x\n"}, {}),
    ("logtype-file-no-path", "p1",
     {"p1": "type = process\ncommand = /bin/true\nlog-type = file\n"}, {}),

    # Line-level syntax: CRLF, no trailing newline, a comment, leading whitespace.
    ("crlf", "p1",
     {"p1": "type = process\r\ncommand = /bin/true\r\n"}, {}),
    ("no-final-newline", "p1",
     {"p1": "type = process\ncommand = /bin/true"}, {}),
    ("comments-and-blanks", "p1",
     {"p1": "# a comment\n\n   \ntype = process   \ncommand = /bin/true # trailing\n"}, {}),
    ("leading-space-setting", "p1",
     {"p1": " type = process\ncommand = /bin/true\n"}, {}),

    # Empty file, and a file that is only a type.
    ("empty", "p1", {"p1": ""}, {}),
    ("only-type", "p1", {"p1": "type = process\n"}, {}),
]


# --------------------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------------------

def encode_value(value):
    """A value rendered for the whitelist file: spaces spelled out, empty marked."""
    if value == "":
        return "<empty>"
    return value.replace("\\", "\\\\").replace(" ", "<space>").replace("\t", "<tab>")


def setting_names():
    text = open(SETTINGS_H, encoding="utf-8").read()
    names = re.findall(r'#define DINIT_SETTING_[A-Z0-9_]+ +"([^"]+)"', text)
    if not names:
        sys.exit("no setting names found in %s" % SETTINGS_H)
    return names


def scope_dims(scope):
    return {
        "text": {"content", "order"},
        "verdict": {"verdict"},
        "order": {"order"},
        "both": {"verdict", "content", "order"},
    }[scope]


def load_whitelist(path):
    """Entries: `<scope> <setting> <value> <reason>`.

    `setting` is a setting name, or `scenario.<name>` for a whole-file scenario;
    `value` may be `*` to cover every value of that key.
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
            if scope not in ("text", "verdict", "order", "both"):
                sys.exit("%s:%d: unknown scope '%s'" % (path, lineno, scope))
            entries[(setting, value)] = (scope, reason)
    return entries


def run(binary, service_dir, target):
    # stderr is folded into stdout so that the captured sequence is the sequence the
    # program actually produced; capturing them separately and concatenating invents an
    # order that neither binary wrote.
    proc = subprocess.run([binary, "--services-dir", service_dir, target],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=60)
    out = proc.stdout.replace(service_dir, "<DIR>")
    # Only truly empty lines are dropped: trailing whitespace and indentation are part of
    # the diagnostic (the dependency-cycle block is indented), and stripping every line
    # would make a change in either invisible to the comparison.
    lines = [l for l in out.splitlines() if l.strip()]
    return proc.returncode, lines


def difference_dims(ref_rc, ref_lines, new_rc, new_lines):
    """Which dimensions differ. Empty set means the two runs agree.

    Content and order are checked separately on purpose: sorting alone would hide that a
    file with several errors reports them in a different sequence.
    """
    dims = set()
    if ref_rc != new_rc:
        dims.add("verdict")
    if sorted(ref_lines) != sorted(new_lines):
        dims.add("content")
        dims.add("order")
    elif ref_lines != new_lines:
        dims.add("order")
    return dims


def service_body(setting, value):
    if setting == "type":
        # `type` decides whether `command` is even valid; keep one line, no noise.
        return "type = %s\ncommand = /bin/true\n" % value
    if setting == "command":
        return "type = process\ncommand = %s\n" % value
    return "type = process\ncommand = /bin/true\n%s = %s\n" % (setting, value)


# --------------------------------------------------------------------------------------
# Driver
# --------------------------------------------------------------------------------------

class Checker:
    def __init__(self, reference, candidate, entries, verbose):
        self.reference = reference
        self.candidate = candidate
        self.entries = entries
        self.verbose = verbose
        self.failures = []
        self.used = set()
        self.observed = {}
        self.total = 0

    def case(self, key_setting, key_value, service_dir, target, label):
        self.total += 1
        ref_rc, ref_out = run(self.reference, service_dir, target)
        new_rc, new_out = run(self.candidate, service_dir, target)

        dims = difference_dims(ref_rc, ref_out, new_rc, new_out)
        if not dims:
            if self.verbose:
                print("same   %-28s %s" % (label, key_value or "<scenario>"))
            return

        specific = (key_setting, encode_value(key_value))
        key = specific if specific in self.entries else (key_setting, "*")
        entry = self.entries.get(key)
        if entry is None:
            self.failures.append((label, key_value, ref_rc, new_rc, ref_out, new_out,
                                  "%s difference not in known-divergences.txt"
                                  % "+".join(sorted(dims))))
            return

        scope, reason = entry
        self.used.add(key)
        self.observed.setdefault(key, set()).update(dims)
        declared = scope_dims(scope)
        unexpected = dims - declared
        if unexpected:
            # Declaring "text" must not excuse a change in what is accepted, and declaring
            # "both" must not excuse a message-only difference.
            self.failures.append((label, key_value, ref_rc, new_rc, ref_out, new_out,
                                  "observed %s difference but entry allows only %s: %s"
                                  % ("+".join(sorted(dims)), "+".join(sorted(declared)), reason)))
        elif self.verbose:
            print("known  %-28s %s  %s (%s)"
                  % (label, key_value or "<scenario>", "+".join(sorted(dims)), reason))

    def report(self):
        for label, value, ref_rc, new_rc, ref_out, new_out, why in self.failures:
            print("\nFAIL %s = %r  (%s)" % (label, value, why))
            print("  reference rc=%d candidate rc=%d" % (ref_rc, new_rc))
            for line in ref_out:
                print("    ref: " + line)
            for line in new_out:
                print("    new: " + line)

        # A partial run (`--only scenarios`) cannot see the entries of the phase it did not
        # run, and reporting those as stale would train the reader to ignore the check.
        def phase_of(key):
            return "scenarios" if str(key[0]).startswith("scenario.") else "settings"

        ran = getattr(self, "phases_run", set())

        stale = {k for k in set(self.entries) - self.used if not ran or phase_of(k) in ran}
        for key in sorted(stale):
            print("\nFAIL whitelist entry '%s' %r matched nothing (fix or remove it)" % key)
            self.failures.append(key + ("stale entry",))

        # An entry that allows a dimension nothing ever exercised is not a fact about this
        # code, it is an assumption: "both" on a setting where only the message differs
        # today would keep hiding a future verdict regression.
        for key in sorted(self.used):
            scope, reason = self.entries[key]
            never = scope_dims(scope) - self.observed.get(key, set())
            if never:
                print("\nFAIL whitelist entry '%s' %r declares %s but that never differed (%s)"
                      % (key[0], key[1], "+".join(sorted(never)), reason))
                self.failures.append(key + ("over-broad entry",))

        print("\n%d cases, %d unexpected differences, %d unused entries"
              % (self.total, len(self.failures), len(stale)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--reference", help="reference dinit-check")
    ap.add_argument("--candidate", help="dinit-check under test")
    ap.add_argument("--only", help="run one phase: settings or scenarios")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not args.reference or not os.access(args.reference, os.X_OK):
        print("settings-matrix: no reference dinit-check, skipping")
        return 77
    candidate = args.candidate or os.environ.get("DINIT_CHECK") or shutil.which("dinit-check")
    if not candidate or not os.access(candidate, os.X_OK):
        print("settings-matrix: candidate dinit-check not found")
        return 1

    checker = Checker(args.reference, candidate, load_whitelist(WHITELIST), args.verbose)
    checker.phases_run = {"settings", "scenarios"} if args.only is None else {args.only}
    workdir = tempfile.mkdtemp(prefix="settings-matrix-")
    service_dir = os.path.join(workdir, "services")
    os.makedirs(service_dir)
    path = os.path.join(service_dir, "p1")

    try:
        if args.only in (None, "settings"):
            for setting in setting_names():
                for value in VALUES:
                    with open(path, "w", encoding="utf-8") as f:
                        f.write(service_body(setting, value))
                    checker.case(setting, value, service_dir, "p1", setting)

        if args.only in (None, "scenarios"):
            for name, target, files, extra in SCENARIOS:
                shutil.rmtree(service_dir, ignore_errors=True)
                os.makedirs(service_dir)
                for relpath, content in list(files.items()) + list(extra.items()):
                    full = os.path.join(service_dir, relpath)
                    os.makedirs(os.path.dirname(full) or service_dir, exist_ok=True)
                    with open(full, "w", encoding="utf-8") as f:
                        f.write(content)
                checker.case("scenario." + name, "", service_dir, target, "scenario." + name)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    checker.report()
    return 0 if not checker.failures else 1


if __name__ == "__main__":
    sys.exit(main())
