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
ENV.update(XDG_RUNTIME_DIR=XDG, SHELL="/bin/sh", PS1="$ ", ENV=SHELL_RC,
           TERM="xterm-256color")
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

    # a native client's backlog: a raw socket plays the wire protocol
    # directly since the CLI proxy has no scrollback of its own to check.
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

    # sizeof(TermSrvCell): a uint32_t codepoint and a 12 byte TermSrvAtt
    cell_size = 16

    def backlog_lines(payload):
        lines = []
        off = 0
        while off < len(payload):
            (cols,) = struct.unpack_from("=I", payload, off)
            off += 4
            cells = []
            for _ in range(cols):
                cp = struct.unpack_from("<I", payload, off)[0]
                cells.append(cp)
                off += cell_size
            lines.append("".join(chr(c) if c else " " for c in cells)
                        .rstrip())
        return lines

    # the shell is idle after the seq: nothing dirties the screen, so no
    # NOTIFY is due yet. Only the backlog sent right after ATTACHED can
    # show up in this window.
    buf = bytearray()
    seen_before_notify = []
    end = time.time() + 2
    while time.time() < end:
        got = recv_msg(raw, buf, timeout=max(0.1, end - time.time()))
        if got is None:
            break
        mtype, payload = got
        if mtype == 12:  # BACKLOG
            seen_before_notify += backlog_lines(payload)
    check("1" in seen_before_notify,
          "backlog: the existing backlog is sent to a client on attach")

    # Do not assert on b's own rendered screen here: with two clients
    # attached, exactly how many of its frames termio's diff renderer
    # coalesces before drawing is not deterministic enough to match
    # against literal digits with a scroll this fast. The daemon's
    # backlog stream, read below, is the ground truth for this test.
    b.send("seq 101 200\r")
    b.idle(1)
    seen_after_attach = []
    end = time.time() + 5
    while time.time() < end and "101" not in seen_after_attach:
        got = recv_msg(raw, buf, timeout=max(0.1, end - time.time()))
        if got is None:
            break
        mtype, payload = got
        if mtype == 12:
            seen_after_attach += backlog_lines(payload)
    check("101" in seen_after_attach,
          "backlog: lines that scroll off after attach are streamed too")

    # a flood needs several BACKLOG messages: the line that does not fit
    # in the one being filled starts the next, it is not lost
    b.send("seq 201 3200\r")
    streamed = set()
    end = time.time() + 20
    while time.time() < end and "3170" not in streamed:
        got = recv_msg(raw, buf, timeout=max(0.1, end - time.time()))
        if got is None:
            break
        mtype, payload = got
        if mtype == 12:
            streamed.update(backlog_lines(payload))
    missing = [n for n in range(201, 3171) if str(n) not in streamed]
    check(not missing,
          "backlog: no line is lost between two streamed messages"
          " (%d missing, first %s)" % (len(missing), missing[:3]))

    raw.close()
    tymux("kill", NAME4)
    check(b.wait() is not None, "backlog: killing the session detaches it")

    def attach_raw(name, mode=2):
        """attach with the given TermSrvAttachMode, returns the socket"""
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.connect(os.path.join(XDG, "terminology", "tymux", name + ".sock"))
        sock.send(struct.pack("=IIB", 1, 1, mode))
        msg, fds, _, _ = socket.recv_fds(sock, 28, 1)
        for fd in fds:
            os.close(fd)
        return sock

    def snapshot_read(sock, duration=3):
        """the BACKLOG lines received for duration seconds, as lists of
        (codepoint, autowrapped), and whether the daemon hung up"""
        lines = []
        buf = bytearray()
        end = time.time() + duration
        while time.time() < end:
            ready, _, _ = select.select([sock], [], [], 0.2)
            if not ready:
                continue
            data = sock.recv(1 << 20)
            if not data:
                return lines, True
            buf.extend(data)
            while len(buf) >= 8:
                mtype, msize = struct.unpack_from("=II", bytes(buf))
                if len(buf) < 8 + msize:
                    break
                payload = bytes(buf[8:8 + msize])
                del buf[:8 + msize]
                if mtype != 12:
                    continue
                off = 0
                while off < len(payload):
                    (cols,) = struct.unpack_from("=I", payload, off)
                    off += 4
                    cells = []
                    for _ in range(cols):
                        cp = struct.unpack_from("<I", payload, off)[0]
                        # autowrapped is the first flag of the third word of
                        # the attributes, after the codepoint
                        wrapped = payload[off + 12] & 1
                        cells.append((cp, wrapped))
                        off += cell_size
                    lines.append(cells)
        return lines, False

    # a client attaching gets the 2000 most recent lines, not all of them
    NAME9 = "n%d" % os.getpid()
    nr = Client(["new", NAME9])
    check(nr.expect("$ "), "narrow: new session shell prompt shown")
    nr.send("seq 1 5000; echo done-$((1+2))\r")
    check(nr.expect("done-3"), "narrow: the lines are printed")
    nr.idle(1)
    narrow = attach_raw(NAME9)
    lines, hung_up = snapshot_read(narrow)
    numbers = [int(t) for t in ("".join(chr(c) if c else " " for c, _ in l)
                                .strip() for l in lines) if t.isdigit()]
    check(not hung_up and len(numbers) == 2000,
          "narrow: the snapshot holds 2000 lines (%d)" % len(numbers))
    check(numbers == list(range(numbers[0], numbers[0] + len(numbers)))
          and numbers[-1] >= 4950,
          "narrow: they are the most recent ones, in order (last: %d)"
          % (numbers[-1] if numbers else 0))
    narrow.close()
    tymux("kill", NAME9)
    nr.wait()

    # a full backlog of wide lines does not fit the output queue of a client:
    # attaching to it must not get the client dropped, and it gets the most
    # recent lines
    NAME7 = "w%d" % os.getpid()
    w = Client(["new", NAME7], rows=24, cols=200)
    check(w.expect("$ "), "wide: new session shell prompt shown")
    w.send("seq 1 3000 | awk '{printf \"%s %0176d\\n\", $1, 0}';"
           " echo done-$((1+2))\r")
    check(w.expect("done-3"), "wide: the lines are printed")
    w.idle(2)
    wide = attach_raw(NAME7)
    lines, hung_up = snapshot_read(wide)
    check(not hung_up, "wide: a client attaching to a wide backlog is not"
          " dropped")
    numbers = [int("".join(chr(c) for c, _ in l).split()[0])
               for l in lines if l and l[0][0]]
    check(len(numbers) > 0 and max(numbers) >= 2950,
          "wide: the snapshot ends with the most recent lines")
    check(numbers == sorted(numbers) and len(numbers) < 3000,
          "wide: the snapshot is in order and limited")
    check(NAME7 in tymux("list").stdout, "wide: the session is still running")
    wide.close()
    tymux("kill", NAME7)
    w.wait()

    # a line wrapped over more rows than TERMSRV_MAX_COLS cells is sent in
    # chunks that the client joins through the autowrapped flag
    NAME8 = "l%d" % os.getpid()
    lg = Client(["new", NAME8])
    check(lg.expect("$ "), "long line: new session shell prompt shown")
    lg.send("printf '%03000d\\n' 0; seq 1 60; echo done-$((1+2))\r")
    check(lg.expect("done-3"), "long line: the line is printed")
    lg.idle(1)
    longline = attach_raw(NAME8)
    lines, hung_up = snapshot_read(longline)
    texts = ["".join(chr(c) if c else " " for c, _ in l) for l in lines]
    chunks = [i for i, l in enumerate(lines) if l and set(c for c, _ in l)
              == {ord("0")}]
    joined = "".join(texts[i] for i in chunks)
    check(joined == "0" * 3000,
          "long line: the 3000 cells arrive (%d)" % len(joined))
    check(len(chunks) >= 2 and all(lines[i][-1][1] for i in chunks[:-1])
          and not lines[chunks[-1]][-1][1],
          "long line: the chunks are flagged to be joined again")
    longline.close()
    tymux("kill", NAME8)
    lg.wait()

    # a chunk cannot end on a concealed cell: the client would trim it, and
    # with it the flag that joins the next chunk. 79 columns so that the
    # concealed cell, the 1920th of the line, is not at the end of a row,
    # where it would be trimmed before being saved.
    NAME10 = "c%d" % os.getpid()
    cn = Client(["new", NAME10], cols=79)
    check(cn.expect("$ "), "concealed: new session shell prompt shown")
    cn.send("printf '%01919d\\033[8mX\\033[0m%01080d\\n' 0 0; seq 1 60;"
            " echo done-$((1+2))\r")
    check(cn.expect("done-3"), "concealed: the line is printed")
    cn.idle(1)
    concealed = attach_raw(NAME10)
    lines, hung_up = snapshot_read(concealed)
    wide_lines = [l for l in lines if len(l) > 100]
    check(len(wide_lines) == 2 and len(wide_lines[0]) == 1919
          and wide_lines[0][-1][1] and len(wide_lines[1]) == 1081,
          "concealed: the first chunk ends before the concealed cell (%s)"
          % [len(l) for l in wide_lines])
    concealed.close()
    tymux("kill", NAME10)
    cn.wait()

    # a client attaching in the middle of a flood must not see any backlog
    # line twice: the daemon has to flush what it was about to broadcast to
    # the already-attached clients before it snapshots ty->back for the new
    # one, or the snapshot and the next flush both carry the same lines.
    NAME5 = "p%d" % os.getpid()
    c = Client(["new", NAME5])
    check(c.expect("$ "), "dup: new session shell prompt shown")
    path5 = os.path.join(XDG, "terminology", "tymux", NAME5 + ".sock")
    c.send("seq 1 60000\r")
    raw2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    raw2.connect(path5)
    raw2.send(struct.pack("=IIB", 1, 1, 2))  # ATTACH, readonly, no idle:
    # racing the flood is the point of this test.
    msg, fds, _, _ = socket.recv_fds(raw2, 28, 1)
    for fd in fds:
        os.close(fd)
    check(len(msg) == 28 and struct.unpack_from("=II", msg)[0] == 2,
          "dup: ATTACHED is received during a flood")

    # A resync (see the slow-reader test below) legitimately re-sends a
    # window of lines the client already had: it always starts with a
    # TSRV_MSG_BACKLOG_RESET, on which a real client discards its shadow
    # backlog before applying what follows. Do the same here, or a resync
    # racing this test's own reader -- which, being Python, can lag behind
    # a 60000-line flood enough to trigger the same flow control a slow
    # native client would -- would look like a duplicate.
    numbers = []
    got_reset = False
    buf2 = bytearray()
    end = time.time() + 15
    while time.time() < end:
        got = recv_msg(raw2, buf2, timeout=max(0.1, end - time.time()))
        if got is None:
            break
        mtype, payload = got
        if mtype == 13:  # BACKLOG_RESET
            numbers = []
            got_reset = True
        elif mtype == 12:
            numbers += [int(n) for n in backlog_lines(payload)
                       if n and n.isdigit()]
        if numbers and numbers[-1] == 60000:
            break
    raw2.close()
    check(c.expect("$ "), "dup: seq finished")
    check(len(numbers) == len(set(numbers)),
          "dup: no backlog line is delivered twice to a client that"
          " attached mid-flood (%d lines, %d unique%s)"
          % (len(numbers), len(set(numbers)),
             ", after a resync" if got_reset else ""))
    check(numbers == sorted(numbers),
          "dup: backlog lines arrive in order")

    tymux("kill", NAME5)

    # a client too slow to keep up with a scrollback flood is not dropped
    # for it: it stops receiving TSRV_MSG_BACKLOG for a while instead, and
    # is caught back up with a TSRV_MSG_BACKLOG_RESET plus a fresh snapshot
    # once its queue has drained.
    NAME6 = "q%d" % os.getpid()
    d = Client(["new", NAME6])
    check(d.expect("$ "), "slow: new session shell prompt shown")
    path6 = os.path.join(XDG, "terminology", "tymux", NAME6 + ".sock")
    raw3 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    raw3.connect(path6)
    raw3.send(struct.pack("=IIB", 1, 1, 2))
    msg, fds, _, _ = socket.recv_fds(raw3, 28, 1)
    for fd in fds:
        os.close(fd)
    check(len(msg) == 28 and struct.unpack_from("=II", msg)[0] == 2,
          "slow: ATTACHED is received")

    resets = 0
    tail_numbers = []
    buf3 = bytearray()

    def take(data):
        nonlocal resets, tail_numbers
        buf3.extend(data)
        while len(buf3) >= 8:
            mtype, msize = struct.unpack_from("=II", bytes(buf3))
            if len(buf3) < 8 + msize:
                break
            payload = bytes(buf3[8:8 + msize])
            del buf3[:8 + msize]
            if mtype == 12:
                nums = [int(n) for n in backlog_lines(payload)
                        if n and n.isdigit()]
                tail_numbers = (tail_numbers + nums)[-200:]
            elif mtype == 13:  # BACKLOG_RESET
                resets += 1
                tail_numbers = []

    d.send("seq 1 300000\r")
    end = time.time() + 8
    while time.time() < end:
        # a slow reader: read whatever is queued, then back off, instead of
        # draining the socket as fast as tymuxd can fill it.
        time.sleep(0.3)
        ready, _, _ = select.select([raw3], [], [], 0)
        if not ready:
            continue
        data = raw3.recv(8192)
        if not data:
            break
        take(data)
    check(d.expect("$ ", timeout=30), "slow: seq finished")
    d.send("echo alive-$((3+4))\r")
    check(d.expect("alive-7"), "slow: the reader was not dropped")
    # then it catches up, however long the flood took on this machine: what
    # it was sent ends with the last lines of the flood
    end = time.time() + 60
    while time.time() < end and not (tail_numbers and
                                     tail_numbers[-1] >= 299000):
        ready, _, _ = select.select([raw3], [], [], 0.5)
        if ready:
            data = raw3.recv(65536)
            if not data:
                break
            take(data)
    try:
        raw3.getpeername()
        still_open = True
    except OSError:
        still_open = False
    check(still_open, "slow: the reader's socket is still open")
    check(tail_numbers == sorted(set(tail_numbers)),
          "slow: the tail of the replayed backlog has no duplicates")
    check(bool(tail_numbers) and tail_numbers[-1] >= 299000,
          "slow: the reader's backlog ends near the end of the flood"
          " (last seen: %d)" % (tail_numbers[-1] if tail_numbers else 0))
    raw3.close()
    tymux("kill", NAME6)

    # a resize spills rows off the daemon's screen into its backlog. Those
    # rows are streamed to the other clients, but not to the client that
    # asked for the resize: a native client spills the same rows off its own
    # shadow screen when it resizes locally, and receiving them again would
    # duplicate them in its scrollback.
    NAME11 = "r%d" % os.getpid()
    r = Client(["new", NAME11])
    check(r.expect("$ "), "resize: new session shell prompt shown")
    r.send("seq 1 40\r")
    check(r.expect("40"), "resize: seq output is drawn")
    r.idle(1)

    ro = attach_raw(NAME11, 2)    # read-only watcher
    pri = attach_raw(NAME11, 0)   # hijack: becomes the primary

    def drain(sock, buf, quiet=0.5):
        """read until no whole message arrives for quiet seconds"""
        while recv_msg(sock, buf, timeout=quiet) is not None:
            pass

    ro_buf = bytearray()
    pri_buf = bytearray()
    drain(ro, ro_buf)   # the attach snapshots
    drain(pri, pri_buf)

    # shrink the session from the primary: 24 rows to 10 spills the top
    # rows of the screen into the backlog
    pri.send(struct.pack("=IIII", 5, 8, 80, 10))  # RESIZE, cols=80 rows=10

    ro_spill = []
    pri_spill = []
    end = time.time() + 3
    while time.time() < end:
        got = recv_msg(ro, ro_buf, timeout=max(0.1, end - time.time()))
        if got and got[0] == 12:  # BACKLOG
            ro_spill += backlog_lines(got[1])
        got = recv_msg(pri, pri_buf, timeout=0.1)
        if got and got[0] == 12:
            pri_spill += backlog_lines(got[1])
    check(bool(ro_spill), "resize: the other clients receive the spilled rows"
          " (%s)" % (ro_spill[:3],))
    check(not pri_spill,
          "resize: the resizing client does not receive them again (%s)"
          % (pri_spill[:3],))
    ro.close()
    pri.close()
    tymux("kill", NAME11)
    r.wait()

    # a backlog clear on the daemon side (CSI 3 J) is reported to the
    # clients: they get a TSRV_MSG_BACKLOG_RESET, and the first row saved
    # after the clear starts a fresh entry instead of merging onto the
    # stale pre-clear top entry when that one looks wrapped
    NAME12 = "x%d" % os.getpid()
    cl = Client(["new", NAME12])
    check(cl.expect("$ "), "clear: new session shell prompt shown")
    # a wrapped line that ends up in the backlog: 102 chars on an 80
    # column screen, so the first of its two rows carries the autowrap
    # flag on its last cell
    cl.send("printf 'W%0100dX\\n'; seq 1 40; echo done-$((1+2))\r")
    check(cl.expect("done-3"), "clear: the wrapped line and seq are drawn")
    cl.idle(1)

    cw = attach_raw(NAME12, 2)
    cw_buf = bytearray()
    # the client's shadow backlog, built the way termtymux_backlog_apply()
    # builds it: a line extends the top entry when that entry's last cell
    # is autowrapped, otherwise it starts a new one
    entries = []

    def apply_msgs(sock, buf, duration):
        saw_reset = False
        end = time.time() + duration
        while time.time() < end:
            got = recv_msg(sock, buf, timeout=max(0.1, end - time.time()))
            if got is None:
                break
            mtype, payload = got
            if mtype == 13:  # BACKLOG_RESET
                entries.clear()
                saw_reset = True
                continue
            if mtype != 12:  # BACKLOG
                continue
            off = 0
            while off < len(payload):
                (cols,) = struct.unpack_from("=I", payload, off)
                off += 4
                cells = []
                for _ in range(cols):
                    cp = struct.unpack_from("<I", payload, off)[0]
                    # autowrapped is the first flag of the third word of
                    # the attributes, after the codepoint
                    wrapped = payload[off + 12] & 1
                    cells.append((cp, wrapped))
                    off += cell_size
                if entries and entries[-1][-1][1]:
                    entries[-1].extend(cells)
                else:
                    entries.append(cells)
        return saw_reset

    def entry_texts():
        return ["".join(chr(c) if c else " " for c, _ in e).rstrip()
                for e in entries]

    apply_msgs(cw, cw_buf, 3)  # the attach snapshot
    check(any("W" in t for t in entry_texts()),
          "clear: the wrapped line is in the attach snapshot (%d entries)"
          % len(entries))
    check(any(len(e) > 80 for e in entries),
          "clear: the wrapped line arrives as one entry wider than a row")

    cl.send("printf '\\033[3J'; seq 41 80; echo cleared-$((2+3))\r")
    check(cl.expect("cleared-5"), "clear: output after the clear is drawn")
    saw_reset = apply_msgs(cw, cw_buf, 5)
    check(saw_reset, "clear: a BACKLOG_RESET is broadcast on CSI 3 J")
    texts = entry_texts()
    check(bool(texts) and not any("W" in t for t in texts),
          "clear: no pre-clear entry survives the RESET in the shadow"
          " (%s)" % (texts[:3],))
    check(any(t.strip() == "41" for t in texts),
          "clear: the first post-clear row is a fresh line of its own"
          " (%s)" % (texts[:5],))
    cw.close()
    tymux("kill", NAME12)
    cl.wait()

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

    # input the shell never drains is capped: the client that pushes the
    # pty's write buffer past 1 MiB is detached instead of growing it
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
    for _ in range(40):  # 2.5 MiB in all, past the 1 MiB cap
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
