"""Unit tests for ui/orchid_ui.py. Run: python3 -m unittest discover -s ui"""

import http.client
import json
import os
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

import orchid_ui

HERE = Path(__file__).resolve().parent

SNAPSHOT = {
    "generated_at": "2026-12-09T20:25:20.456Z",
    "analysis": {"state": "OK", "moisture_pct": 41.0, "reason": "dry in 3.0 days"},
    "soil": {"at": "2026-12-09T20:25:10.000Z", "status": "OK", "volts": 2.0},
    "climate": {"at": None, "status": None, "temp_c": None},
    "dropped": 0,
}


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class ReadStatus(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.tmp.name, orchid_ui.STATUS_FILE)

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, data, age_s=0.0):
        with open(self.path, "wb") as f:
            f.write(data)
        t = time.time() - age_s
        os.utime(self.path, (t, t))

    def test_fresh(self):
        self.write(json.dumps(SNAPSHOT).encode(), age_s=5)
        s = orchid_ui.read_status(self.path, time.time())
        self.assertFalse(s["hub_stale"])
        self.assertIsNone(s["stale_why"])
        self.assertAlmostEqual(s["snapshot_age_s"], 5, delta=1)
        self.assertEqual(s["analysis"]["state"], "OK")

    def test_old(self):
        self.write(json.dumps(SNAPSHOT).encode(), age_s=orchid_ui.STALE_S + 10)
        s = orchid_ui.read_status(self.path, time.time())
        self.assertTrue(s["hub_stale"])
        self.assertEqual(s["stale_why"], "old")
        self.assertEqual(s["analysis"]["state"], "OK")  # last values kept, flagged

    def test_missing(self):
        s = orchid_ui.read_status(self.path, time.time())
        self.assertEqual((s["hub_stale"], s["stale_why"], s["snapshot_age_s"]),
                         (True, "missing", None))

    def test_truncated(self):
        self.write(json.dumps(SNAPSHOT).encode()[:40])
        s = orchid_ui.read_status(self.path, time.time())
        self.assertEqual((s["hub_stale"], s["stale_why"]), (True, "malformed"))
        self.assertNotIn("analysis", s)

    def test_empty_and_not_an_object(self):
        for data in (b"", b"[1, 2]", b"\xff\xfe"):
            self.write(data)
            s = orchid_ui.read_status(self.path, time.time())
            self.assertEqual(s["stale_why"], "malformed", data)

    def test_nan_refused(self):
        # The hub writes null for unknown values; a bare NaN is not JSON.
        self.write(b'{"analysis": {"k": NaN}}')
        self.assertEqual(orchid_ui.read_status(self.path, time.time())["stale_why"], "malformed")

    def test_too_big(self):
        self.write(b" " * (orchid_ui.STATUS_READ_MAX + 1))
        self.assertEqual(orchid_ui.read_status(self.path, time.time())["stale_why"], "too_big")


