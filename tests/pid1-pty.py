#!/usr/bin/env python3
"""Drive a dinit instance (running as PID 1 in a private namespace) through its
boot-failure console menu by typing single characters on a pseudo-terminal.

    pid1-pty.py <namespace-init-script> <keys> [timeout-seconds]

<keys> is a string of characters to type, one per "Choose:" prompt. Each prompt is
answered only once. The merged console output is written to stdout so the caller can
diff two implementations byte for byte.

The child gets the pty slave as stdin, stdout *and* stderr. Using one pty for every
descriptor keeps the terminal state consistent: when stdout is a pipe instead, dinit's
terminal-mode changes race with the reader draining the master side and the run can
stall in tcsetattr. Echo is disabled so typed characters do not pollute the output; the
carriage returns a pty inserts for output newlines are stripped here.
"""
import os
import pty
import select
import subprocess
import sys
import termios
import time

wrapper = sys.argv[1]
keys = sys.argv[2]
timeout = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0

master, slave = pty.openpty()
attrs = termios.tcgetattr(slave)
attrs[3] &= ~termios.ECHO
termios.tcsetattr(slave, termios.TCSANOW, attrs)

proc = subprocess.Popen(["unshare", "-Urpfm", "bash", wrapper],
                        stdin=slave, stdout=slave, stderr=slave,
                        close_fds=True)
os.close(slave)

out = b""
sent = 0
answered = 0
deadline = time.time() + timeout

while True:
    remaining = deadline - time.time()
    if remaining <= 0:
        break
    r, _, _ = select.select([master], [], [], min(0.2, remaining))
    if r:
        try:
            chunk = os.read(master, 4096)
        except OSError:
            chunk = b""
        if not chunk:
            break
        out += chunk
        prompts = out.count(b"(p)ower off? ")
        if prompts > answered and sent < len(keys):
            time.sleep(0.1)
            os.write(master, keys[sent].encode())
            sent += 1
            answered = prompts
    if proc.poll() is not None:
        # Drain whatever is still buffered in the pty, then stop.
        while True:
            r, _, _ = select.select([master], [], [], 0.2)
            if not r:
                break
            try:
                chunk = os.read(master, 4096)
            except OSError:
                chunk = b""
            if not chunk:
                break
            out += chunk
        break

try:
    os.close(master)
except OSError:
    pass

if proc.poll() is None:
    proc.kill()
    try:
        proc.wait(timeout=2)
    except Exception:
        pass

sys.stdout.buffer.write(out.replace(b"\r\n", b"\n"))