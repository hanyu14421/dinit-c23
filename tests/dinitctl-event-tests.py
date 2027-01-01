#!/usr/bin/env python3
"""Black-box regression tests for dinitctl's client-side event/status parsing.

Runs the real dinitctl binary against a small scripted control server on a Unix
socket. The daemon side speaks the wire protocol directly so a FAILEDSTART event
carries chosen flag, stop-reason, launch-stage and errno bytes -- combinations that
a live daemon cannot be told to produce on demand, but which catch a status-buffer
offset error immediately (a shifted offset reads the flags byte as stop_reason or
the stage byte as part of errno).

Also covers the diagnostic for protocol-too-old commands, which used to exit 1
without printing anything.

Usage: dinitctl-event-tests.py --candidate /path/to/dinitctl
Exit status: 0 all cases pass, 1 a case failed (details on stdout/stderr).
"""

import argparse
import errno
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading

# Protocol constants from src/control/control-cmds.h and service-constants.h.
CP_CMD_QUERYVERSION = 0
CP_CMD_LOADSERVICE = 2
CP_CMD_STARTSERVICE = 3

CP_RPLY_ACK = 50
CP_RPLY_CPVERSION = 58
CP_RPLY_SERVICERECORD = 59

CP_INFO_SERVICEEVENT = 100
CP_INFO_SERVICEEVENT5 = 101

SS_STOPPED = 0
SS_STARTED = 2
SEVT_FAILEDSTART = 2

SRD_DEPFAILED = 2
SRD_EXECFAILED = 4
SRD_TIMEDOUT = 5

STATUS_BUFFER_SIZE = 14   # 6 + max(sizeof(pid_t), sizeof(int)) on supported ABIs
STATUS_BUFFER5_SIZE = 14  # 6 + 2 * sizeof(int)


def recv_exact(conn, n):
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise EOFError(f"expected {n} bytes, got {len(buf)} before EOF")
        buf += chunk
    return buf


def make_status(stop_reason, flags, stage, value, size):
    st = bytearray(size)
    st[0] = SS_STOPPED
    st[1] = SS_STARTED
    st[2] = flags
    st[3] = stop_reason
    struct.pack_into("=H", st, 4, stage)
    struct.pack_into("=i", st, 6, value)
    return bytes(st)


def make_event(pkt_type, handle, event, status):
    # Layout mirrors control.c: type, length(=total packet size), handle, event, status.
    total = 3 + 4 + len(status)
    return bytes([pkt_type, total]) + struct.pack("=I", handle) + bytes([event]) + status


def run_case(candidate, sock_path, proto_ver, argv_tail, send_events_fn, check_fn):
    """Run one fake-server/client exchange. Returns a list of problems, or [] on pass."""
    ready = threading.Event()
    err_box = []

    def server():
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            srv.bind(sock_path)
            srv.listen(1)
            srv.settimeout(15.0)
            ready.set()
            conn, _ = srv.accept()
        except Exception as exc:
            err_box.append(exc)
            ready.set()
            return
        finally:
            srv.close()

        conn.settimeout(15.0)
        try:
            if send_events_fn is not None:
                # Version negotiation: client asks QUERYVERSION, we answer min=1, max=proto_ver.
                if recv_exact(conn, 1)[0] != CP_CMD_QUERYVERSION:
                    raise AssertionError("expected QUERYVERSION")
                conn.sendall(bytes([CP_RPLY_CPVERSION]) + struct.pack("=HH", 1, proto_ver))

                if recv_exact(conn, 1)[0] != CP_CMD_LOADSERVICE:
                    raise AssertionError("expected LOADSERVICE")
                (namelen,) = struct.unpack("=H", recv_exact(conn, 2))
                if recv_exact(conn, namelen) != b"svc":
                    raise AssertionError("expected service name 'svc'")
                handle = 0x11223344
                conn.sendall(bytes([CP_RPLY_SERVICERECORD, SS_STOPPED])
                             + struct.pack("=I", handle) + bytes([SS_STARTED]))

                if recv_exact(conn, 1)[0] != CP_CMD_STARTSERVICE:
                    raise AssertionError("expected STARTSERVICE")
                recv_exact(conn, 5)  # flags + handle
                conn.sendall(send_events_fn(handle) + bytes([CP_RPLY_ACK]))
                # Half-close write side so wait_service_state sees a clean EOF after events.
                conn.shutdown(socket.SHUT_WR)
                try:
                    conn.recv(64)
                except OSError:
                    pass
            else:
                # Too-old command path: only version negotiation happens before the client
                # rejects the command locally and closes the socket.
                if recv_exact(conn, 1)[0] != CP_CMD_QUERYVERSION:
                    raise AssertionError("expected QUERYVERSION")
                conn.sendall(bytes([CP_RPLY_CPVERSION]) + struct.pack("=HH", 1, 1))
                conn.recv(64)
        except (EOFError, BrokenPipeError, ConnectionResetError):
            pass
        except Exception as exc:
            err_box.append(exc)
        finally:
            try:
                conn.close()
            except OSError:
                pass

    th = threading.Thread(target=server, daemon=True)
    th.start()
    if not ready.wait(5):
        return ["server did not become ready"]

    try:
        proc = subprocess.run([candidate] + argv_tail,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, timeout=20)
    except subprocess.TimeoutExpired:
        return ["dinitctl timed out"]

    th.join(5)
    if th.is_alive():
        return ["server thread stuck after client exit",
                f"rc={proc.returncode} stdout={proc.stdout!r} stderr={proc.stderr!r}"]
    if err_box:
        return [f"server error: {err_box[0]}"]
    return check_fn(proc)