class StaticPath(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.static = root / "static"
        self.static.mkdir()
        (self.static / "index.html").write_text("<p>hi</p>")
        (self.static / "app.js").write_text("1;")
        (root / "secret.txt").write_text("no")
        os.symlink(root / "secret.txt", self.static / "link.txt")

    def tearDown(self):
        self.tmp.cleanup()

    def test_served(self):
        self.assertEqual(orchid_ui.static_path(self.static, "/").name, "index.html")
        self.assertEqual(orchid_ui.static_path(self.static, "/app.js").name, "app.js")

    def test_refused(self):
        for p in ("/../secret.txt", "/a/../../secret.txt", "/%2e%2e/secret.txt", "//etc/passwd",
                  "/link.txt", "/nope.js", "/x\0y", "/.."):
            self.assertIsNone(orchid_ui.static_path(self.static, p), p)


class HeartbeatTest(unittest.TestCase):
    def test_beats_on_a_pipe(self):
        r, w = os.pipe()
        try:
            hb = orchid_ui.Heartbeat(fd=w)
            self.assertTrue(hb.on)
            self.assertFalse(os.get_blocking(w))
            hb.maybe_beat(1000.0)
            hb.maybe_beat(1001.0)  # within HEARTBEAT_S: no second beat
            hb.maybe_beat(1000.0 + orchid_ui.HEARTBEAT_S)
            self.assertEqual(os.read(r, 16), b"hh")
        finally:
            os.close(r)
            os.close(w)

    def test_off_without_a_pipe(self):
        with tempfile.TemporaryFile() as f:
            hb = orchid_ui.Heartbeat(fd=f.fileno())
            self.assertFalse(hb.on)
            hb.beat()  # harmless
            self.assertEqual(os.fstat(f.fileno()).st_size, 0)

    def test_reader_gone_turns_beats_off(self):
        r, w = os.pipe()
        hb = orchid_ui.Heartbeat(fd=w)
        os.close(r)
        old = signal.signal(signal.SIGPIPE, signal.SIG_IGN)
        try:
            hb.beat()
            self.assertFalse(hb.on)
        finally:
            signal.signal(signal.SIGPIPE, old)
            os.close(w)


class ServerTest(unittest.TestCase):
    """The real handler on an ephemeral loopback port."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.status = os.path.join(self.tmp.name, orchid_ui.STATUS_FILE)
        self.server = orchid_ui.Server(("127.0.0.1", 0), self.status, orchid_ui.STATIC_DIR)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()
        self.tmp.cleanup()

    def get(self, path, method="GET"):
        c = http.client.HTTPConnection("127.0.0.1", self.server.server_address[1], timeout=5)
        try:
            c.request(method, path)
            r = c.getresponse()
            return r.status, r.getheader("Content-Type"), r.read()
        finally:
            c.close()

    def test_status(self):
        code, ctype, body = self.get("/api/status")
        self.assertEqual((code, ctype), (200, "application/json"))
        self.assertEqual(json.loads(body)["stale_why"], "missing")
        with open(self.status, "w") as f:
            json.dump(SNAPSHOT, f)
        code, _, body = self.get("/api/status?x=1")
        s = json.loads(body)
        self.assertEqual((code, s["hub_stale"], s["analysis"]["state"]), (200, False, "OK"))

    def test_page_and_assets(self):
        code, ctype, body = self.get("/")
        self.assertEqual((code, ctype), (200, "text/html; charset=utf-8"))
        self.assertIn(b"/app.js", body)
        self.assertEqual(self.get("/app.js")[:2], (200, "text/javascript; charset=utf-8"))
        self.assertEqual(self.get("/style.css")[:2], (200, "text/css; charset=utf-8"))

    def test_page_is_self_contained(self):
        # Nothing on the page may load from off the device.
        for f in orchid_ui.STATIC_DIR.iterdir():
            text = f.read_text()
            self.assertNotIn("http://", text, f.name)
            self.assertNotIn("https://", text, f.name)

    def test_refusals(self):
        self.assertEqual(self.get("/../orchid_ui.py")[0], 404)
        self.assertEqual(self.get("/nope")[0], 404)
        self.assertEqual(self.get("/api/status", method="POST")[0], 501)
        self.assertEqual(self.get("/", method="DELETE")[0], 501)


class ProcessTest(unittest.TestCase):
    """orchid_ui.py as the supervisor runs it: exit codes and heartbeat on fd 3."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    def spawn(self, *args, hb_w=None):
        preexec = None
        if hb_w is not None:
            def preexec():
                # Heartbeat pipe on fd 3, as src/supervisor/child.c sets it up.
                if hb_w == 3:
                    os.set_inheritable(3, True)
                else:
                    os.dup2(hb_w, 3)  # the new fd 3 is inheritable
        # close_fds=False: subprocess would otherwise close fd 3 after preexec_fn.
        # Python's own fds are close-on-exec, so nothing else leaks into the child.
        return subprocess.Popen([sys.executable, str(HERE / "orchid_ui.py"), *args],
                                stderr=subprocess.PIPE, close_fds=False, preexec_fn=preexec)

    def test_config_errors_exit_1(self):
        d = self.tmp.name
        for args in (["-d", "/nonexistent-orchid", "-s", d],
                     ["-d", d, "-s", "/nonexistent-orchid"],
                     ["-d", d, "-s", d, "-p", "0"],
                     ["-d", d, "-s", d, "-b", "203.0.113.1", "-p", str(free_port())],
                     ["-d", d],
                     ["--bogus"]):
            p = self.spawn(*args)
            _, err = p.communicate(timeout=10)
            self.assertEqual(p.returncode, 1, (args, err))
            self.assertIn(b"ERROR ui event=", err, args)

    def test_port_in_use_is_restartable(self):
        d = self.tmp.name
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            s.listen()
            p = self.spawn("-d", d, "-s", d, "-b", "127.0.0.1", "-p", str(s.getsockname()[1]))
            _, err = p.communicate(timeout=10)
        self.assertEqual(p.returncode, 2, err)

    def test_heartbeat_serve_and_sigterm(self):
        d = self.tmp.name
        port = free_port()
        r, w = os.pipe()
        try:
            p = self.spawn("-d", d, "-s", d, "-b", "127.0.0.1", "-p", str(port), hb_w=w)
            os.close(w)
            w = None
            # First heartbeat comes right away, before any request.
            ready, _, _ = select.select([r], [], [], 10)
            self.assertTrue(ready, "no heartbeat within 10 s")
            self.assertEqual(os.read(r, 1), b"h")
            code = None
            for _ in range(50):
                try:
                    c = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                    c.request("GET", "/api/status")
                    code = c.getresponse().status
                    c.close()
                    break
                except OSError:
                    time.sleep(0.1)
            self.assertEqual(code, 200)
            p.send_signal(signal.SIGTERM)
            _, err = p.communicate(timeout=10)
            self.assertEqual(p.returncode, 0, err)
            self.assertIn(b"event=stop signal=15", err)
        finally:
            os.close(r)
            if w is not None:
                os.close(w)


if __name__ == "__main__":
    unittest.main()
