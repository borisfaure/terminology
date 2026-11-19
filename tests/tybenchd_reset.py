#!/usr/bin/env python3
"""Check that tybenchd survives a daemon that resets the connection.

Usage: tybenchd_reset.py PATH_TO_TYBENCHD

tybenchd starts the tymuxd found next to it. Here that is a stand-in which
answers the attach, then closes the socket without reading the command:
closing with unread data resets the connection, so tybenchd's read fails
instead of seeing an end of file. tybenchd must report the failure without
ecore complaining about its fd handler. The stand-in notes the type of the
message that follows the attach: the test checks it was the input, so that
a stand-in the client no longer understands cannot make the test pass
without ever reaching the fd handler. The stand-in ends by itself after
30 s.
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile

TYBENCHD = os.path.abspath(sys.argv[1])
TSRV_MSG_INPUT = 4
FAKE_DAEMON = """#!%s
import os, select, signal, socket, struct, sys, time
# never outlives the test, whatever happens to it
signal.alarm(30)
path = os.path.join(os.environ["XDG_RUNTIME_DIR"], "terminology", "tymux",
                    sys.argv[1] + ".sock")
srv = socket.socket(socket.AF_UNIX)
srv.bind(path)
srv.listen(8)
with open(os.environ["PIDFILE"], "w") as f:
    f.write(str(os.getpid()))
TSRV_MSG_ATTACHED = 2
attached = struct.pack("=IIiII", 80, 24, -1, 0, 0)
while True:
    conn, _ = srv.accept()
    # tybenchd checks whether a daemon runs before it attaches
    if not conn.recv(64):
        conn.close()
        continue
    shm = os.memfd_create("screen")
    socket.send_fds(conn, [struct.pack("=II", TSRV_MSG_ATTACHED,
                                       len(attached)) + attached], [shm])
    os.close(shm)
    # wait for the command, note what it is, and leave it unread
    select.select([conn], [], [], 5)
    header = conn.recv(8, socket.MSG_PEEK)
    with open(os.environ["COMMANDFILE"], "w") as f:
        f.write(str(struct.unpack("=II", header)[0]) if len(header) == 8
                else "none")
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
    tmp = tempfile.mkdtemp(prefix="tybenchd-reset-")
    pidfd = None
    try:
        shutil.copy(TYBENCHD, os.path.join(tmp, "tybenchd"))
        fake = os.path.join(tmp, "tymuxd")
        with open(fake, "w") as f:
            f.write(FAKE_DAEMON % sys.executable)
        os.chmod(fake, 0o755)
        pidfile = os.path.join(tmp, "pid")
        commandfile = os.path.join(tmp, "command")
        env = dict(os.environ, XDG_RUNTIME_DIR=tmp, PIDFILE=pidfile,
                   COMMANDFILE=commandfile)
        res = subprocess.run([os.path.join(tmp, "tybenchd"), "-i", "1", "10"],
                             env=env, timeout=60, capture_output=True,
                             text=True)
        pidfd = stand_in_open(pidfile, fake)
        if res.returncode == 0:
            print("FAIL: tybenchd succeeded against a daemon that resets")
            return 1
        try:
            with open(commandfile) as f:
                command = f.read()
        except OSError:
            command = "none"
        if command != str(TSRV_MSG_INPUT):
            print("FAIL: tybenchd did not send its input after the attach "
                  "(message %s):\n%s" % (command, res.stderr))
            return 1
        if res.returncode < 0:
            print("FAIL: tybenchd died of signal %d:\n%s"
                  % (-res.returncode, res.stderr))
            return 1
        if "Magic" in res.stderr or "ERROR: AddressSanitizer" in res.stderr:
            print("FAIL: tybenchd misused its fd handler:\n" + res.stderr)
            return 1
        print("PASS: tybenchd reported the reset and nothing else")
        return 0
    finally:
        if pidfd is not None:
            try:
                signal.pidfd_send_signal(pidfd, signal.SIGKILL)
            except ProcessLookupError:
                pass
            os.close(pidfd)
        shutil.rmtree(tmp, ignore_errors=True)


sys.exit(main())
