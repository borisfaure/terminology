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


def start_terminology(env, command=None, geometry="80x10", extra_args=()):
    argv = [TERMINOLOGY, "--single", "--no-wizard=true",
            "-t", DEFAULT_THEME, "-g", geometry]
    if command is not None:
        argv += ["-e", command]
    argv += extra_args
    return subprocess.Popen(
        argv, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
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
                               (expected or "any resize", read_log(log_path)))
        time.sleep(0.05)
    raise RuntimeError("timed out waiting for size %s (got %r)" %
                       (expected, read_log(log_path)))


def read_log(log_path):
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


def write_logging_shell(path):
    """A SHELL stand-in that logs each invocation (argument count and
    cwd) before exec'ing the real shell, so a test can tell a command
    shell (-c cmd) from a fresh interactive one and see where it
    started."""
    with open(path, "w") as shell:
        shell.write("""#!/bin/sh
echo "$# $(pwd)" >> "$SHELL_LOG"
if [ "$1" = "-c" ]; then
   exec /bin/sh "$@"
fi
exec /bin/sh
""")
    os.chmod(path, 0o755)


def wait_for_shell(log_path, arg_count, process, timeout=5):
    """Wait for the logging shell to be invoked with arg_count arguments
    and return the cwd it started in."""
    deadline = time.monotonic() + timeout
    prefix = "%d " % arg_count
    while time.monotonic() < deadline:
        for line in read_log(log_path):
            if line.startswith(prefix):
                return line[len(prefix):]
        if process.poll() is not None:
            raise RuntimeError(
                "process exited while waiting for a %d-argument shell "
                "(got %r)" % (arg_count, read_log(log_path)))
        time.sleep(0.05)
    raise RuntimeError(
        "timed out waiting for a %d-argument shell (got %r)" %
        (arg_count, read_log(log_path)))


def write_pid_shell(path, pid_path):
    """A session shell that records its pid before exec'ing /bin/sh, so
    a test can clean it up after SIGKILLing its daemon."""
    with open(path, "w") as shell:
        shell.write("#!/bin/sh\necho $$ > '%s'\nexec /bin/sh\n" % pid_path)
    os.chmod(path, 0o755)


def kill_pid_file(pid_path):
    try:
        with open(pid_path) as pid_file:
            os.kill(int(pid_file.read().strip()), signal.SIGKILL)
    except (FileNotFoundError, ValueError, ProcessLookupError):
        pass


