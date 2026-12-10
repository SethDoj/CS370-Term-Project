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
import zlib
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


def csv_row(fields):
    """One row as csvlog_append writes it: fields, ',', CRC-32 in 8 uppercase hex, '\\n'.
    (tests/test_ui.sh checks the same rows written by the real C hub.)"""
    body = fields.encode()
    return body + b"," + f"{zlib.crc32(body):08X}".encode() + b"\n"


def stamp(t):
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t)) + ".123Z"


NOW = 1765310400  # a whole hour, so bucket edges are easy to reason about
CAL = (1.40, 2.60)


class HistoryTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, name, data):
        with open(os.path.join(self.dir, name), "wb") as f:
            f.write(data)

    def soil(self, t, status, volts, crc_ok=True):
        row = csv_row(f"{stamp(t)},1,1,{status},13000,{volts},16")
        if not crc_ok:
            row = row.replace(b",16,", b",15,")  # value changed after sealing
        return row

    def test_buckets_and_filters(self):
        self.write("soil.csv", b"".join([
            b"recv_time_utc,hub_seq,src_seq,status,raw_median,volts,n_ok,crc32\n",
            self.soil(NOW - 25 * 3600, "OK", "0.5000"),  # outside 24 h
            self.soil(NOW - 2 * 3600, "PARTIAL", "1.4000"),  # PARTIAL counts
            self.soil(NOW - 90, "OK", "2.0000"),
            self.soil(NOW - 60, "IO_ERR", ""),  # status: skipped
            self.soil(NOW - 60, "OUT_OF_RANGE", "9.0000"),  # status: skipped
            self.soil(NOW - 60, "OK", "0.0000", crc_ok=False),  # bad CRC: skipped
            csv_row(f"{stamp(NOW - 60)},1,1,OK,{'0' * 250},0.0000,16"),  # over 256 bytes
            self.soil(NOW - 30, "OK", "2.2000"),
            self.soil(NOW - 20, "OK", "0.0000")[:-1],  # torn: no '\n'
        ]))
        self.write("climate.csv", b"".join([
            b"recv_time_utc,hub_seq,src_seq,status,temp_c,rh_pct,raw_t,raw_rh,crc32\n",
            csv_row(f"{stamp(NOW - 45)},1,1,OK,25.00,50.00,0x6666,0x8000"),
            csv_row(f"{stamp(NOW - 40)},2,2,OK,25.00,nan,0x6666,0x8000"),  # not finite
            csv_row(f"{stamp(NOW - 35)},3,3,CRC_ERR,,,0x6666,0x8000"),
        ]))
        h = orchid_ui.history(self.dir, 24, NOW, CAL)
        self.assertEqual((h["hours"], h["bucket_s"], len(h["t"])), (24, 600, 144))
        self.assertEqual(h["t"][-1], NOW)  # current bucket [NOW, NOW + 600)
        last = len(h["t"]) - 2  # the bucket [NOW - 600, NOW)
        self.assertEqual(h["soil_v"][last], 2.1)  # mean of 2.0 and 2.2 only
        self.assertEqual(h["moisture_pct"][last], 41.7)  # (2.6 - 2.1) / 1.2
        two_h = h["t"].index(NOW - 2 * 3600)
        self.assertEqual(h["moisture_pct"][two_h], 100.0)  # 1.40 V = wet; clamped
        self.assertEqual(sum(v is not None for v in h["soil_v"]), 2)
        self.assertEqual((h["temp_c"][last], h["rh_pct"][last]), (25.0, 50.0))
        self.assertAlmostEqual(h["vpd_kpa"][last], 1.584, places=3)
        self.assertEqual(sum(v is not None for v in h["temp_c"]), 1)

    def test_week_is_hourly(self):
        self.write("soil.csv", self.soil(NOW - 6 * 86400, "OK", "2.0000"))
        h = orchid_ui.history(self.dir, 168, NOW, CAL)
        self.assertEqual((h["bucket_s"], len(h["t"])), (3600, 168))
        self.assertEqual(sum(v is not None for v in h["moisture_pct"]), 1)

    def test_no_calibration_no_moisture(self):
        self.write("soil.csv", self.soil(NOW - 90, "OK", "2.0000"))
        h = orchid_ui.history(self.dir, 24, NOW, None)
        self.assertEqual(sum(v is not None for v in h["soil_v"]), 1)
        self.assertTrue(all(v is None for v in h["moisture_pct"]))

    def test_missing_files_are_empty(self):
        h = orchid_ui.history(self.dir, 24, NOW, CAL)
        self.assertEqual(len(h["t"]), 144)
        for k in ("soil_v", "moisture_pct", "temp_c", "rh_pct", "vpd_kpa"):
            self.assertTrue(all(v is None for v in h[k]), k)

    def test_reads_only_the_tail(self):
        # Far more old data than the 1 h tail: the read starts mid-file and
        # still finds the recent row.
        old = self.soil(NOW - 50 * 3600, "OK", "1.0000")
        self.write("soil.csv", old * (3 * orchid_ui.ROWS_PER_HOUR * orchid_ui.CSV_ROW_MAX // len(old))
                   + self.soil(NOW - 90, "OK", "2.0000"))
        h = orchid_ui.history(self.dir, 1, NOW, CAL)
        self.assertEqual([v for v in h["soil_v"] if v is not None], [2.0])

    def test_row_ok_and_parse_time(self):
        # A body whose CRC has a hex letter, so lowercasing it changes the row.
        body = next(b for b in ("a,b", "a,c", "a,d", "a,e", "a,f")
                    if any(ch in "ABCDEF" for ch in f"{zlib.crc32(b.encode()):08X}"))
        good = csv_row(body)[:-1]
        self.assertTrue(orchid_ui.row_ok(good))
        self.assertFalse(orchid_ui.row_ok(good[:-8] + good[-8:].lower()))  # hex must be uppercase
        self.assertFalse(orchid_ui.row_ok(b"a,b,00000000"))
        self.assertFalse(orchid_ui.row_ok(b"short"))
        self.assertEqual(orchid_ui.parse_time("1970-01-01T01:00:00.000Z"), 3600)
        self.assertEqual(orchid_ui.parse_time("1970-01-01T01:00:00Z"), 3600)
        for bad in ("", "1970-01-01 01:00:00.000Z", "1970-01-01T01:00:00+00:00", "x" * 24):
            self.assertIsNone(orchid_ui.parse_time(bad), bad)

    def test_soil_cal(self):
        cfg = lambda w, d: {"config": {"v_wet": w, "v_dry": d}}  # noqa: E731
        self.assertEqual(orchid_ui.soil_cal(cfg(1.4, 2.6)), (1.4, 2.6))
        for snap in (cfg(2.6, 1.4), cfg(1.4, 1.4), cfg(None, 2.6), cfg("1.4", 2.6), {}, {"config": 3}):
            self.assertIsNone(orchid_ui.soil_cal(snap), snap)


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
        self.server = orchid_ui.Server(("127.0.0.1", 0), self.tmp.name, self.status,
                                       orchid_ui.STATIC_DIR)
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

    def test_history_endpoint(self):
        code, ctype, body = self.get("/api/history")
        h = json.loads(body)
        self.assertEqual((code, ctype, h["hours"], len(h["t"])), (200, "application/json", 24, 144))
        self.assertIsNone(h["water_at_pct"])  # no snapshot yet
        with open(self.status, "w") as f:
            json.dump(dict(SNAPSHOT, config={"v_wet": 1.4, "v_dry": 2.6, "water_at_pct": 20.0}), f)
        code, _, body = self.get("/api/history?hours=168")
        h = json.loads(body)
        self.assertEqual((code, h["bucket_s"], len(h["t"]), h["water_at_pct"]), (200, 3600, 168, 20.0))
        for bad in ("0", "169", "abc", "-1", "1.5", "%C2%B2"):
            self.assertEqual(self.get("/api/history?hours=" + bad)[0], 400, bad)

    def test_page_and_assets(self):
        code, ctype, body = self.get("/")
        self.assertEqual((code, ctype), (200, "text/html; charset=utf-8"))
        self.assertIn(b"/app.js", body)
        self.assertEqual(self.get("/app.js")[:2], (200, "text/javascript; charset=utf-8"))
        self.assertEqual(self.get("/style.css")[:2], (200, "text/css; charset=utf-8"))

    def test_page_is_self_contained(self):
        # Nothing on the page may load from off the device. The one URL-shaped
        # string allowed is the SVG XML namespace name, which is an identifier
        # passed to createElementNS and is never fetched.
        for f in orchid_ui.STATIC_DIR.iterdir():
            text = f.read_text().replace('"http://www.w3.org/2000/svg"', "")
            self.assertNotIn("http://", text, f.name)
            self.assertNotIn("https://", text, f.name)
            # Protocol-relative ("//host/x") loads leave the device too.
            self.assertNotRegex(text, r"""(src|href)\s*=\s*["']//|url\(\s*["']?//""", f.name)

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
