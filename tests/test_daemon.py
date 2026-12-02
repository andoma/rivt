#!/usr/bin/env python3
"""Integration test for rivtd: session lifecycle, attach/snapshot,
input/output, PTY resize, persistence across reconnect.
Usage: test_daemon.py <path-to-rivtd>"""
import os, re, socket, struct, subprocess, sys, tempfile, time

RIVTD = sys.argv[1]
PROTO_VERSION = 5
# control message types
HELLO, LIST, CREATE, ATTACH, DETACH, RESIZE, KILL = 1, 2, 3, 4, 5, 6, 7
SPLIT, CLOSE_PANE, NEW_WINDOW, CLOSE_WINDOW, FETCH_SCROLLBACK, UPGRADE = 8, 9, 10, 11, 12, 13
HELLO_OK, SESSION_LIST, SESSION_CREATED, ATTACH_OK = 64, 65, 66, 67
SESSION_CLOSED, PANE_EXITED, LAYOUT = 68, 69, 74
WINDOW_ADDED, WINDOW_CLOSED = 75, 76
UPLOAD_CHUNK, UPLOAD_DONE = 17, 77
CAP_UPLOAD = 1
PANE_OUT, PANE_IN, PANE_SNAPSHOT, PANE_SCROLLBACK = 0, 1, 2, 3
CCAP_X11 = 1
FWD_CHANNEL_MIN = 0xF000
FWD_OPEN, FWD_DATA, FWD_CLOSE = 16, 17, 18
FWD_KIND_X11 = 1

def fail(msg):
    print(f"FAIL: {msg}", file=sys.stderr)
    sys.exit(1)

def enc_str(s):
    b = s.encode()
    return struct.pack("<I", len(b)) + b

class Conn:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(path)
        self.s.settimeout(10)
        self.buf = b""
        self.seq = 0

    def send_input(self, pane, data):
        # v5: PANE_IN carries a u32 input seq ahead of the bytes.
        self.seq += 1
        self.frame(pane, PANE_IN, struct.pack("<I", self.seq) + data)

    def frame(self, channel, ftype, payload=b""):
        self.s.sendall(struct.pack("<IHH", len(payload), channel, ftype) + payload)

    def recv_frame(self):
        while True:
            if len(self.buf) >= 8:
                ln, ch, ty = struct.unpack("<IHH", self.buf[:8])
                if len(self.buf) >= 8 + ln:
                    payload = self.buf[8:8 + ln]
                    self.buf = self.buf[8 + ln:]
                    return ch, ty, payload
            data = self.s.recv(65536)
            if not data:
                fail("connection closed by daemon")
            self.buf += data

    def expect_control(self, want_type):
        # Pane output can legitimately interleave with control messages;
        # skip pane-channel frames while waiting.
        while True:
            ch, ty, payload = self.recv_frame()
            if ch != 0:
                continue
            if ty != want_type:
                fail(f"expected control {want_type}, got control type {ty}")
            return payload

    def hello(self, ccaps=None):
        if ccaps is None:
            self.frame(0, HELLO, struct.pack("<I", PROTO_VERSION))
        else:
            self.frame(0, HELLO, struct.pack("<II", PROTO_VERSION, ccaps))
        p = self.expect_control(HELLO_OK)
        self.caps = struct.unpack("<I", p[8:12])[0] if len(p) >= 12 else 0

    def collect_output(self, pane, needle, timeout=10):
        """Read frames until needle appears in the pane's output bytes."""
        out = b""
        deadline = time.time() + timeout
        while time.time() < deadline:
            ch, ty, payload = self.recv_frame()
            if ch == pane and ty == PANE_OUT:
                out += payload
                if needle in out:
                    return out
        fail(f"timeout waiting for {needle!r} in pane output")

    def expect_fwd(self, want_type, timeout=10):
        """Next frame on a forward channel, skipping everything else."""
        deadline = time.time() + timeout
        self.s.settimeout(timeout)
        while time.time() < deadline:
            ch, ty, payload = self.recv_frame()
            if ch >= FWD_CHANNEL_MIN:
                if ty != want_type:
                    fail(f"expected forward frame {want_type}, got {ty} on {ch:#x}")
                return ch, payload
        fail(f"timeout waiting for forward frame {want_type}")

def x11_connect(number):
    """An X client: the abstract socket Xlib tries first."""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect("\0/tmp/.X11-unix/X%d" % number)
    s.settimeout(10)
    return s

def x11_closed(s):
    try:
        return s.recv(1) == b""
    except (ConnectionResetError, BrokenPipeError):
        return True