def start_daemon(root, name, shell):
    """Start tymuxd for name (session shell: shell) in root/run and wait
    for its socket to appear. Returns (daemon, run_dir)."""
    run_dir = os.path.join(root, "run")
    os.makedirs(run_dir)
    daemon = subprocess.Popen(
        [TYMUXD, name],
        env=dict(os.environ, XDG_RUNTIME_DIR=run_dir, SHELL=shell),
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
        start_new_session=True)
    socket_path = os.path.join(run_dir, "terminology", "tymux",
                               name + ".sock")
    deadline = time.monotonic() + 5
    while not os.path.exists(socket_path):
        if daemon.poll() is not None or time.monotonic() > deadline:
            stop_process(daemon)
            raise RuntimeError("tymuxd did not create its socket")
        time.sleep(0.05)
    return daemon, run_dir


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
        sizes = read_log(log_path)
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
    fresh local shell when the session ends (daemon killed), started in
    the directory the replaced shell was in at the hand-off, instead of
    closing like a terminal created directly on the session."""
    name = "life%d" % os.getpid()
    work_dir = os.path.join(root, "work")
    os.makedirs(work_dir)
    log_path = os.path.join(root, "shells")
    shell_path = os.path.join(root, "logging-shell")
    write_logging_shell(shell_path)
    daemon, run_dir = start_daemon(root, name, "/bin/sh")
    terminology = None
    try:
        env = terminology_env(root, run_dir, "lifecycle")
        env.pop("ELM_ENGINE")
        env["ELM_DISPLAY"] = "buffer"
        env["SHELL"] = shell_path
        env["SHELL_LOG"] = log_path
        # Switch the current terminal into the session (at; = hijack, same
        # tab) from work_dir, then sleep to keep the original shell alive
        # across the hand-off (it gets SIGHUP'd once the switch completes).
        command = r"cd %s; printf '\033}at;%s\000'; sleep 30" % (
            work_dir, name)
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

        # The fresh shell is spawned with no -c, in the directory the
        # replaced shell was in when the hand-off happened.
        cwd = wait_for_shell(log_path, 0, terminology)
        if cwd != work_dir:
            raise RuntimeError(
                "the fresh shell started in %r, expected the hand-off "
                "directory %r" % (cwd, work_dir))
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


def direct_attach_closes_when_session_ends(root):
    """A terminal opened directly on a session (--tymux) has no local
    shell to return to: when the session ends (the daemon is killed and
    its EXIT notice arrives) the terminal closes like any other whose
    shell exited, instead of being replaced with a fresh shell."""
    name = "end%d" % os.getpid()
    log_path = os.path.join(root, "shells")
    shell_path = os.path.join(root, "logging-shell")
    pid_shell_path = os.path.join(root, "session-shell")
    pid_path = os.path.join(root, "session-shell.pid")
    write_logging_shell(shell_path)
    write_pid_shell(pid_shell_path, pid_path)
    daemon, run_dir = start_daemon(root, name, pid_shell_path)
    terminology = None
    try:
        env = terminology_env(root, run_dir, "direct-end")
        env.pop("ELM_ENGINE")
        env["ELM_DISPLAY"] = "buffer"
        env["SHELL"] = shell_path
        env["SHELL_LOG"] = log_path
        terminology = start_terminology(env, None,
                                        extra_args=["--tymux=" + name])
        time.sleep(2)
        if terminology.poll() is not None:
            stderr = terminology.stderr.read()
            raise RuntimeError(
                "Terminology exited while attaching (rc=%d)\n%s" %
                (terminology.returncode, stderr.decode(errors="replace")))

        # Kill the daemon: it broadcasts TSRV_MSG_EXIT before quitting,
        # so the client sees end_reason == TERMTYMUX_END_EXITED.
        daemon.terminate()
        daemon.wait(timeout=5)
        deadline = time.monotonic() + 5
        while terminology.poll() is None and time.monotonic() < deadline:
            time.sleep(0.05)
        if terminology.poll() is None:
            raise RuntimeError(
                "a terminal opened directly on a session did not close "
                "when the session ended")
        if terminology.returncode != 0:
            stderr = terminology.stderr.read()
            raise RuntimeError(
                "a terminal opened directly on a session exited abnormally "
                "when the session ended (rc=%d)\n%s" %
                (terminology.returncode, stderr.decode(errors="replace")))
        for line in read_log(log_path):
            if line.startswith("0 "):
                raise RuntimeError(
                    "a fresh shell was spawned for a terminal opened "
                    "directly on a session: %r" % line)
    finally:
        if terminology is not None:
            stop_process(terminology)
        stop_process(daemon)
        kill_pid_file(pid_path)


def direct_attach_survives_daemon_loss(root):
    """When the daemon dies without sending EXIT (SIGKILL), a terminal
    opened directly on a session only sees its socket close - a detach,
    not a session end - so it is replaced with a fresh plain shell and
    stays usable."""
    name = "lost%d" % os.getpid()
    log_path = os.path.join(root, "shells")
    shell_path = os.path.join(root, "logging-shell")
    pid_shell_path = os.path.join(root, "session-shell")
    pid_path = os.path.join(root, "session-shell.pid")
    write_logging_shell(shell_path)
    write_pid_shell(pid_shell_path, pid_path)
    daemon, run_dir = start_daemon(root, name, pid_shell_path)
    terminology = None
    try:
        env = terminology_env(root, run_dir, "direct-lost")
        env.pop("ELM_ENGINE")
        env["ELM_DISPLAY"] = "buffer"
        env["SHELL"] = shell_path
        env["SHELL_LOG"] = log_path
        terminology = start_terminology(env, None,
                                        extra_args=["--tymux=" + name])
        time.sleep(2)
        if terminology.poll() is not None:
            stderr = terminology.stderr.read()
            raise RuntimeError(
                "Terminology exited while attaching (rc=%d)\n%s" %
                (terminology.returncode, stderr.decode(errors="replace")))

        # SIGKILL: no EXIT is broadcast, the client only sees EOF.
        daemon.kill()
        daemon.wait(timeout=5)

        # The terminal must stay alive and get a fresh local shell (no
        # -c), which wait_for_shell() also fails if the process exits.
        wait_for_shell(log_path, 0, terminology)
        time.sleep(0.5)
        if terminology.poll() is not None:
            stderr = terminology.stderr.read()
            raise RuntimeError(
                "Terminology exited after the daemon was lost (rc=%d); "
                "a detach must leave a fresh shell\n%s" %
                (terminology.returncode, stderr.decode(errors="replace")))
    finally:
        if terminology is not None:
            stop_process(terminology)
        stop_process(daemon)
        kill_pid_file(pid_path)


def main():
    tests = [attach_failure_preserves_source, newtab_uses_real_geometry,
             switched_in_terminal_survives_session_end,
             direct_attach_closes_when_session_ends,
             direct_attach_survives_daemon_loss]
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
