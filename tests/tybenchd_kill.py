#!/usr/bin/env python3
"""Check that tybenchd ends the daemon it started when a run fails.

Usage: tybenchd_kill.py PATH_TO_TYBENCHD

tybenchd starts the tymuxd found next to it. Here that is a stand-in which
listens on the socket and hangs up on whoever connects, so the attach fails.
The stand-in must be gone once tybenchd has reported the failure. It ends by
itself after 30 s, so a test that did not get to clean up leaves nothing
behind.
"""
import os
import select
import shutil
import signal
import subprocess
import sys
import tempfile

TYBENCHD = os.path.abspath(sys.argv[1])
FAKE_DAEMON = """#!%s
import os, signal, socket, sys
# never outlives the test, whatever happens to it
signal.alarm(30)
path = os.path.join(os.environ["XDG_RUNTIME_DIR"], "terminology", "tymux",
                    sys.argv[1] + ".sock")
srv = socket.socket(socket.AF_UNIX)
srv.bind(path)
srv.listen(8)
with open(os.environ["PIDFILE"], "w") as f:
    f.write(str(os.getpid()))
while True:
    conn, _ = srv.accept()
    conn.recv(64)
    conn.close()
"""


def stand_in_open(pidfile, program):
    """A pidfd of the stand-in, which program is the file of, so that it is
    the one process this test signals. The pid may have been given to
    another process since the stand-in ended: the pidfd pins whichever has
    it once open, whose command line tells them apart. None if there is no
    pidfile, or no stand-in any more."""
    try:
        with open(pidfile) as f:
            pid = int(f.read())
        pidfd = os.pidfd_open(pid)
    except (OSError, ValueError):
        return None
    try:
        # empty for a process that ended and was not reaped yet
        with open("/proc/%d/cmdline" % pid, "rb") as f:
            cmdline = f.read()
    except OSError:
        cmdline = b""
    if cmdline and program.encode() not in cmdline:
        os.close(pidfd)
        return None
    return pidfd


def main():
    tmp = tempfile.mkdtemp(prefix="tybenchd-kill-")
    pidfd = None
    try:
        shutil.copy(TYBENCHD, os.path.join(tmp, "tybenchd"))
        fake = os.path.join(tmp, "tymuxd")
        with open(fake, "w") as f:
            f.write(FAKE_DAEMON % sys.executable)
        os.chmod(fake, 0o755)
        pidfile = os.path.join(tmp, "pid")
        env = dict(os.environ, XDG_RUNTIME_DIR=tmp, PIDFILE=pidfile)
        res = subprocess.run([os.path.join(tmp, "tybenchd"), "-i", "1", "10"],
                             env=env, timeout=60, capture_output=True)
        if not os.path.exists(pidfile):
            print("FAIL: the stand-in daemon never started")
            return 1
        pidfd = stand_in_open(pidfile, fake)
        if res.returncode == 0:
            print("FAIL: tybenchd succeeded against a daemon that hangs up")
            return 1
        # a pidfd is readable once its process has ended; None means it
        # was gone before it could be opened
        if pidfd is None or select.select([pidfd], [], [], 5)[0]:
            print("PASS: the daemon is gone after the failed run")
            return 0
        print("FAIL: the daemon is still running after the failed run")
        return 1
    finally:
        if pidfd is not None:
            try:
                signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.close(pidfd)
        shutil.rmtree(tmp, ignore_errors=True)


sys.exit(main())