def test_x11(tmp):
    """X11 forwarding: DISPLAY per session, one channel per X connection,
    close handshake, reuse, detach and refusal."""
    sock = os.path.join(tmp, "x11.sock")
    env = dict(os.environ, SHELL="/bin/sh", RIVT_SERVE_X11="1")
    env.pop("DISPLAY", None)
    daemon = subprocess.Popen([RIVTD, "--socket", sock], env=env)
    try:
        for _ in range(100):
            if os.path.exists(sock): break
            time.sleep(0.05)
        x = Conn(sock)
        x.hello(CCAP_X11)
        x.frame(0, CREATE, enc_str("x") + enc_str("") + struct.pack("<HH", 80, 24))
        sid, pane = struct.unpack("<II", x.expect_control(SESSION_CREATED)[:8])
        x.frame(0, ATTACH, struct.pack("<I", sid))
        x.expect_control(ATTACH_OK)
        x.send_input(pane, b"printf 'D=%s;A=%s;\\n' \"$DISPLAY\" \"${XAUTHORITY-unset}\"\n")
        out = x.collect_output(pane, b";A=unset;").decode(errors="replace")
        m = re.search(r"D=(:\d+);A=unset;", out)
        assert m, f"no DISPLAY (or XAUTHORITY leaked) in {out!r}"
        disp = m.group(1)
        assert disp.startswith(":") and int(disp[1:]) >= 10, f"DISPLAY {disp!r}"
        n = int(disp[1:])
        path = "/tmp/.X11-unix/X%d" % n
        if os.path.isdir("/tmp/.X11-unix"):
            assert os.stat(path).st_mode & 0o777 == 0o600, "display socket not 0600"

        # An X client connects and speaks first; bytes relay both ways.
        xc = x11_connect(n)
        xc.sendall(b"l\0\x0b\0\0\0\0\0\0\0\0\0")
        ch, p = x.expect_fwd(FWD_OPEN)
        assert p == bytes([FWD_KIND_X11]) and ch == FWD_CHANNEL_MIN, (ch, p)
        got = b""
        while len(got) < 12:
            ch2, p = x.expect_fwd(FWD_DATA)
            assert ch2 == ch
            got += p
        assert got == b"l\0\x0b\0\0\0\0\0\0\0\0\0"
        x.frame(ch, FWD_DATA, b"server-reply")
        assert xc.recv(64) == b"server-reply"

        # A second connection gets its own channel.
        xc2 = x11_connect(n)
        ch_b, _ = x.expect_fwd(FWD_OPEN)
        assert ch_b != ch, "second connection reused a live channel"

        # X client hangs up: daemon closes, we answer; channel is free.
        xc.close()
        ch3, _ = x.expect_fwd(FWD_CLOSE)
        assert ch3 == ch
        x.frame(ch, FWD_CLOSE)
        time.sleep(0.2)
        xc = x11_connect(n)
        ch4, _ = x.expect_fwd(FWD_OPEN)
        assert ch4 == ch, f"freed channel {ch:#x} not reused (got {ch4:#x})"

        # Client closes (local display gone): X client sees EOF, daemon answers.
        x.frame(ch4, FWD_CLOSE)
        ch5, _ = x.expect_fwd(FWD_CLOSE)
        assert ch5 == ch4
        assert x11_closed(xc), "X client not closed after client FWD_CLOSE"

        # Detach ends the session's X clients, like ssh -Y exiting.
        x.frame(0, DETACH, b"")
        ch6, _ = x.expect_fwd(FWD_CLOSE)
        assert ch6 == ch_b
        assert x11_closed(xc2), "X client survived detach"
        x.frame(ch_b, FWD_CLOSE)

        # Nobody attached with X11: refused at once.
        xc = x11_connect(n)
        assert x11_closed(xc), "X connection accepted with no forwarding client"
        # Attached, but without CCAP_X11: refused as well.
        y = Conn(sock)
        y.hello()
        y.frame(0, ATTACH, struct.pack("<I", sid))
        y.expect_control(ATTACH_OK)
        xc = x11_connect(n)
        assert x11_closed(xc), "X connection routed to a client without CCAP_X11"
        print(f"x11 ok: DISPLAY={disp}, relay, channel reuse, close both ways, "
              "detach, refusal")

        # Upgrade keeps the display number; shutdown removes the socket.
        y.frame(0, UPGRADE, b"")
        y.s.close()
        x.s.close()
        time.sleep(1.0)
        z = Conn(sock)
        z.hello(CCAP_X11)
        z.frame(0, ATTACH, struct.pack("<I", sid))
        z.expect_control(ATTACH_OK)
        xc = x11_connect(n)
        zch, _ = z.expect_fwd(FWD_OPEN)
        xc.close()
        print(f"x11 upgrade ok: :{n} served again")
        daemon.terminate()
        daemon.wait(timeout=5)
        assert not os.path.exists(path), "display socket left behind"
    finally:
        if daemon.poll() is None:
            daemon.terminate()  # lets it remove its display socket
            try:
                daemon.wait(timeout=5)
            except subprocess.TimeoutExpired:
                daemon.kill()
                daemon.wait()

