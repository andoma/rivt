#!/usr/bin/env python3
"""Integration test for rivtd: session lifecycle, attach/snapshot,
input/output, PTY resize, persistence across reconnect.
Usage: test_daemon.py <path-to-rivtd>"""
import os, socket, struct, subprocess, sys, tempfile, time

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

    def hello(self):
        self.frame(0, HELLO, struct.pack("<I", PROTO_VERSION))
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
        print("ALL DAEMON TESTS PASSED")
    finally:
        if daemon.poll() is None:
            daemon.kill()
            daemon.wait()

if __name__ == "__main__":
    main()
