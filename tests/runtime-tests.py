#!/usr/bin/env python3
"""Runtime tests for the parts of a service description that only show up once dinit is running:
the systemd activation socket, ready-notification, and run-in-cgroup.

The upstream integration suite (ref/dinit-master/src/igr-tests) already covers restart, reload,
chain-to, environments and logging. It does not cover the three things here, which is why they get
their own harness: every one of them is a file descriptor handed to the child process, or a path in
the kernel's cgroup tree, and those are exactly the kind of thing a port gets subtly wrong while the
checker still says "No problems found".

dinit is run as an ordinary user process ("-u", no PID1 duties), the way the upstream suite runs it:

    <bindir>/dinit -u -d sd -p <ctl-socket> -q idle

`idle` is a service that just sleeps, so the daemon stays up while dinitctl drives the real test
service. Each test asserts observable behaviour (states seen by dinitctl, the environment and file
descriptors the child actually got, the socket file's mode, the messages dinitctl prints) and prints
the values it saw, so the same script run against upstream and against the port can be diffed:

    runtime-tests.py --bindir /path/to/upstream/src  > /tmp/up.txt
    runtime-tests.py --bindir /path/to/build/bnew     > /tmp/new.txt
    diff /tmp/up.txt /tmp/new.txt

Usage:
    runtime-tests.py --bindir DIR [--only NAME] [--keep]

Exit status: 0 all tests passed, 1 a test failed.
"""

import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time

PY = sys.executable or "/usr/bin/python3"


class Failure(Exception):
    pass


def run(args, timeout=10, cwd=None):
    """Run a command, return (returncode, stdout+stderr)."""
    p = subprocess.run(args, capture_output=True, text=True, timeout=timeout, cwd=cwd)
    return p.returncode, (p.stdout + p.stderr)


def wait_for(path, timeout=3.0):
    end = time.time() + timeout
    while time.time() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.02)
    return False