def parse_layout(payload):
    sid, wid, cols, rows, n = struct.unpack("<IIHHI", payload[:16])
    panes = []
    for i in range(n):
        panes.append(struct.unpack("<IHHHH", payload[16 + i*16 - 4*i: 32 + i*16 - 4*i])
                     if False else struct.unpack("<IHHHH", payload[16 + i*12: 28 + i*12]))
    return sid, wid, cols, rows, panes  # pane = (id, x, y, cols, rows)

def parse_lines(body, p, nlines):
    """Decode nlines encoded Lines; returns (texts, new_offset)."""
    texts = []
    for _ in range(nlines):
        _wrapped, _zone, ncells = struct.unpack("<BIH", body[p:p+7]); p += 7
        row, got = [], 0
        while got < ncells:
            run, cp = struct.unpack("<HI", body[p:p+6]); p += 18  # run + cell
            row += [chr(cp) if 32 <= cp < 0x110000 else " " ] * run
            got += run
        texts.append("".join(row).rstrip())
    return texts, p

def parse_snapshot(blob):
    """Returns (grid_text, scrollback_texts, omitted)."""
    magic, ver = struct.unpack("<IB", blob[:5])
    assert magic == 0x504E5352 and ver == 1, "bad snapshot header"
    off = 5
    grid, sb, omitted, rows = [], [], 0, 0
    while off < len(blob):
        tag = blob[off]; slen = struct.unpack("<I", blob[off+1:off+5])[0]
        body, off = blob[off+5:off+5+slen], off + 5 + slen
        if tag == 1:  # GEOM
            _, rows = struct.unpack("<HH", body[:4])
        elif tag == 2:  # GRID_MAIN
            grid, _ = parse_lines(body, 0, rows)
        elif tag == 4:  # SCROLLBACK
            inc, omitted = struct.unpack("<II", body[:8])
            sb, _ = parse_lines(body, 8, inc)
    return "\n".join(grid), sb, omitted

def snapshot_text(blob):
    return parse_snapshot(blob)[0]

