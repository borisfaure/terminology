#!/usr/bin/env python3
"""Drive tymux and tymuxd through pseudo terminals.

Usage: tymux.py PATH_TO_TYMUX

tymuxd is expected next to tymux. Each check prints PASS or FAIL; the exit
status is the number of failures.
"""
import atexit
import fcntl
import os
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time

TYMUX = os.path.abspath(sys.argv[1])
XDG = tempfile.mkdtemp(prefix="tymux-test-")
NAME = "t%d" % os.getpid()
# interactive POSIX shells read $ENV: switch line editing off so that
# readline does not eat the control characters typed in the tests
SHELL_RC = os.path.join(XDG, "shellrc")
with open(SHELL_RC, "w") as f:
    f.write("set +o emacs 2>/dev/null; set +o vi 2>/dev/null\n")
ENV = {k: v for k, v in os.environ.items()
       if k not in ("DISPLAY", "WAYLAND_DISPLAY", "TYMUX_NAME",
                    "TERMINOLOGY", "TMUX", "STY", "TYMUX_NO_NATIVE")}
ENV.update(XDG_RUNTIME_DIR=XDG, XDG_CONFIG_HOME=XDG, SHELL="/bin/sh",
           PS1="$ ", ENV=SHELL_RC, TERM="xterm-256color")
# ASan's quarantine keeps freed chunks in RSS (256 MiB by default), so a
# paste through the daemon grows its RSS by hundreds of MiB even when the
# daemon retains nothing: cap it so the paste memory check below measures
# what the daemon still holds. Binaries without ASan ignore ASAN_OPTIONS.
_asan = ENV.get("ASAN_OPTIONS", "")
ENV["ASAN_OPTIONS"] = (_asan + ":" if _asan else "") + "quarantine_size_mb=4"
failures = []
stopped = []


def _tymuxd_pids_for_xdg():
    """pids of every tymuxd that has our XDG_RUNTIME_DIR in its environment,
    however it was named (a test may create several sessions -- NAME,
    NAME2, ... -- and a scenario that raises before its own 'tymux kill'
    would otherwise leak that daemon)."""
    needle = ("XDG_RUNTIME_DIR=" + XDG).encode()
    pids = []
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        try:
            with open("/proc/%s/comm" % entry) as f:
                if f.read().strip() != "tymuxd":
                    continue
            with open("/proc/%s/environ" % entry, "rb") as f:
                environ = f.read()
        except OSError:
            continue
        if needle in environ.split(b"\0"):
            pids.append(int(entry))
    return pids


def _cleanup():
    """Run on every exit path (normal return, an uncaught exception, or a
    signal) so a scenario that raises before reaching its own 'tymux kill'
    never leaves a tymuxd running against this run's XDG_RUNTIME_DIR."""
    for client in list(stopped):
        try:
            os.kill(client.pid, signal.SIGCONT)
        except OSError:
            pass
    stopped.clear()
    for pid in _tymuxd_pids_for_xdg():
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
    shutil.rmtree(XDG, ignore_errors=True)


_cleanup_done = False


def _cleanup_once():
    global _cleanup_done
    if _cleanup_done:
        return
    _cleanup_done = True
    _cleanup()


atexit.register(_cleanup_once)


def _handle_signal(signum, _frame):
    _cleanup_once()
    signal.signal(signum, signal.SIG_DFL)
    os.kill(os.getpid(), signum)


for _sig in (signal.SIGINT, signal.SIGTERM):
    signal.signal(_sig, _handle_signal)


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        failures.append(what)