def check_failedstart(expect_substrings):
    def check(proc):
        problems = []
        if proc.returncode != 1:
            problems.append(f"expected exit status 1, got {proc.returncode}")
        for needle in expect_substrings:
            if needle not in proc.stdout:
                problems.append(f"missing {needle!r} in stdout")
        if problems:
            problems.append(f"stdout:\n{proc.stdout}")
            problems.append(f"stderr:\n{proc.stderr}")
        return problems

    return check


def check_too_old(proc):
    problems = []
    if proc.returncode != 1:
        problems.append(f"expected exit status 1, got {proc.returncode}")
    if "daemon too old or protocol error" not in proc.stderr:
        problems.append(f"missing daemon-too-old message in stderr: {proc.stderr!r}")
    return problems


def both_events(reason, flags, stage, val):
    def build(handle):
        st5 = make_status(reason, flags, stage, val, STATUS_BUFFER5_SIZE)
        st1 = make_status(reason, flags, stage, val, STATUS_BUFFER_SIZE)
        return (make_event(CP_INFO_SERVICEEVENT5, handle, SEVT_FAILEDSTART, st5)
                + make_event(CP_INFO_SERVICEEVENT, handle, SEVT_FAILEDSTART, st1))

    return build


def only_v1_event(reason, flags, stage, val):
    def build(handle):
        st1 = make_status(reason, flags, stage, val, STATUS_BUFFER_SIZE)
        return make_event(CP_INFO_SERVICEEVENT, handle, SEVT_FAILEDSTART, st1)

    return build


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--candidate", required=True, help="path to dinitctl binary")
    args = parser.parse_args()

    candidate = os.path.abspath(args.candidate)
    if not os.path.isfile(candidate) or not os.access(candidate, os.X_OK):
        print(f"candidate not executable: {candidate}", file=sys.stderr)
        return 1

    # (name, proto_ver, send_events_fn_or_None, check_fn, client_argv_builder)
    scenarios = [
        # EXECFAILED: flags byte (0x13) is deliberately not a stop reason; stage 2 is a real
        # launch stage ("setting environment variable"), errno is ENOENT.
        ("execfailed-v5-and-v1", 5, both_events(SRD_EXECFAILED, 0x13, 2, errno.ENOENT),
         check_failedstart(["Reason: execution of service process failed:",
                            "Stage: setting environment variable",
                            f"Error: {os.strerror(errno.ENOENT)}",
                            "Service 'svc' failed to start."]),
         lambda s: ["-p", s, "start", "svc"]),

        # DEPFAILED: flags byte 0x01 would be misread as SRD_DEPRESTART by a +2 offset.
        ("depfailed", 5, both_events(SRD_DEPFAILED, 0x01, 0, 0),
         check_failedstart(["Reason: a dependency of the service failed to start. Check dinit log."]),
         lambda s: ["-p", s, "start", "svc"]),

        # Non-v5 SERVICEEVENT packet only: exit_status at base+6 must still be read right and
        # exit_si_code/exit_si_status stay zero. TIMEDOUT avoids depending on si formatting.
        ("timedout-v1-only", 1, only_v1_event(SRD_TIMEDOUT, 0x10, 0, 77),
         check_failedstart(["Reason: start timed out."]),
         lambda s: ["-p", s, "start", "svc"]),

        ("too-old-catlog", 1, None, check_too_old, lambda s: ["-p", s, "catlog", "svc"]),
        ("too-old-trigger", 1, None, check_too_old, lambda s: ["-p", s, "trigger", "svc"]),
        ("too-old-signal", 1, None, check_too_old, lambda s: ["-p", s, "signal", "1", "svc"]),
    ]

    failures = 0
    # Short directory: Unix sun_path is ~108 bytes.
    sock_dir = tempfile.mkdtemp(prefix="dc-ev-", dir="/tmp")
    try:
        for name, ver, send_fn, check_fn, build_argv in scenarios:
            sock_path = os.path.join(sock_dir, f"{name}.sock")
            problems = run_case(candidate, sock_path, ver, build_argv(sock_path), send_fn, check_fn)
            if problems:
                failures += 1
                print(f"FAIL [{name}]:\n  " + "\n  ".join(problems))
            else:
                print(f"PASS [{name}]")
    finally:
        shutil.rmtree(sock_dir, ignore_errors=True)

    print(f"{len(scenarios) - failures}/{len(scenarios)} dinitctl-event cases passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
