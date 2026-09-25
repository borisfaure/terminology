#!/usr/bin/env python3
"""Exercise native tymux new-tab hand-offs in a headless Terminology."""

import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


TERMINOLOGY = os.path.abspath(sys.argv[1])
TYMUXD = os.path.join(os.path.dirname(TERMINOLOGY), "tymuxd")
DEFAULT_THEME = os.path.abspath(os.path.join(
    os.path.dirname(TERMINOLOGY), "..", "..", "data", "themes",
    "default.edj"))


def start_terminology(env, command, geometry="80x10"):
    return subprocess.Popen(
        [TERMINOLOGY, "--single", "--no-wizard=true",
         "-t", DEFAULT_THEME, "-g", geometry, "-e", command],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
        start_new_session=True)


def stop_process(process):
    if process.poll() is None:
        try:
            os.killpg(process.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
    try:
        _, stderr = process.communicate(timeout=2)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        _, stderr = process.communicate()
    return stderr


def run_terminology(env, command, timeout=10):
    process = start_terminology(env, command)
    try:
        _, stderr = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired as error:
        stderr = stop_process(process)
        raise RuntimeError(
            "Terminology did not exit within %d seconds\n%s" %
            (timeout, stderr.decode(errors="replace"))) from error
    return process.returncode, stderr


def terminology_env(root, run_dir, name):
    env = dict(os.environ,
               XDG_CONFIG_HOME=os.path.join(root, name + "-config"),
               XDG_RUNTIME_DIR=run_dir,
               ELM_ENGINE="shot:delay=10:file=" +
                          os.path.join(root, name + ".png"),
               SHELL="/bin/sh")
    env.pop("TYMUX_NAME", None)
    return env


def attach_failure_preserves_source(root):
    run_dir = os.path.join(root, "run")
    socket_dir = os.path.join(run_dir, "terminology", "tymux")
    os.makedirs(socket_dir)
    socket_path = os.path.join(socket_dir, "bad.sock")
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.settimeout(5)
    server.bind(socket_path)
    server.listen(1)
    errors = []

    def reject_attach():
        try:
            conn, _ = server.accept()
            conn.recv(1024)
            conn.close()
            server.close()
        except Exception as error:
            errors.append(error)

    thread = threading.Thread(target=reject_attach, daemon=True)
    thread.start()
    env = terminology_env(root, run_dir, "failure")
    command = r"printf '\033}atn;bad\000'; sleep 0.5"
    returncode, stderr = run_terminology(env, command)
    thread.join(timeout=2)
    if thread.is_alive() or errors:
        raise RuntimeError("Terminology did not attempt the expected attach")
    if returncode != 0:
        raise RuntimeError(
            "source terminal did not survive a failed new-tab attach: %d\n%s" %
            (returncode, stderr.decode(errors="replace")))


def wait_for_size(log_path, expected, process, timeout=5):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if os.path.exists(log_path):
            with open(log_path) as log:
                sizes = log.read().splitlines()
            if sizes and (expected is None or expected in sizes):
                return sizes
        if process.poll() is not None:
            raise RuntimeError("process exited while waiting for %s (got %r)" %
                               (expected or "any resize", read_sizes(log_path)))
        time.sleep(0.05)
    raise RuntimeError("timed out waiting for size %s (got %r)" %
                       (expected, read_sizes(log_path)))


def read_sizes(log_path):
    if not os.path.exists(log_path):
        return []
    with open(log_path) as log:
        return log.read().splitlines()


def write_session_shell(path):
    with open(path, "w") as shell:
        shell.write("""#!%s
import fcntl
import os
import signal
import struct
import termios


def log_size(*_args):
    data = fcntl.ioctl(0, termios.TIOCGWINSZ, struct.pack("HHHH", 0, 0, 0, 0))
    rows, cols, _, _ = struct.unpack("HHHH", data)
    with open(os.environ["WINCH_LOG"], "a") as log:
        log.write("%%dx%%d\\n" %% (cols, rows))


signal.signal(signal.SIGWINCH, log_size)
log_size()
while True:
    signal.pause()
""" % sys.executable)
    os.chmod(path, 0o755)


def kill_session_shell(pid, log_path):
    if pid <= 0:
        return
    try:
        with open("/proc/%d/environ" % pid, "rb") as environ:
            entries = environ.read().split(b"\0")
        if ("WINCH_LOG=" + log_path).encode() not in entries:
            return
        os.kill(pid, signal.SIGKILL)
    except (FileNotFoundError, ProcessLookupError):
        pass


def newtab_uses_real_geometry(root):
    run_dir = os.path.join(root, "run")
    os.makedirs(run_dir)
    log_path = os.path.join(root, "sizes")
    shell_path = os.path.join(root, "session-shell")
    write_session_shell(shell_path)
    name = "ui%d" % os.getpid()
    daemon_env = dict(os.environ, XDG_RUNTIME_DIR=run_dir,
                      SHELL=shell_path, WINCH_LOG=log_path)
    daemon = subprocess.Popen([TYMUXD, name], env=daemon_env,
                              stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, start_new_session=True)
    client = None
    terminology = None
    shell_pid = -1
    try:
        socket_path = os.path.join(run_dir, "terminology", "tymux",
                                   name + ".sock")
        deadline = time.monotonic() + 5
        while not os.path.exists(socket_path):
            if daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("tymuxd did not create its socket")
            time.sleep(0.05)
        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        client.connect(socket_path)
        client.send(struct.pack("=IIB", 1, 1, 0))
        message, fds, _, _ = socket.recv_fds(client, 20, 1)
        for fd in fds:
            os.close(fd)
        _, _, shell_pid = struct.unpack("=IIi", message[8:20])
        client.send(struct.pack("=II", 5, 8) + struct.pack("=II", 120, 40))
        wait_for_size(log_path, "120x40", daemon)
        with open(log_path, "w"):
            pass

        env = terminology_env(root, run_dir, "resize")
        env.pop("ELM_ENGINE")
        env["ELM_DISPLAY"] = "buffer"
        command = r"printf '\033}atn;%s\000'; sleep 5" % name
        terminology = start_terminology(env, command, geometry="100x30")
        wait_for_size(log_path, None, terminology)
        time.sleep(0.2)
        sizes = read_sizes(log_path)
        if not sizes or sizes[0] != "100x30":
            raise RuntimeError("unexpected session size transitions: %r" % sizes)
    finally:
        failed = sys.exc_info()[0] is not None
        if terminology is not None:
            stderr = stop_process(terminology)
            if failed:
                print("Terminology stderr:\n%s" %
                      stderr.decode(errors="replace"), file=sys.stderr)
        if client is not None:
            client.close()
        stderr = stop_process(daemon)
        if failed:
            print("tymuxd stderr:\n%s" %
                  stderr.decode(errors="replace"), file=sys.stderr)
        kill_session_shell(shell_pid, log_path)


def switched_in_terminal_survives_session_end(root):
    """A terminal switched into a session via the hand-off escape gets a
    fresh local shell when the session ends (daemon killed), instead of
    closing like a terminal created directly on the session."""
    run_dir = os.path.join(root, "run")
    os.makedirs(run_dir)
    name = "life%d" % os.getpid()
    daemon_env = dict(os.environ, XDG_RUNTIME_DIR=run_dir, SHELL="/bin/sh")
    daemon = subprocess.Popen([TYMUXD, name], env=daemon_env,
                              stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, start_new_session=True)
    terminology = None
    try:
        socket_path = os.path.join(run_dir, "terminology", "tymux",
                                   name + ".sock")
        deadline = time.monotonic() + 5
        while not os.path.exists(socket_path):
            if daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("tymuxd did not create its socket")
            time.sleep(0.05)

        env = terminology_env(root, run_dir, "lifecycle")
        env.pop("ELM_ENGINE")
        env["ELM_DISPLAY"] = "buffer"
        # Switch the current terminal into the session (at; = hijack, same
        # tab), then sleep to keep the original shell alive across the
        # hand-off (it gets SIGHUP'd once the switch completes).
        command = r"printf '\033}at;%s\000'; sleep 30" % name
        terminology = start_terminology(env, command)

        # Wait for the hand-off to complete: the daemon sees the client
        # attach and the original shell is SIGHUP'd.
        time.sleep(2)
        if terminology.poll() is not None:
            stderr = terminology.stderr.read()
            raise RuntimeError(
                "Terminology exited during hand-off (rc=%d)\n%s" %
                (terminology.returncode, stderr.decode(errors="replace")))

        # Kill the daemon: it broadcasts TSRV_MSG_EXIT before quitting, so
        # the client sees end_reason == TERMTYMUX_END_EXITED. A switched-in
        # terminal must replace the session with a fresh shell, not close.
        daemon.terminate()
        daemon.wait(timeout=5)

        time.sleep(2)
        if terminology.poll() is not None:
            stderr = terminology.stderr.read()
            raise RuntimeError(
                "Terminology exited after session end (rc=%d); a "
                "switched-in terminal should stay alive with a fresh "
                "shell\n%s" %
                (terminology.returncode, stderr.decode(errors="replace")))
    finally:
        if terminology is not None:
            stop_process(terminology)
        stop_process(daemon)


def main():
    tests = [attach_failure_preserves_source, newtab_uses_real_geometry,
             switched_in_terminal_survives_session_end]
    failures = 0
    for test in tests:
        root = tempfile.mkdtemp(prefix="terminology-newtab-ui-")
        try:
            test(root)
        except Exception as error:
            failures += 1
            print("FAIL %s: %s" % (test.__name__, error), file=sys.stderr)
        else:
            print("PASS " + test.__name__)
        finally:
            shutil.rmtree(root, ignore_errors=True)
    return failures


if __name__ == "__main__":
    sys.exit(main())