class Client:
    """tymux running in a pseudo terminal of rows x cols"""

    def __init__(self, args, rows=24, cols=80, env=None):
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.execve(TYMUX, [TYMUX] + args, env if env is not None else ENV)
        self.resize(rows, cols)
        self.out = b""
        self.status = None

    def resize(self, rows, cols):
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    def _read(self, timeout):
        ready, _, _ = select.select([self.fd], [], [], timeout)
        if not ready:
            return
        try:
            self.out += os.read(self.fd, 65536)
        except OSError:
            time.sleep(timeout)

    def expect(self, text, timeout=5):
        text = text.encode("utf-8") if isinstance(text, str) else text
        end = time.time() + timeout
        while text not in self.out and time.time() < end:
            self._read(0.05)
        return text in self.out

    def idle(self, duration=0.5):
        end = time.time() + duration
        while time.time() < end:
            self._read(0.05)

    def send(self, text):
        os.write(self.fd, text.encode("utf-8"))

    def wait(self, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            self._read(0.05)
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid:
                self.status = os.waitstatus_to_exitcode(status)
                return self.status
        return None


def tymux(*args):
    return subprocess.run([TYMUX] + list(args), env=ENV, capture_output=True,
                          text=True, timeout=10)


def daemons():
    return subprocess.run(["pgrep", "-x", "-f", "tymuxd " + NAME],
                          capture_output=True, text=True).stdout.split()


def cpu_time(pid):
    """user + system CPU time of pid, in seconds"""
    with open("/proc/%d/stat" % pid) as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def main():
    a = Client(["new", NAME])
    check(a.expect("$ "), "new: the shell prompt is shown")
    a.send("echo hello-$((6*7))\r")
    check(a.expect("hello-42"), "new: output is drawn")
    check(a.expect("\033[?2026l"), "frames are synchronized updates")
    a.send("\x02d")
    check(a.wait() == 0, "Ctrl+b d detaches")
    check(tymux("list").stdout.split() == [NAME], "list shows the tymux")
    check(len(daemons()) == 1, "tymuxd keeps running once detached")

    a = Client(["attach", NAME])
    check(a.expect("hello-42"), "attach: the screen is drawn again")

    # the detach chord split across two reads (Ctrl+b at the end of one,
    # 'd' at the start of the next): termsrv_chord_filter() keeps the
    # pending prefix in Proxy.chord between calls to _input_handle().
    a.send("\x02")
    a.idle(0.2)
    a.send("d")
    check(a.wait() == 0, "Ctrl+b d detaches even split across two reads")

    a = Client(["attach", NAME])
    check(a.expect("hello-42"), "attach: the screen is drawn again")

    readonly = Client(["attach", "--readonly", NAME])
    check(readonly.expect("hello-42"), "readonly: the screen is drawn")
    readonly.send("echo readonly-$((2+2))\r")
    a.idle()
    check(b"readonly-4" not in a.out, "readonly: input is dropped")

    shared = Client(["attach", "--shared", NAME])
    check(shared.expect("hello-42"), "shared: the screen is drawn")
    shared.send("echo shared-$((1+1))\r")
    check(a.expect("shared-2") and readonly.expect("shared-2"),
          "shared: input is written to the shell")
    a.send("echo primary-$((3+4))\r")
    check(shared.expect("primary-7"), "primary: input still works")

    hijack = Client(["attach", NAME])
    check(hijack.expect("primary-7"), "hijack: the screen is drawn")
    check(a.expect("PAUSED"), "hijack: the previous primary is paused")
    a.send("echo paused-$((4+4))\r")
    hijack.idle()
    check(b"paused-8" not in hijack.out, "paused: input is dropped")
    hijack.send("echo hijack-$((5+5))\r")
    check(hijack.expect("hijack-10"), "hijack: input is written")
    hijack.send("\x02d")
    check(hijack.wait() == 0, "hijack: detaches")
    check(a.expect("hijack-10"), "resume: the screen is drawn again")
    a.send("echo resumed-$((8+1))\r")
    check(a.expect("resumed-9"), "resume: input works again")

    a.send("echo p\x02q | od -An -c\r")
    check(a.expect("002"), "Ctrl+b followed by another key is forwarded")

    a.send("printf '\\346\\274\\242X|\\n'\r")
    check(a.expect("漢X|"), "double width characters are not padded")

    a.send("printf '\\033[38;2;255;0;0mRED\\033[0m\\n'\r")
    a.expect("RED\033")
    check(re.search(rb"38;2;255;0;0m(\033\[[0-9;]*m)*RED", a.out) is not None,
          "true foreground colors are drawn as is")

    a.send("printf '\\033[48;2;18;52;86mBLU\\033[0m\\n'\r")
    a.expect("BLU\033")
    check(re.search(rb"48;2;18;52;86m(\033\[[0-9;]*m)*BLU", a.out) is not None,
          "true background colors are drawn as is")

    # the emulated terminal answers color queries: the shell saves the reply
    # to a file, as reading it back from the screen is not reliable
    for number, name, gray in ((10, "foreground", "aaaa"),
                               (11, "background", "2020"),
                               (12, "cursor", "ffff")):
        path = os.path.join(XDG, "reply%d" % number)
        a.send("stty raw -echo min 0 time 20;"
               " printf '\\033]%d;?\\007';"
               " dd bs=1 count=24 of='%s' 2>/dev/null; stty sane\r"
               % (number, path))
        reply = b""
        end = time.time() + 4
        while len(reply) < 24 and time.time() < end:
            a.idle(0.1)
            if os.path.exists(path):
                with open(path, "rb") as f:
                    reply = f.read()
        check(reply == b"\033]%d;rgb:%s/%s/%s\007"
              % (number, gray.encode(), gray.encode(), gray.encode()),
              "the %s color query is answered" % name)

    # fraktur and encircled turn letters into other characters: use
    # characters they leave alone
    for code, word, name in ((5, "BLK", "blink"), (6, "RPD", "rapid blink"),
                             (8, "INV", "invisible"), (20, "123", "fraktur"),
                             (51, "FRM", "framed"), (52, "-_-", "encircled"),
                             (53, "OVR", "overlined")):
        a.send("printf '\\033[%dm%s\\033[0m\\n'\r" % (code, word))
        a.expect(word + "\033")
        check(re.search(rb"\033\[0(;[0-9]+)*;%dm(\033\[[0-9;]*m)*%s"
                        % (code, re.escape(word.encode())), a.out) is not None,
              "%s text keeps its attribute" % name)

    a.resize(30, 100)
    os.kill(a.pid, signal.SIGWINCH)
    a.idle(0.3)
    a.send("stty size\r")
    check(a.expect("30 100"), "the size of the terminal reaches the shell")

    a.resize(30, 600)
    os.kill(a.pid, signal.SIGWINCH)
    a.idle(0.3)
    a.send("stty size\r")
    check(a.expect("30 600"), "a wide terminal gets a session of its width")

    for rows, cols in ((10, 40), (35, 130)):
        a.resize(rows, cols)
        os.kill(a.pid, signal.SIGWINCH)
        a.idle(0.3)
        a.send("stty size\r")
        check(a.expect("%d %d" % (rows, cols)),
              "the screen is drawn after a resize to %dx%d" % (cols, rows))

    a.send("echo name=$TYMUX_NAME\r")
    check(a.expect("name=" + NAME), "TYMUX_NAME is set in the shell")

    result = tymux("kill", NAME)
    check(result.returncode == 0, "kill succeeds")
    for client in (a, readonly, shared):
        check(client.wait() is not None, "kill detaches every client")
    # tymuxd now broadcasts TSRV_MSG_EXIT (see the raw-socket check further
    # down) instead of just closing the socket, so the CLI proxy applies a
    # real exit status instead of the 0 a plain EOF used to leave it with
    # (_msg_handle() in tymux.c already applies whatever TSRV_MSG_EXIT
    # carries to proxy.exit_code; nothing in tymux.c itself changed).
    for client in (a, readonly, shared):
        check(client.status == 128 + signal.SIGTERM,
              "kill: the CLI proxy's exit status reflects the signal"
              " (128+SIGTERM), not just 0 from a plain EOF")
    check(tymux("list").stdout == "", "list is empty after kill")
    # under a sanitizer the leak report at exit delays the daemon's end
    end = time.time() + 10
    while daemons() and time.time() < end:
        time.sleep(0.05)
    check(not daemons(), "kill stops tymuxd")
    check(not os.path.exists(os.path.join(XDG, "terminology", "tymux",
                                          NAME + ".sock")),
          "kill removes the socket")

    a = Client(["new", NAME])
    check(a.expect("$ "), "new after kill")
    a.send("exit 3\r")
    check(a.wait() == 3, "the exit status of the shell is returned")
    # under a sanitizer the leak report at exit delays the daemon's end
    end = time.time() + 5
    while daemons() and time.time() < end:
        time.sleep(0.05)
    check(not daemons(), "tymuxd exits with its shell")

    # a client that stops reading is dropped instead of blocking tymuxd
    a = Client(["new", NAME])
    check(a.expect("$ "), "new for the stuck client test")
    stuck = Client(["attach", "--readonly", NAME])
    check(stuck.expect("$ "), "stuck: attached")
    os.kill(stuck.pid, signal.SIGSTOP)
    stopped.append(stuck)
    a.send("i=0; while [ $i -lt 6000 ]; do printf '\\033]2;%0500d\\007' $i;"
           " i=$((i+1)); done; echo flood-$((9*9))\r")
    check(a.expect("flood-81", timeout=30),
          "a stopped client does not block the others")
    # the daemon drops the stopped client once its queue has been past the
    # soft limit for the grace period without any progress: wait that out
    # before reviving it, or it drains and is never dropped
    time.sleep(4)
    os.kill(stuck.pid, signal.SIGCONT)
    stopped.remove(stuck)
    check(stuck.wait(10) is not None, "the stopped client was dropped")
    a.send("echo alive-$((6+6))\r")
    check(a.expect("alive-12"), "the primary still works")

    # the scrollback reaches a native client through the backlog pages (see
    # tytest_tymux_live_*), not as messages: a raw socket sees none of the
    # retired types 12 and 13, neither on attach nor for lines that scroll
    # off afterwards.
    NAME4 = "k%d" % os.getpid()
    b = Client(["new", NAME4])
    check(b.expect("$ "), "backlog: new session shell prompt shown")
    b.send("seq 1 100\r")
    check(b.expect("100"), "backlog: seq output is drawn")
    b.idle(0.5)

    path4 = os.path.join(XDG, "terminology", "tymux", NAME4 + ".sock")
    raw = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    raw.connect(path4)
    raw.send(struct.pack("=IIB", 1, 1, 2))  # ATTACH, readonly
    msg, fds, _, _ = socket.recv_fds(raw, 28, 1)
    for fd in fds:
        os.close(fd)
    check(len(msg) == 28 and struct.unpack_from("=II", msg)[0] == 2,
          "backlog: ATTACHED is received")

    def recv_msg(sock, buf, timeout=5):
        end = time.time() + timeout
        while True:
            if len(buf) >= 8:
                mtype, msize = struct.unpack_from("=II", bytes(buf))
                if len(buf) >= 8 + msize:
                    payload = bytes(buf[8:8 + msize])
                    del buf[:8 + msize]
                    return mtype, payload
            if time.time() > end:
                return None
            ready, _, _ = select.select([sock], [], [], 0.2)
            if ready:
                data = sock.recv(65536)
                if not data:
                    return None
                buf.extend(data)

    b.send("seq 101 200\r")
    b.idle(1)
    buf = bytearray()
    retired = []
    end = time.time() + 2
    while time.time() < end:
        got = recv_msg(raw, buf, timeout=max(0.1, end - time.time()))
        if got is None:
            break
        if got[0] in (12, 13):
            retired.append(got[0])
    check(not retired,
          "backlog: no retired streaming message is sent (%s)" % retired)

    raw.close()
    tymux("kill", NAME4)
    check(b.wait() is not None, "backlog: killing the session detaches it")

    # a client stalling in the middle of a message costs tymuxd nothing
    path = os.path.join(XDG, "terminology", "tymux", NAME + ".sock")
    pending = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    pending.connect(path)
    pending.send(struct.pack("=II", 1, 1)[:3])
    attached = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    attached.connect(path)
    attached.send(struct.pack("=IIB", 1, 1, 2))
    _, fds, _, _ = socket.recv_fds(attached, 28, 1)
    for fd in fds:
        os.close(fd)
    attached.send(struct.pack("=II", 5, 8)[:3])
    daemon = int(daemons()[0])
    before = cpu_time(daemon)
    a.send("echo stall-$((7+7))\r")
    check(a.expect("stall-14"), "the primary works while a client stalls")
    a.idle(2)
    used = cpu_time(daemon) - before
    check(used < 0.2, "a stalled client does not make tymuxd spin"
          " (%.2f s of CPU in 2 s)" % used)
    pending.close()
    attached.close()
    a.send("exit\r")
    check(a.wait() == 0, "exit after the stuck client test")

    # input the shell never drains is bounded: tymuxd stops reading the
    # client once the pty's write buffer passes 1 MiB, and detaches it if
    # the shell took nothing for the grace period
    a = Client(["new", NAME])
    check(a.expect("$ "), "new for the input cap test")
    # raw mode: in canonical mode the line discipline eats the flood, the
    # pty write never blocks and the daemon's buffer never grows
    a.send("stty raw -echo; sleep 30\r")
    a.idle(0.5)
    path = os.path.join(XDG, "terminology", "tymux", NAME + ".sock")
    flooder = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    flooder.connect(path)
    flooder.send(struct.pack("=IIB", 1, 1, 1))  # ATTACH, shared
    _, fds, _, _ = socket.recv_fds(flooder, 20, 1)
    for fd in fds:
        os.close(fd)
    flooder.setblocking(False)
    hdr = struct.pack("=II", 4, 65536)  # INPUT, 64 KiB
    chunk = b"x" * 65536
    detached = False
    deadline = time.time() + 15
    while not detached and time.time() < deadline:
        try:
            flooder.send(hdr + chunk)
        except (BrokenPipeError, ConnectionResetError):
            detached = True
            break
        except BlockingIOError:
            pass
        if select.select([flooder], [], [], 0.2)[0]:
            try:
                if flooder.recv(65536) == b"":
                    detached = True
                    break
            except ConnectionResetError:
                detached = True
                break
    check(detached, "a client flooding input the shell never reads"
          " is detached")
    flooder.close()
    check(len(daemons()) == 1, "tymuxd is still alive after the flood")
    result = tymux("kill", NAME)
    check(result.returncode == 0, "kill after the input cap test")
    check(a.wait(10) is not None, "the primary leaves on kill")

    # a shell that does read the flood keeps its client: tymuxd reads the
    # socket faster than the pty drains, and must not detach for that
    a = Client(["new", NAME])
    check(a.expect("$ "), "new for the input backpressure test")
    total = 40 * 65536  # 2.5 MiB
    a.send("stty raw -echo; head -c $((40*65536)) | wc -c |"
           " sed s/^/got=/; stty sane\r")
    a.idle(0.5)
    flooder = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    flooder.connect(path)
    flooder.send(struct.pack("=IIB", 1, 1, 1))  # ATTACH, shared
    _, fds, _, _ = socket.recv_fds(flooder, 20, 1)
    for fd in fds:
        os.close(fd)
    detached = False
    flooder.settimeout(30)
    try:
        for _ in range(40):
            flooder.sendall(hdr + chunk)
    except (BrokenPipeError, ConnectionResetError, socket.timeout):
        detached = True
    check(not detached, "a client feeding a shell that reads is not detached")
    check(a.expect("got=%d" % total), "the shell read all of the flood")
    flooder.close()
    check(len(daemons()) == 1, "tymuxd is still alive after the paste")
    result = tymux("kill", NAME)
    check(result.returncode == 0, "kill after the input backpressure test")
    check(a.wait(10) is not None, "the primary leaves on kill (paste)")

    # a long paste through a shell that reads must not grow tymuxd: what
    # the shell took leaves its input buffer for good
    a = Client(["new", NAME])
    check(a.expect("$ "), "new for the paste memory test")
    megs = 32
    a.send("stty raw -echo; head -c $((%d*1024*1024)) | wc -c |"
           " sed s/^/got=/; stty sane\r" % megs)
    a.idle(0.5)
    pid = int(daemons()[0])

    def rss_kb():
        with open("/proc/%d/status" % pid) as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])

    before = rss_kb()
    paster = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    paster.connect(path)
    paster.send(struct.pack("=IIB", 1, 1, 1))  # ATTACH, shared
    _, fds, _, _ = socket.recv_fds(paster, 20, 1)
    for fd in fds:
        os.close(fd)
    paster.settimeout(60)
    sent_ok = True
    try:
        for _ in range(megs * 16):
            paster.sendall(hdr + chunk)
    except (OSError, socket.timeout):
        sent_ok = False
    check(sent_ok, "the long paste is accepted")
    check(a.expect("got=%d" % (megs << 20), timeout=60),
          "the shell read all of the long paste")
    growth = rss_kb() - before
    check(growth < 16 * 1024, "tymuxd stays small during a long paste"
          " (grew %d kB)" % growth)
    paster.close()
    result = tymux("kill", NAME)
    check(result.returncode == 0, "kill after the paste memory test")
    check(a.wait(10) is not None, "the primary leaves on kill (memory)")

    # clients hanging up together are seen by tymuxd in one loop iteration.
    # Reading a freed ecore fd handler only crashes once the memory is
    # overwritten: have glibc fill freed memory, and have ecore free its
    # handlers at once rather than keep them in a pool. Without the pool,
    # LeakSanitizer reports the handlers ecore still holds at exit.
    name = NAME + "g"
    env = dict(ENV, MALLOC_PERTURB_="4", EINA_MEMPOOL_PASS="1",
               LSAN_OPTIONS="detect_leaks=0")
    a = Client(["new", name], env=env)
    check(a.expect("$ "), "new for the hanging up clients test")
    path = os.path.join(XDG, "terminology", "tymux", name + ".sock")
    hangups = []
    for _ in range(20):
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(path)
        hangups.append(sock)
    time.sleep(0.5)
    for sock in hangups:
        sock.close()
    a.idle(1)
    a.send("echo hangup-$((9+9))\r")
    check(a.expect("hangup-18"), "tymuxd serves its client once others hang up")
    a.send("exit\r")
    check(a.wait() == 0, "exit after the hanging up clients test")

    result = tymux("attach", NAME)
    check(result.returncode == 1 and "no tymux" in result.stderr,
          "attach to a missing tymux fails")
    check(tymux("new", "a/b").returncode == 1, "invalid names are refused")

    # Native hand-off: when run as if from inside Terminology (TERMINOLOGY
    # set, no multiplexer in the way), 'tymux attach'/'tymux new' print the
    # private escape and exit instead of proxying.
    NAME2 = "h%d" % os.getpid()
    b = Client(["new", NAME2])
    check(b.expect("$ "), "hand-off: second session shell prompt shown")

    term_env = dict(ENV, TERMINOLOGY="1")
    result = subprocess.run([TYMUX, "attach", NAME2], env=term_env,
                            capture_output=True, timeout=10)
    check(result.returncode == 0, "hand-off: attach exits 0")
    check(result.stdout == b"\033}at;" + NAME2.encode() + b"\0",
          "hand-off: attach emits the plain (hijack) escape")

    result = subprocess.run([TYMUX, "attach", "--readonly", NAME2],
                            env=term_env, capture_output=True, timeout=10)
    check(result.stdout == b"\033}atr;" + NAME2.encode() + b"\0",
          "hand-off: --readonly emits the atr; variant")

    result = subprocess.run([TYMUX, "attach", "--shared", NAME2],
                            env=term_env, capture_output=True, timeout=10)
    check(result.stdout == b"\033}ats;" + NAME2.encode() + b"\0",
          "hand-off: --shared emits the ats; variant")

    NAME3 = "j%d" % os.getpid()
    result = subprocess.run([TYMUX, "new", NAME3], env=term_env,
                            capture_output=True, timeout=10)
    check(result.returncode == 0 and
          result.stdout == b"\033}at;" + NAME3.encode() + b"\0",
          "hand-off: 'tymux new' also hands off the freshly created session")

    # --new-tab: same variants, with an 'n' inserted right after "at".
    result = subprocess.run([TYMUX, "attach", "--new-tab", NAME2],
                            env=term_env, capture_output=True, timeout=10)
    check(result.returncode == 0 and
          result.stdout == b"\033}atn;" + NAME2.encode() + b"\0",
          "hand-off: --new-tab emits the atn; variant")

    result = subprocess.run(
        [TYMUX, "attach", "--new-tab", "--readonly", NAME2],
        env=term_env, capture_output=True, timeout=10)
    check(result.stdout == b"\033}atnr;" + NAME2.encode() + b"\0",
          "hand-off: --new-tab --readonly emits the atnr; variant")

    result = subprocess.run(
        [TYMUX, "attach", "--new-tab", "--shared", NAME2],
        env=term_env, capture_output=True, timeout=10)
    check(result.stdout == b"\033}atns;" + NAME2.encode() + b"\0",
          "hand-off: --new-tab --shared emits the atns; variant")

    # Outside Terminology, --new-tab cannot work (there is no tab to open
    # into): it must fail loudly instead of silently proxying.
    result = subprocess.run([TYMUX, "attach", "--new-tab", NAME2], env=ENV,
                            capture_output=True, timeout=10)
    check(result.returncode == 1 and result.stdout == b"" and
          b"--new-tab" in result.stderr,
          "--new-tab outside Terminology fails instead of proxying")

    # TYMUX_NO_NATIVE is the escape hatch: even with TERMINOLOGY set, the
    # inline proxy runs as if nothing was set. It also defeats --new-tab,
    # which must then fail loudly rather than fall back to the proxy.
    noenv = dict(term_env, TYMUX_NO_NATIVE="1")
    result = subprocess.run([TYMUX, "attach", "--new-tab", NAME2],
                            env=noenv, capture_output=True, timeout=10)
    check(result.returncode == 1 and b"--new-tab" in result.stderr,
          "--new-tab with TYMUX_NO_NATIVE fails instead of proxying")

    forced = Client(["attach", NAME2], env=noenv)
    check(forced.expect("$ "), "hand-off: TYMUX_NO_NATIVE forces the proxy")
    forced.send("\x02d")
    check(forced.wait() == 0, "hand-off: forced proxy detaches normally")

    tymux("kill", NAME2)
    tymux("kill", NAME3)

    # tymuxd broadcasts TSRV_MSG_EXIT to every attached client when it is
    # killed (SIGTERM, as 'tymux kill' sends it), not only when the
    # session's own shell exits: otherwise a client sees a plain EOF,
    # indistinguishable from a detach, and a terminal created directly on
    # the session (see man/tymux.1) would wrongly respawn a shell instead
    # of closing. A raw socket is used since a native client's shadow pty
    # is not available from this test; the CLI proxy's own reaction to the
    # exit code this now carries is exercised above ("kill: the CLI
    # proxy's exit status reflects the signal").
    NAME8 = "z%d" % os.getpid()
    e = Client(["new", NAME8])
    check(e.expect("$ "), "kill-exit: new session shell prompt shown")
    path8 = os.path.join(XDG, "terminology", "tymux", NAME8 + ".sock")
    raw4 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    raw4.connect(path8)
    raw4.send(struct.pack("=IIB", 1, 1, 2))  # ATTACH, readonly
    msg, fds, _, _ = socket.recv_fds(raw4, 28, 1)
    for fd in fds:
        os.close(fd)
    check(len(msg) == 28 and struct.unpack_from("=II", msg)[0] == 2,
          "kill-exit: ATTACHED is received")

    result = tymux("kill", NAME8)
    check(result.returncode == 0, "kill-exit: kill succeeds")

    buf4 = bytearray()
    got = recv_msg(raw4, buf4, timeout=5)
    check(got is not None and got[0] == 9,
          "kill-exit: a raw client sees TSRV_MSG_EXIT, not just EOF, when"
          " tymuxd is killed")
    if got is not None and got[0] == 9:
        (code,) = struct.unpack_from("=i", got[1])
        check(code == 128 + signal.SIGTERM,
              "kill-exit: the exit code reflects the signal (128+SIGTERM,"
              " got %d)" % code)
    raw4.close()
    check(e.wait() is not None, "kill-exit: the shell is hung up too")


try:
    main()
finally:
    _cleanup_once()
sys.exit(len(failures))