class Dinit:
    """A dinit instance running as a normal user process, plus the paths it uses."""

    def __init__(self, bindir, workdir):
        self.bindir = bindir
        self.workdir = workdir
        self.svc_dir = os.path.join(workdir, "sd")
        os.makedirs(self.svc_dir, exist_ok=True)
        self.ctl = os.path.join(workdir, "ctl.sock")
        self.log = os.path.join(workdir, "dinit.log")
        self.proc = None
        self.log_fd = None

    def service(self, name, text):
        with open(os.path.join(self.svc_dir, name), "w") as f:
            f.write(text)

    def script(self, name, text):
        path = os.path.join(self.workdir, name)
        with open(path, "w") as f:
            f.write(text)
        os.chmod(path, 0o755)
        return path

    def start(self):
        # `idle` keeps the daemon alive; the services under test are started through dinitctl.
        self.service("idle", "type = process\ncommand = /bin/sleep 300\nrestart = false\n")
        self.log_fd = open(self.log, "w")
        self.proc = subprocess.Popen(
            # No -q: the daemon logs load failures to stdout, and the log is where the reason for
            # a refused start is visible (dinitctl only prints the generic message). The log is
            # redirected below, so nothing leaks into the transcript.
            [os.path.join(self.bindir, "dinit"), "-u", "-d", "sd", "-p", self.ctl, "idle"],
            cwd=self.workdir, stdout=self.log_fd, stderr=subprocess.STDOUT)
        if not wait_for(self.ctl):
            raise Failure("control socket never appeared; dinit log:\n" + self.log_text())

    def ctl_cmd(self, *args, timeout=15):
        return run([os.path.join(self.bindir, "dinitctl"), "-p", self.ctl] + list(args),
                   timeout=timeout)

    def status(self, name):
        rc, out = self.ctl_cmd("status", name)
        state = ""
        for line in out.splitlines():
            s = line.strip()
            if s.startswith("State:"):
                state = s[len("State:"):].strip()
        return state, out

    def start_service_async(self, name):
        """`dinitctl start` blocks until the start finishes; run it in the background so the
        intermediate (STARTING) state can be observed."""
        return subprocess.Popen(
            [os.path.join(self.bindir, "dinitctl"), "-p", self.ctl, "start", name],
            cwd=self.workdir, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def log_text(self):
        try:
            with open(self.log) as f:
                return f.read()
        except OSError:
            return ""

    def stop_all(self):
        if self.proc is None:
            return
        try:
            self.ctl_cmd("shutdown", timeout=10)
        except Exception:
            pass
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        if self.log_fd is not None:
            self.log_fd.close()
            self.log_fd = None

    def kill(self):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        if self.log_fd is not None:
            self.log_fd.close()
            self.log_fd = None


def expect(cond, what):
    if not cond:
        raise Failure(what)


def expect_state(actual, expected_prefix, where):
    expect(actual.startswith(expected_prefix),
           "%s: state is %r, expected it to start with %r" % (where, actual, expected_prefix))


# --------------------------------------------------------------------------------------------
# Ready notification
# --------------------------------------------------------------------------------------------

READY_WRITER = r'''
import os, sys, time
# pipevar: names the descriptor in the environment; pipefd: fixes the descriptor number. The
# environment form is what the tests below use unless the variable is absent.
fd = int(os.environ["READYFD"]) if "READYFD" in os.environ else int(sys.argv[1])
time.sleep(float(sys.argv[1] if "READYFD" in os.environ else sys.argv[2]))
os.write(fd, b"ready\n")
time.sleep(60)
'''

def test_ready_pipevar(d):
    """pipevar: the variable names the descriptor; the service is not STARTED until it writes."""
    writer = d.script("ready_writer.py", READY_WRITER)
    d.service("rd", "type = process\ncommand = %s %s 0.8\nready-notification = pipevar:READYFD\n"
                    "restart = false\n" % (PY, writer))
    p = d.start_service_async("rd")
    time.sleep(0.3)
    state_early, _ = d.status("rd")
    print("  state at 0.3s:", state_early)
    expect_state(state_early, "STARTING", "before the ready notification")
    p.wait(timeout=15)
    state_late, _ = d.status("rd")
    print("  state after start returned:", state_late)
    expect_state(state_late, "STARTED", "after the ready notification")
    print("  dinitctl start output:", p.stdout.read().strip())
    d.ctl_cmd("stop", "rd")


def test_ready_pipefd(d):
    """pipefd: the descriptor is named directly (dinit moves the pipe to that fd)."""
    writer = d.script("ready_writer.py", READY_WRITER)
    d.service("rdfd", "type = process\ncommand = %s %s 7 0.5\nready-notification = pipefd:7\n"
                      "restart = false\n" % (PY, writer))
    p = d.start_service_async("rdfd")
    time.sleep(0.2)
    state_early, _ = d.status("rdfd")
    print("  state at 0.2s:", state_early)
    expect_state(state_early, "STARTING", "before the ready notification (pipefd)")
    p.wait(timeout=15)
    state_late, _ = d.status("rdfd")
    print("  state after start returned:", state_late)
    expect_state(state_late, "STARTED", "after the ready notification (pipefd)")
    d.ctl_cmd("stop", "rdfd")


def test_ready_never_times_out(d):
    """A start timeout still applies: no notification within start-timeout fails the start."""
    d.service("rt", "type = process\ncommand = /bin/sleep 30\n"
                    "ready-notification = pipevar:READYFD\nrestart = false\nstart-timeout = 1\n")
    p = d.start_service_async("rt")
    out = p.stdout.read()
    rc = p.wait(timeout=20)
    state, _ = d.status("rt")
    print("  dinitctl start rc:", rc)
    print("  dinitctl start output:", " / ".join(out.strip().splitlines()))
    print("  state:", state)
    expect(rc != 0, "starting a service that never reports ready must fail")
    expect("timed out" in out, "the failure did not mention the timeout: %r" % out)
    expect_state(state, "STOPPED", "after the timeout")


def test_ready_exits_first(d):
    """The process exiting before it notifies is reported as such."""
    d.service("rx", "type = process\ncommand = /bin/sh -c exit_3\n"
                    "ready-notification = pipevar:READYFD\nrestart = false\n")
    # `command` above is deliberately not a real command: the service must fail to execute, which
    # is a different message from "terminated before ready". Use a script that really exits 3.
    d.service("rx", "type = process\ncommand = %s\n"
                    "ready-notification = pipevar:READYFD\nrestart = false\n"
                    % d.script("exit3.sh", "#!/bin/sh\nexit 3\n"))
    p = d.start_service_async("rx")
    out = p.stdout.read()
    rc = p.wait(timeout=15)
    state, _ = d.status("rx")
    print("  dinitctl start rc:", rc)
    print("  dinitctl start output:", " / ".join(out.strip().splitlines()))
    print("  state:", state)
    expect(rc != 0, "a service that exits before reporting ready must fail to start")
    expect("before ready" in out, "the failure did not mention ready: %r" % out)
    expect_state(state, "STOPPED", "after exiting before ready")


# --------------------------------------------------------------------------------------------
# systemd activation socket
# --------------------------------------------------------------------------------------------

SOCK_SERVICE = r'''
import os, socket, sys, time
out = sys.argv[1]
info = ["LISTEN_FDS=" + os.environ.get("LISTEN_FDS", "<unset>"),
        "LISTEN_PID=" + os.environ.get("LISTEN_PID", "<unset>"),
        "pid=%d" % os.getpid()]
try:
    st = os.fstat(3)
    info.append("fd3_socket=%s" % (__import__("stat").S_ISSOCK(st.st_mode)))
except OSError as e:
    info.append("fd3=error:%s" % e)
with open(out, "w") as f:
    f.write("\n".join(info) + "\n")
time.sleep(60)
'''

def _socket_test(d, name, perms_line, want_mode):
    sock_path = os.path.join(d.workdir, name + ".sock")
    svc = d.script("sock_svc.py", SOCK_SERVICE)
    out = os.path.join(d.workdir, name + ".info")
    d.service(name, "type = process\ncommand = %s %s %s\nsocket-listen = %s\n%s"
                    "restart = false\n" % (PY, svc, out, sock_path, perms_line))
    p = d.start_service_async(name)
    p.wait(timeout=15)
    state, _ = d.status(name)
    print("  state:", state)
    expect_state(state, "STARTED", "socket service after start")
    expect(os.path.exists(sock_path), "no activation socket at %s" % sock_path)
    mode = os.stat(sock_path).st_mode & 0o777
    print("  socket mode: 0o%o" % mode)
    expect(mode == want_mode, "socket mode is 0o%o, expected 0o%o" % (mode, want_mode))
    if not wait_for(out, 2.0):
        print("  dinit log:\n" + d.log_text())
        raise Failure("the service never recorded what it was given")
    info = open(out).read().strip().splitlines()
    for line in info:
        print("  child:", line)
    fields = dict(x.split("=", 1) for x in info if "=" in x)
    expect(fields.get("LISTEN_FDS") == "1", "LISTEN_FDS is %r" % fields.get("LISTEN_FDS"))
    expect(fields.get("LISTEN_PID") == fields.get("pid"),
           "LISTEN_PID %r is not the child pid %r" % (fields.get("LISTEN_PID"), fields.get("pid")))
    expect(fields.get("fd3_socket") == "True", "fd 3 is not the socket: %r" % fields.get("fd3_socket"))
    # A client can connect while the service runs, and the socket goes away with the service.
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    s.close()
    print("  client connect: ok")
    # The socket file itself stays (upstream leaves it behind too); what must stop working is the
    # listener: a client can no longer connect.
    d.ctl_cmd("stop", name)
    time.sleep(0.3)
    try:
        s2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s2.connect(sock_path)
        s2.close()
        connected = True
    except OSError as exc:
        connected = False
        print("  client connect after stop:", exc.strerror)
    expect(not connected, "the activation socket still accepts connections after stop")


def test_socket_listen_perms(d):
    _socket_test(d, "sockperms", "socket-permissions = 0660\n", 0o660)


def test_socket_listen_default_perms(d):
    _socket_test(d, "sockdef", "", 0o666)


# --------------------------------------------------------------------------------------------
# Stopping: term-signal vs stop-timeout
# --------------------------------------------------------------------------------------------

def test_stop_timeout_kills(d):
    """A process that ignores SIGTERM is killed once stop-timeout expires."""
    marker = os.path.join(d.workdir, "term-seen")
    d.service("slow", "type = process\ncommand = %s\nstop-timeout = 1\nrestart = false\n"
              % d.script("ignore_term.sh",
                         "#!/bin/sh\ntrap 'echo term >> %s' TERM\nwhile true; do sleep 0.1; done\n"
                         % marker))
    p = d.start_service_async("slow")
    p.wait(timeout=15)
    print("  started:", d.status("slow")[0])
    t0 = time.time()
    rc, out = d.ctl_cmd("stop", "slow", timeout=30)
    elapsed = time.time() - t0
    state, _ = d.status("slow")
    print("  stop rc: %d, took %.1fs" % (rc, elapsed))
    print("  stop output:", " / ".join(out.strip().splitlines()))
    print("  state:", state)
    print("  service saw SIGTERM:", os.path.exists(marker))
    expect(os.path.exists(marker), "the service never received the termination signal")
    expect(elapsed >= 0.9, "the stop did not wait for stop-timeout (took %.2fs)" % elapsed)
    expect(elapsed < 5.0, "the stop did not kill the process after stop-timeout (took %.2fs)" % elapsed)
    expect_state(state, "STOPPED", "after stop-timeout")


# --------------------------------------------------------------------------------------------
# Restart policy
# --------------------------------------------------------------------------------------------

def _restart_test(d, name, exit_status, restart_line, want_restarts, limit_line=""):
    counter = os.path.join(d.workdir, name + ".count")
    script = d.script(name + ".sh",
                      "#!/bin/sh\necho x >> %s\nexit %d\n" % (counter, exit_status))
    d.service(name, "type = process\ncommand = %s\n%s%srestart-delay = 0.1\n"
              % (script, restart_line, limit_line))
    p = d.start_service_async(name)
    time.sleep(1.5)
    runs = sum(1 for _ in open(counter)) if os.path.exists(counter) else 0
    state, _ = d.status(name)
    try:
        out = p.stdout.read()
    except Exception:
        out = ""
    print("  service executions:", runs)
    print("  state:", state)
    print("  dinitctl start output:", " / ".join(out.strip().splitlines()))
    expect(runs == want_restarts,
           "the service ran %d times, expected %d (%s)" % (runs, want_restarts, restart_line.strip()))


def test_restart_on_failure_ignores_success(d):
    """restart = on-failure: a clean exit is not restarted."""
    _restart_test(d, "rs0", 0, "restart = on-failure\n", 1)


def test_restart_on_failure_restarts_failure(d):
    """restart = on-failure: a failing exit is restarted, up to restart-limit-count."""
    _restart_test(d, "rs1", 1, "restart = on-failure\n", 3,
                  "restart-limit-count = 2\nrestart-limit-interval = 60\n")


def test_restart_always_restarts_success(d):
    """restart = true: even a clean exit is restarted."""
    _restart_test(d, "rsa", 0, "restart = true\n", 3,
                  "restart-limit-count = 2\nrestart-limit-interval = 60\n")


# --------------------------------------------------------------------------------------------
# Load failures: which of the two reply codes the daemon sends
# --------------------------------------------------------------------------------------------

def test_load_error_classification(d):
    """A description that fails to load is reported with one of two messages, and which one is part
    of the contract: "error in service description" means a setting was rejected while the file was
    read, "error loading service (or dependency of service)" means the failure came from anywhere
    else -- a dependency, a cycle, IO, or a post-parse check. Upstream draws the line by exception
    class (service_description_exc vs service_load_exc), and its finalise() reports through
    service_load_exc, so everything it checks after the last line lands in the second group even
    though the problem is written in the description."""
    p1 = d.script("loadcls-exit0.sh", "#!/bin/sh\nexit 0\n")
    cases = [
        # post-parse checks: upstream service_settings::finalise()
        ("cls-no-command", "type = process\n", "error loading service"),
        ("cls-bg-no-pidfile", "type = bgprocess\ncommand = /bin/true\n", "error loading service"),
        ("cls-bg-ready", "type = bgprocess\ncommand = /bin/true\npid-file = %s/bg.pid\n"
                         "ready-notification = pipevar:RF\n" % d.workdir, "error loading service"),
        ("cls-kill-all-on-process", "type = process\ncommand = /bin/sleep 30\n"
                                    "options = kill-all-on-stop\n", "error loading service"),
        ("cls-consumer-of-internal", "type = internal\nconsumer-of = idle\n", "error loading service"),
        ("cls-consumer-of-scripted", "type = scripted\ncommand = %s\nconsumer-of = idle\n" % p1,
                                     "error loading service"),
        ("cls-consumer-of-triggered", "type = triggered\nconsumer-of = idle\n",
                                     "error loading service"),
        # rejected while reading: a setting the implementation does not know
        ("cls-unknown-setting", "type = process\ncommand = /bin/sleep 30\nbogus-setting = 1\n",
                                "error in service description"),
    ]
    for name, text, expect_text in cases:
        d.service(name, text)
        rc, out = d.ctl_cmd("start", name, timeout=10)
        first = out.strip().splitlines()[0] if out.strip() else ""
        print("  %-26s rc=%d  %s" % (name, rc, first))
        expect(rc != 0, "%s: a service that cannot be loaded must not start" % name)
        expect(expect_text in first,
               "%s: reported %r, expected it to say %r" % (name, first, expect_text))


def test_finalise_first_error_wins(d):
    """Two post-parse problems: only the first is reported, in upstream's order ('command' before
    kill-all-on-stop). The checker reports both; the daemon reports the first."""
    d.service("two-errors", "type = process\noptions = kill-all-on-stop\n")
    before = d.log_text()
    rc, out = d.ctl_cmd("start", "two-errors", timeout=10)
    time.sleep(0.3)
    added = d.log_text()[len(before):]
    print("  dinitctl start rc:", rc)
    print("  dinitctl output:", " / ".join(out.strip().splitlines()))
    print("  daemon log:", " / ".join(l.strip() for l in added.strip().splitlines() if l.strip()))
    expect(rc != 0, "a description with two finalise problems must not load")
    expect("'command' setting not specified." in added,
           "the first reported problem should be the missing command, got: %r" % added)
    expect("kill-all-on-stop" not in added,
           "only the first finalise problem should be reported, got: %r" % added)


# --------------------------------------------------------------------------------------------
# run-in-cgroup
# --------------------------------------------------------------------------------------------

def test_cgroup_missing(d):
    """A cgroup that does not exist: upstream refuses to start the service and says why.

    /sys/fs/cgroup is read-only here, so even the "cgroup exists" case cannot be exercised; what
    this compares is the refusal path and its message."""
    d.service("cg", "type = process\ncommand = /bin/sleep 30\nrestart = false\n"
                    "run-in-cgroup = rt-no-such-cgroup\n")
    p = d.start_service_async("cg")
    out = p.stdout.read()
    rc = p.wait(timeout=15)
    state, _ = d.status("cg")
    print("  dinitctl start rc:", rc)
    print("  dinitctl start output:", " / ".join(out.strip().splitlines()))
    print("  state:", state)
    expect(rc != 0, "a service in a cgroup that cannot be entered must fail to start")
    expect_state(state, "STOPPED", "after the cgroup refusal")


def test_reload_finalise_refused(d):
    """A reload is finalised like a fresh load: a description that would not be accepted as a new
    service is refused, the running record keeps working, and the reason is reported with the
    message alone ("Could not reload service <svc>: <msg>", no file/line), as upstream does."""
    d.service("svc", "type = process\ncommand = /bin/sleep 30\nrestart = false\n")
    rc, out = d.ctl_cmd("start", "svc", timeout=15)
    expect(rc == 0, "could not start the service to reload: %r" % (out,))
    d.service("svc", "type = process\noptions = kill-all-on-stop\n")
    before = d.log_text()
    rc, out = d.ctl_cmd("reload", "svc", timeout=10)
    time.sleep(0.3)
    added = d.log_text()[len(before):]
    print("  dinitctl reload rc:", rc)
    print("  dinitctl output:", " / ".join(out.strip().splitlines()))
    print("  daemon log:", " / ".join(l.strip() for l in added.strip().splitlines() if l.strip()))
    expect(rc != 0, "a reload that removes 'command' from a process service must be refused")
    expect("Could not reload service svc: 'command' setting not specified." in added,
           "the reload failure should be reported as upstream does, got: %r" % added)
    expect("Error in service description" not in added,
           "a reload failure carries no file/line, got: %r" % added)
    state, _ = d.status("svc")
    expect_state(state, "STARTED", "after the refused reload")


def test_cycle_load_chains(d):
    """A dependency cycle is detected while the description is loaded, so the failure is reported
    as a chain: the cyclic name first, then one "could not load dependency." per level above it.
    The port used to walk the finished graph and blame the outermost service, printing one line.
    A "before" link is not a dependency edge, so the pseudo-cycle (a before b, b depends a) still
    starts."""
    proc = "type = process\ncommand = /bin/sleep 30\nrestart = false\n"
    d.service("sa", proc + "depends-on = sa\n")
    d.service("p1", proc + "depends-on = p2\n")
    d.service("p2", proc + "depends-on = p1\n")
    d.service("r1", proc + "depends-on = r2\n")
    d.service("r2", proc + "after = r1\n")

    before = d.log_text()
    for svc in ("sa", "p1", "r1"):
        rc, out = d.ctl_cmd("start", svc, timeout=10)
        expect(rc != 0, "%s must not load: it takes part in a cycle" % svc)
    time.sleep(0.3)
    added = [l.strip() for l in d.log_text()[len(before):].splitlines() if l.strip()]
    print("  daemon log:")
    for line in added:
        print("   ", line)
    wanted = [
        "Could not load service sa: has cyclic dependency.",
        "Could not load service sa: could not load dependency.",
        "Could not load service p1: has cyclic dependency.",
        "Could not load service p2: could not load dependency.",
        "Could not load service p1: could not load dependency.",
        "Could not load service r2: has cyclic dependency.",
        "Could not load service r1: could not load dependency.",
    ]
    for line in wanted:
        expect(any(line in l for l in added), "missing log line: %r (got %r)" % (line, added))

    # The pseudo-cycle: "service before = boot" while boot depends (transitively) on service.
    d.service("boot", "type = internal\ndepends-on = middle\n")
    d.service("middle", "type = internal\ndepends-on = service\n")
    d.service("service", proc + "before = boot\n")
    rc, out = d.ctl_cmd("start", "service", timeout=15)
    print("  pseudo-cycle start rc:", rc)
    state, _ = d.status("service")
    print("  pseudo-cycle state:", state)
    expect(rc == 0, "a 'before' link must not be treated as a dependency cycle: %r" % (out,))


def test_env_file_missing(d):
    """An env-file that cannot be read fails the load, with upstream's wording and path; it is not
    deferred to start time. A readable env-file next to the description still loads."""
    d.service("envmiss", "type = process\ncommand = /bin/sleep 30\nrestart = false\n"
                         "env-file = missing.txt\n")
    d.service("envok", "type = process\ncommand = /bin/sleep 30\nrestart = false\n"
                       "env-file = env.txt\n")
    with open(os.path.join(d.svc_dir, "env.txt"), "w") as f:
        f.write("E1=hello\n")

    before = d.log_text()
    rc, out = d.ctl_cmd("start", "envmiss", timeout=10)
    time.sleep(0.3)
    added = d.log_text()[len(before):]
    print("  dinitctl start rc:", rc)
    print("  daemon log:", " / ".join(l.strip() for l in added.splitlines() if l.strip()))
    expect(rc != 0, "an unreadable env-file must fail the load")
    expect("Could not load service envmiss: could not load environment file: missing.txt: "
           "No such file or directory" in added,
           "the env-file failure should carry upstream's wording and path, got: %r" % added)

    rc, out = d.ctl_cmd("start", "envok", timeout=10)
    state, _ = d.status("envok")
    print("  readable env-file: rc", rc, "state", state)
    expect(rc == 0, "a readable env-file must load: %r" % (out,))
    expect_state(state, "STARTED", "with a readable env-file")


TESTS = [
    ("ready-pipevar", test_ready_pipevar),
    ("ready-pipefd", test_ready_pipefd),
    ("ready-timeout", test_ready_never_times_out),
    ("ready-exits-first", test_ready_exits_first),
    ("socket-listen-perms", test_socket_listen_perms),
    ("socket-listen-default-perms", test_socket_listen_default_perms),
    ("load-error-classification", test_load_error_classification),
    ("finalise-first-error-wins", test_finalise_first_error_wins),
    ("reload-finalise-refused", test_reload_finalise_refused),
    ("cycle-load-chains", test_cycle_load_chains),
    ("env-file-missing", test_env_file_missing),
    ("stop-timeout", test_stop_timeout_kills),
    ("restart-on-failure-ignores-success", test_restart_on_failure_ignores_success),
    ("restart-on-failure-restarts-failure", test_restart_on_failure_restarts_failure),
    ("restart-always-restarts-success", test_restart_always_restarts_success),
    ("cgroup-missing", test_cgroup_missing),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindir", required=True, help="directory holding dinit and dinitctl")
    ap.add_argument("--only", help="run a single test by name")
    ap.add_argument("--keep", action="store_true", help="keep the work directories")
    args = ap.parse_args()

    bindir = os.path.abspath(args.bindir)
    for exe in ("dinit", "dinitctl"):
        if not os.access(os.path.join(bindir, exe), os.X_OK):
            sys.stderr.write("missing %s in %s\n" % (exe, bindir))
            return 2

    passed = failed = 0
    root = tempfile.mkdtemp(prefix="rt-")
    try:
        for name, func in TESTS:
            if args.only and args.only != name:
                continue
            work = os.path.join(root, name)
            os.makedirs(work, exist_ok=True)
            d = Dinit(bindir, work)
            print("%-30s" % name, end="", flush=True)
            try:
                d.start()
                func(d)
                d.stop_all()
                print("PASSED")
                passed += 1
            except Exception as exc:
                d.kill()
                print("FAILED")
                print("  " + str(exc))
                failed += 1
    finally:
        if args.keep:
            print("work directories kept in", root)
        else:
            shutil.rmtree(root, ignore_errors=True)

    print("Passed: %d\nFailed: %d" % (passed, failed))
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