def main():
    tmp = tempfile.mkdtemp()
    sock = os.path.join(tmp, "daemon.sock")
    env = dict(os.environ, SHELL="/bin/sh")
    daemon = subprocess.Popen([RIVTD, "--socket", sock], env=env)
    try:
        for _ in range(100):
            if os.path.exists(sock): break
            time.sleep(0.05)
        else:
            fail("socket never appeared")

        # --- create + attach + echo roundtrip ---
        a = Conn(sock)
        a.hello()

        # --- paste upload: chunked, saved privately next to the socket ---
        assert a.caps & CAP_UPLOAD, f"daemon caps {a.caps:#x} lack CAP_UPLOAD"
        blob = os.urandom(2500 * 1024)
        chunk = 1 << 20
        for off in range(0, len(blob), chunk):
            final = off + chunk >= len(blob)
            a.frame(0, UPLOAD_CHUNK, struct.pack("<IB", 7, final) + enc_str("PNG")
                    + blob[off:off + chunk])
        p = a.expect_control(UPLOAD_DONE)
        uid, plen = struct.unpack("<II", p[:8])
        path = p[8:8 + plen].decode()
        assert uid == 7 and path, f"upload failed: {p!r}"
        assert os.path.dirname(path) == os.path.join(tmp, "paste"), path
        assert path.endswith(".png"), path
        with open(path, "rb") as f:
            assert f.read() == blob, "uploaded bytes differ"
        assert os.stat(path).st_mode & 0o777 == 0o600
        assert os.stat(os.path.dirname(path)).st_mode & 0o777 == 0o700
        print(f"upload ok: {len(blob)} bytes in 3 chunks -> {path}")
        a.frame(0, CREATE, enc_str("t1") + enc_str("") + struct.pack("<HH", 80, 24))
        p = a.expect_control(SESSION_CREATED)
        sid, pane = struct.unpack("<II", p[:8])
        assert pane != 0, "session creation failed"

        a.frame(0, ATTACH, struct.pack("<I", sid))
        p = a.expect_control(ATTACH_OK)
        (rsid,) = struct.unpack("<I", p[:4])
        assert rsid == sid
        wsid, wid1 = struct.unpack("<II", a.expect_control(WINDOW_ADDED)[:8])
        assert wsid == sid
        _, lwid, lcols, lrows, lpanes = parse_layout(a.expect_control(LAYOUT))
        assert lwid == wid1 and (lcols, lrows) == (80, 24) and len(lpanes) == 1
        assert lpanes[0][0] == pane and lpanes[0][3] == 80 and lpanes[0][4] == 24
        ch, ty, snap = a.recv_frame()
        assert ch == pane and ty == PANE_SNAPSHOT and len(snap) > 100
        print(f"attach ok: session {sid} pane {pane}, snapshot {len(snap)} bytes")

        a.send_input(pane, b"printf 'OUT:%s\\n' rivt_marker_123\n")
        a.collect_output(pane, b"OUT:rivt_marker_123")
        print("echo roundtrip ok")

        # --- session resize relayouts and reaches the PTY ---
        a.frame(0, RESIZE, struct.pack("<HH", 100, 30))
        _, _, lcols, lrows, lpanes = parse_layout(a.expect_control(LAYOUT))
        assert (lcols, lrows) == (100, 30) and lpanes[0][3:] == (100, 30)
        a.send_input(pane, b"stty size\n")
        a.collect_output(pane, b"30 100")
        print("resize ok (stty reports 30 100)")

        # --- resize storm: a drag's worth of events must coalesce ---
        t0 = time.time()
        for i in range(200):
            a.frame(0, RESIZE, struct.pack("<HH", 80 + (i % 40), 20 + (i % 15)))
        a.frame(0, RESIZE, struct.pack("<HH", 100, 30))
        a.send_input(pane, b"stty size\n")
        a.collect_output(pane, b"30 100")
        elapsed = time.time() - t0
        assert elapsed < 5, f"resize storm took {elapsed:.1f}s"
        print(f"resize storm ok: 201 resizes settled in {elapsed:.2f}s")

        # --- split: two panes side by side, both usable ---
        a.frame(0, SPLIT, struct.pack("<IB", pane, 0))
        _, _, _, _, lpanes = parse_layout(a.expect_control(LAYOUT))
        assert len(lpanes) == 2, f"expected 2 panes, got {lpanes}"
        pane2 = [g[0] for g in lpanes if g[0] != pane][0]
        widths = sorted(g[3] for g in lpanes)
        assert sum(widths) + 1 == 100, f"widths {widths} + divider != 100"
        a.send_input(pane2, b"printf 'P2:%s\\n' works\n")
        a.collect_output(pane2, b"P2:works")
        # first pane sees the narrower grid
        a.send_input(pane, b"stty size\n")
        a.collect_output(pane, str(lpanes[0][4]).encode() + b" " + str(lpanes[0][3]).encode())
        print(f"split ok: panes {pane},{pane2} widths {widths}")

        # --- close the split pane: layout collapses back ---
        a.frame(0, CLOSE_PANE, struct.pack("<I", pane2))
        got_exit, got_layout = False, False
        deadline = time.time() + 10
        while not (got_exit and got_layout) and time.time() < deadline:
            ch, ty, payload = a.recv_frame()
            if ch == 0 and ty == PANE_EXITED:
                got_exit = True
            if ch == 0 and ty == LAYOUT:
                _, _, _, _, lp = parse_layout(payload)
                if len(lp) == 1 and lp[0][3:] == (100, 30):
                    got_layout = True
        assert got_exit and got_layout
        print("close-pane ok: layout collapsed to full grid")

        # --- windows: new tab, use it, close it ---
        a.frame(0, NEW_WINDOW, b"")
        wsid, wid2 = struct.unpack("<II", a.expect_control(WINDOW_ADDED)[:8])
        _, lwid, _, _, lpanes = parse_layout(a.expect_control(LAYOUT))
        assert lwid == wid2 and wid2 != wid1 and len(lpanes) == 1
        pane3 = lpanes[0][0]
        a.send_input(pane3, b"printf 'W2:%s\\n' hello\n")
        a.collect_output(pane3, b"W2:hello")
        a.frame(0, CLOSE_WINDOW, struct.pack("<I", wid2))
        p = a.expect_control(WINDOW_CLOSED)
        _, cwid = struct.unpack("<II", p[:8])
        assert cwid == wid2
        print(f"windows ok: added {wid2}, pane {pane3} usable, closed")

        # --- push the marker beyond the snapshot tail with 2500 lines ---
        a.send_input(pane, b"seq 1 2500\n")
        a.collect_output(pane, b"\r\n2500", timeout=30)
        time.sleep(0.3)

        # --- persistence: reconnect; deep history only via lazy fetch ---
        a.s.close()
        time.sleep(0.2)
        b = Conn(sock)
        b.hello()
        b.frame(0, LIST, b"")
        p = b.expect_control(SESSION_LIST)
        (n,) = struct.unpack("<I", p[:4])
        assert n == 1, f"expected 1 session after reconnect, got {n}"

        b.frame(0, ATTACH, struct.pack("<I", sid))
        b.expect_control(ATTACH_OK)
        b.expect_control(WINDOW_ADDED)
        b.expect_control(LAYOUT)
        ch, ty, snap = b.recv_frame()
        assert ty == PANE_SNAPSHOT
        grid, sb, omitted = parse_snapshot(snap)
        joined = grid + "\n" + "\n".join(sb)
        assert "OUT:rivt_marker_123" not in joined, "marker should be beyond snapshot tail"
        assert omitted > 0, "expected omitted history"
        print(f"persistence ok: snapshot holds {len(sb)} lines, {omitted} older on daemon")

        # --- lazy fetch: walk history backward until the marker appears ---
        def fetch_until_marker(conn, pane_id, end):
            for _ in range(20):
                conn.frame(0, FETCH_SCROLLBACK, struct.pack("<III", pane_id, end, 500))
                while True:
                    ch, ty, payload = conn.recv_frame()
                    if ch == pane_id and ty == PANE_SCROLLBACK:
                        break
                start, n = struct.unpack("<II", payload[:8])
                texts, _ = parse_lines(payload, 8, n)
                assert start + n == end, f"gap: start={start} n={n} end={end}"
                if any("OUT:rivt_marker_123" in t for t in texts):
                    return True
                if n == 0 or start == 0:
                    return False
                end = start
            return False

        assert fetch_until_marker(b, pane, omitted), "marker not found in fetched history"
        print("lazy fetch ok: marker recovered from history")

        # --- upgrade: daemon re-execs, same pid, sessions + fds survive ---
        pid_before = daemon.pid
        b.frame(0, UPGRADE, b"")
        b.s.close()
        time.sleep(1.0)
        assert daemon.poll() is None, "daemon died during upgrade"
        assert daemon.pid == pid_before

        c = Conn(sock)
        c.hello()
        c.frame(0, LIST, b"")
        p = c.expect_control(SESSION_LIST)
        (n,) = struct.unpack("<I", p[:4])
        assert n == 1, f"expected 1 session after upgrade, got {n}"
        c.frame(0, ATTACH, struct.pack("<I", sid))
        c.expect_control(ATTACH_OK)
        wsid, wid = struct.unpack("<II", c.expect_control(WINDOW_ADDED)[:8])
        assert wid == wid1, "window id changed across upgrade"
        _, _, lcols, lrows, lpanes = parse_layout(c.expect_control(LAYOUT))
        assert (lcols, lrows) == (100, 30) and lpanes[0][0] == pane
        ch, ty, snap = c.recv_frame()
        assert ty == PANE_SNAPSHOT
        _, _, omitted2 = parse_snapshot(snap)
        assert omitted2 > 0
        # The shell is the same process on the same PTY: still interactive.
        c.send_input(pane, b"printf 'ALIVE:%s\\n' yes\n")
        c.collect_output(pane, b"ALIVE:yes")
        # Full history survived the exec: the deep marker is still there.
        assert fetch_until_marker(c, pane, omitted2), "history lost across upgrade"
        c.s.close()
        print(f"upgrade ok: pid {pid_before} unchanged, shell alive, history intact")

        b = Conn(sock)
        b.hello()
        b.frame(0, ATTACH, struct.pack("<I", sid))
        b.expect_control(ATTACH_OK)
        b.expect_control(WINDOW_ADDED)
        b.expect_control(LAYOUT)
        b.recv_frame()

        # --- shell exit closes pane and session ---
        b.send_input(pane, b"exit\n")
        seen = set()
        deadline = time.time() + 10
        while (PANE_EXITED not in seen or SESSION_CLOSED not in seen) and time.time() < deadline:
            ch, ty, payload = b.recv_frame()
            if ch == 0:
                seen.add(ty)
        assert PANE_EXITED in seen and SESSION_CLOSED in seen
        print("exit ok: PaneExited + SessionClosed delivered")

        daemon.terminate()
        assert daemon.wait(timeout=5) in (0, -15)
        test_x11(tmp)
        print("ALL DAEMON TESTS PASSED")
    finally:
        if daemon.poll() is None:
            daemon.kill()
            daemon.wait()

if __name__ == "__main__":
    main()
