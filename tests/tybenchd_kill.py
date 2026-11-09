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
import shutil
import subprocess
import sys
import tempfile
import time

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


def alive(pid):
    try:
        with open("/proc/%d/stat" % pid) as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


def main():
    tmp = tempfile.mkdtemp(prefix="tybenchd-kill-")
    pid = None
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
        with open(pidfile) as f:
            pid = int(f.read())
        if res.returncode == 0:
            print("FAIL: tybenchd succeeded against a daemon that hangs up")
            return 1
        for _ in range(500):
            if not alive(pid):
                print("PASS: the daemon is gone after the failed run")
                return 0
            time.sleep(0.01)
        print("FAIL: the daemon is still running after the failed run")
        return 1
    finally:
        if pid and alive(pid):
            os.kill(pid, 9)
        shutil.rmtree(tmp, ignore_errors=True)


sys.exit(main())
