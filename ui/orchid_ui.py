#!/usr/bin/env python3
"""orchid_ui: read-only LAN status page for Orchid Sitter.

Serves ui/static/ and two read-only endpoints:
  GET /api/status          the hub's status.json (hub_write_snapshot in
                           src/hub/hub_core.c) plus how old it is
  GET /api/history?hours=N bucketed means from the hub's CSV files (N <= 168)
The UI and the hub share nothing but files, so the hub never waits on the UI.

Supervised child (CLAUDE.md "Child contract"):
  - fd 3, if it is a pipe, gets one b"h" per HEARTBEAT_S from the main loop.
  - Exit 0 on SIGTERM/SIGINT; 1 on a configuration error; 2 on anything else.
  - Dies with the supervisor: the supervisor sets PR_SET_PDEATHSIG(SIGTERM)
    before exec (src/supervisor/child.c) and it survives exec. It is not
    repeated here: ctypes would pull in libffi, which holds an extra fd open.

Python standard library only. No outbound connections, and nothing in the
page is fetched from outside the LAN.
"""

import argparse
import calendar
import errno
import http.server
import json
import math
import os
import signal
import stat
import sys
import time
import zlib
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

EXIT_CLEAN, EXIT_CONFIG, EXIT_RESTART = 0, 1, 2
HEARTBEAT_FD = 3
HEARTBEAT_S = 5
LOOP_TIMEOUT_S = 1.0  # main loop wakes at least this often to beat and check for stop
STALE_S = 60  # the hub rewrites status.json every 10 s; older than this = hub not reporting
STATUS_FILE = "status.json"
STATUS_READ_MAX = 64 * 1024  # the hub's snapshot is at most 4 KiB
STATIC_DIR = Path(__file__).resolve().parent / "static"

CONTENT_TYPES = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".svg": "image/svg+xml",
    ".ico": "image/x-icon",
}


def log(level, msg):
    """One line on stderr, the same shape as src/common/log.c."""
    now = time.time()
    stamp = time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(now))
    line = f"{stamp}.{int(now * 1000) % 1000:03d}Z {level} ui {msg}\n"
    try:
        sys.stderr.write(line)
        sys.stderr.flush()
    except (OSError, ValueError):
        pass  # logging must never fail its caller


class Heartbeat:
    """Heartbeats to the supervisor on fd 3, as child_init/child_heartbeat do in C."""

    def __init__(self, fd=HEARTBEAT_FD):
        self.fd = fd
        self.on = False
        self.last = 0.0
        try:
            is_fifo = stat.S_ISFIFO(os.fstat(fd).st_mode)
        except OSError:
            return  # not supervised: no heartbeat pipe
        if not is_fifo:
            return
        self.on = True
        try:
            os.set_blocking(fd, False)  # a full pipe means a stuck supervisor: drop beats
        except OSError as e:
            log("WARN", f"event=heartbeat_nonblock_failed err={e.strerror}")
        try:
            os.set_inheritable(fd, False)  # keep the pipe out of anything we exec
        except OSError as e:
            log("WARN", f"event=heartbeat_cloexec_failed err={e.strerror}")

    def beat(self):
        if not self.on:
            return
        try:
            os.write(self.fd, b"h")
        except BlockingIOError:
            pass
        except OSError as e:
            log("WARN", f"event=heartbeat_lost err={e.strerror}")
            self.on = False

    def maybe_beat(self, now):
        if now - self.last >= HEARTBEAT_S:
            self.beat()
            self.last = now


def check_parent():
    """Warn if started orphaned (the supervisor died before we got going)."""
    if os.getppid() == 1:
        log("WARN", "event=orphaned_at_start")


def _no_nan(name):
    raise ValueError(f"non-JSON constant {name}")


def read_status(path, now):
    """The hub's snapshot plus snapshot_age_s, hub_stale and stale_why.

    A missing, unreadable, oversized or malformed file is not an error: it is
    reported as hub_stale with the reason, and the page shows "hub not reporting".
    """
    try:
        with open(path, "rb") as f:
            mtime = os.fstat(f.fileno()).st_mtime
            raw = f.read(STATUS_READ_MAX + 1)
    except FileNotFoundError:
        return {"hub_stale": True, "snapshot_age_s": None, "stale_why": "missing"}
    except OSError as e:
        return {"hub_stale": True, "snapshot_age_s": None, "stale_why": f"unreadable: {e.strerror}"}
    if len(raw) > STATUS_READ_MAX:
        return {"hub_stale": True, "snapshot_age_s": None, "stale_why": "too_big"}
    try:
        snap = json.loads(raw.decode("utf-8"), parse_constant=_no_nan)
    except ValueError:  # includes JSONDecodeError and UnicodeDecodeError
        return {"hub_stale": True, "snapshot_age_s": None, "stale_why": "malformed"}
    if not isinstance(snap, dict):
        return {"hub_stale": True, "snapshot_age_s": None, "stale_why": "malformed"}
    age = max(0.0, now - mtime)
    snap["snapshot_age_s"] = round(age, 1)
    snap["hub_stale"] = age > STALE_S
    snap["stale_why"] = "old" if age > STALE_S else None
    return snap


# --- History: the hub's CSV files, read the way src/analysis/analysis_load.c reads them.

CLIMATE_FILE = "climate.csv"  # HUB_CLIMATE_FILE in src/hub/hub_core.h
SOIL_FILE = "soil.csv"  # HUB_SOIL_FILE
CSV_ROW_MAX = 256  # src/common/csvlog.h; longer lines are not rows the hub wrote
ROWS_PER_HOUR = 120  # climate: one row per 30 s (soil is half that)
HISTORY_MAX_HOURS = 168  # ANALYSIS_HOURS: the window the analysis itself uses
FINE_BUCKET_S = 600  # 10 min buckets up to FINE_MAX_HOURS, hourly beyond
FINE_MAX_HOURS = 48
GOOD_STATUS = ("OK", "PARTIAL")
HEX_UPPER = frozenset(b"0123456789ABCDEF")


def row_ok(line):
    """csvlog_row_ok (src/common/csvlog.c) for one line without its '\\n':
    the fields, a comma, then CRC-32 (IEEE, as zlib) of the fields in 8
    uppercase hex digits."""
    if len(line) < 10 or line[-9] != ord(","):
        return False
    crc = line[-8:]
    if not HEX_UPPER.issuperset(crc):
        return False
    return int(crc, 16) == zlib.crc32(line[:-9])


def parse_time(s):
    """'2026-10-28T18:00:00.123Z' -> unix seconds, or None (parse_time in
    analysis_load.c: seconds precision, then '.' or 'Z')."""
    if (len(s) < 20 or s[4] != "-" or s[7] != "-" or s[10] != "T" or s[13] != ":"
            or s[16] != ":" or s[19] not in ".Z"):
        return None
    try:
        parts = tuple(int(s[a:b]) for a, b in ((0, 4), (5, 7), (8, 10), (11, 13), (14, 16), (17, 19)))
    except ValueError:
        return None
    return calendar.timegm(parts + (0, 0, 0))


def parse_value(s):
    """A finite float, or None (parse_double in analysis_load.c, minus nan/inf)."""
    try:
        v = float(s)
    except ValueError:
        return None
    return v if math.isfinite(v) else None


def good_rows(path, hours):
    """(unix_time, fields) for each good row in roughly the last `hours` of path.

    Good: complete line, CRC valid, status OK or PARTIAL, parseable time.
    Only the file's tail is read. A missing file is no history. The first line
    of a mid-file tail and a last line with no '\\n' (torn by a crash) are
    skipped, as in analysis_load.c.
    """
    tail = (hours + 1) * ROWS_PER_HOUR * CSV_ROW_MAX
    try:
        with open(path, "rb") as f:
            size = os.fstat(f.fileno()).st_size
            off = max(0, size - tail)
            f.seek(off)
            data = f.read(size - off)
    except FileNotFoundError:
        return
    lines = data.split(b"\n")
    lines.pop()  # after the last '\n': empty, or a torn row
    if off > 0 and lines:
        lines.pop(0)  # started mid-file: partial
    for line in lines:
        if len(line) > CSV_ROW_MAX or not row_ok(line):
            continue  # header, or a row the hub's repair would have cut
        fields = line[:-9].decode("ascii", "replace").split(",")
        if len(fields) < 4 or fields[3] not in GOOD_STATUS:
            continue
        t = parse_time(fields[0])
        if t is not None:
            yield t, fields


def vpd_kpa(temp_c, rh_pct):
    """Tetens, exactly as vpd_kpa in src/analysis/analysis.c."""
    svp = 0.6108 * math.exp(17.27 * temp_c / (temp_c + 237.3))
    return svp * (1.0 - rh_pct / 100.0)


def moisture_pct(volts, v_wet, v_dry):
    """analysis_moisture in src/analysis/analysis.c: linear, clamped 0-100."""
    m = 100.0 * (v_dry - volts) / (v_dry - v_wet)
    return min(100.0, max(0.0, m))


def soil_cal(snapshot):
    """(v_wet, v_dry) from the hub's snapshot config, or None if absent or unusable."""
    cfg = snapshot.get("config") if isinstance(snapshot, dict) else None
    if not isinstance(cfg, dict):
        return None
    wet, dry = cfg.get("v_wet"), cfg.get("v_dry")
    if not all(isinstance(v, (int, float)) and math.isfinite(v) for v in (wet, dry)) or dry <= wet:
        return None
    return float(wet), float(dry)


def history(data_dir, hours, now, cal):
    """Bucketed means of the last `hours` (1..HISTORY_MAX_HOURS) ending at now.

    Returns parallel arrays, one entry per bucket (null = no good reading in
    it). Moisture is null throughout when cal (v_wet, v_dry) is None. VPD is
    computed from each bucket's mean temperature and humidity, as the analysis does.
    """
    bucket = FINE_BUCKET_S if hours <= FINE_MAX_HOURS else 3600
    n = hours * 3600 // bucket
    start = (int(now) // bucket - (n - 1)) * bucket
    end = start + n * bucket
    soil = [[0.0, 0] for _ in range(n)]
    temp = [[0.0, 0] for _ in range(n)]
    rh = [[0.0, 0] for _ in range(n)]

    for t, f in good_rows(os.path.join(data_dir, SOIL_FILE), hours):
        # time,hub_seq,src_seq,status,raw_median,volts,n_ok
        if len(f) == 7 and start <= t < end:
            v = parse_value(f[5])
            if v is not None:
                b = soil[(t - start) // bucket]
                b[0] += v
                b[1] += 1
    for t, f in good_rows(os.path.join(data_dir, CLIMATE_FILE), hours):
        # time,hub_seq,src_seq,status,temp_c,rh_pct,raw_t,raw_rh
        if len(f) == 8 and start <= t < end:
            tc, h = parse_value(f[4]), parse_value(f[5])
            if tc is not None and h is not None:
                i = (t - start) // bucket
                temp[i][0] += tc
                temp[i][1] += 1
                rh[i][0] += h
                rh[i][1] += 1

    def mean(b):
        return b[0] / b[1] if b[1] else None

    def rnd(v, digits):
        return None if v is None else round(v, digits)

    soil_v = [mean(b) for b in soil]
    temp_c = [mean(b) for b in temp]
    rh_pct = [mean(b) for b in rh]
    return {
        "hours": hours,
        "bucket_s": bucket,
        "t": [start + i * bucket for i in range(n)],
        "soil_v": [rnd(v, 4) for v in soil_v],
        "moisture_pct": [None if v is None or cal is None else round(moisture_pct(v, *cal), 1)
                         for v in soil_v],
        "temp_c": [rnd(v, 2) for v in temp_c],
        "rh_pct": [rnd(v, 1) for v in rh_pct],
        "vpd_kpa": [None if a is None or b is None else round(vpd_kpa(a, b), 3)
                    for a, b in zip(temp_c, rh_pct)],
    }


def static_path(static_dir, url_path):
    """The file under static_dir that url_path names, or None.

    url_path is used as sent (not percent-decoded), and anything that resolves
    outside static_dir, including through a symlink, is refused.
    """
    if url_path in ("", "/"):
        url_path = "/index.html"
    rel = url_path.lstrip("/")
    if "\0" in rel:
        return None
    root = Path(static_dir).resolve()
    try:
        p = (root / rel).resolve()
    except (OSError, RuntimeError, ValueError):
        return None
    if p != root and root not in p.parents:
        return None
    return p if p.is_file() else None


class Handler(http.server.BaseHTTPRequestHandler):
    """GET only. Any other method gets 501 from BaseHTTPRequestHandler."""

    server_version = "orchid-ui"
    sys_version = ""

    def do_GET(self):
        url = urlsplit(self.path)
        path = url.path
        if path == "/api/status":
            snap = read_status(self.server.status_path, time.time())
            self._send_json(snap)
            return
        if path == "/api/history":
            hours = parse_qs(url.query).get("hours", ["24"])[-1]
            # isascii: str.isdigit alone accepts digits like "²" that int() rejects.
            if not (hours.isascii() and hours.isdigit()) or not 1 <= int(hours) <= HISTORY_MAX_HOURS:
                self._send(400, "text/plain; charset=utf-8",
                           f"hours must be 1-{HISTORY_MAX_HOURS}\n".encode())
                return
            now = time.time()
            snap = read_status(self.server.status_path, now)
            try:
                hist = history(self.server.data_dir, int(hours), now, soil_cal(snap))
            except OSError as e:
                log("WARN", f"event=history_read_failed err={e.strerror}")
                self._send(503, "text/plain; charset=utf-8", b"history unavailable\n")
                return
            cfg = snap.get("config") if isinstance(snap.get("config"), dict) else {}
            hist["water_at_pct"] = cfg.get("water_at_pct")
            self._send_json(hist)
            return
        f = static_path(self.server.static_dir, path)
        if f is None:
            self._send(404, "text/plain; charset=utf-8", b"not found\n")
            return
        try:
            body = f.read_bytes()
        except OSError as e:
            log("WARN", f"event=static_read_failed path={f.name} err={e.strerror}")
            self._send(500, "text/plain; charset=utf-8", b"read error\n")
            return
        ctype = CONTENT_TYPES.get(f.suffix, "application/octet-stream")
        self._send(200, ctype, body)

    def _send_json(self, obj):
        body = json.dumps(obj, allow_nan=False, separators=(",", ":")).encode()
        self._send(200, "application/json", body)

    def _send(self, code, ctype, body):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(body)

    # A phone polling every 10 s would fill the soak log; log only failures.
    def log_request(self, code="-", size="-"):
        if isinstance(code, int) and code >= 400:
            log("WARN", f"event=http_error code={code} client={self.client_address[0]} "
                        f"path={self.path[:100]!r}")

    def log_error(self, fmt, *args):
        # send_error's own "code %d, message %s" line repeats what log_request logs.
        if fmt.startswith("code "):
            return
        log("WARN", f"event=http_error client={self.client_address[0]} why={(fmt % args)[:200]!r}")


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, addr, data_dir, status_path, static_dir):
        self.data_dir = data_dir
        self.status_path = status_path
        self.static_dir = static_dir
        super().__init__(addr, Handler)

    def handle_error(self, request, client_address):
        # One line instead of socketserver's traceback; a client hanging up
        # mid-reply is routine on a LAN page.
        e = sys.exc_info()[1]
        log("WARN", f"event=request_failed client={client_address[0]} err={type(e).__name__}: {e}")


def parse_args(argv):
    p = argparse.ArgumentParser(prog="orchid_ui", description=__doc__.splitlines()[0])
    p.add_argument("-d", dest="data_dir", required=True, help="hub data dir (climate.csv, soil.csv)")
    p.add_argument("-s", dest="status_dir", required=True, help="hub -S dir holding status.json")
    p.add_argument("-b", dest="bind", default="0.0.0.0", help="address to listen on")
    p.add_argument("-p", dest="port", type=int, default=8080, help="TCP port")
    return p.parse_args(argv)


def main(argv=None):
    try:
        args = parse_args(argv)
    except SystemExit as e:  # argparse already printed usage
        if e.code == 0:
            return EXIT_CLEAN  # --help
        log("ERROR", "event=config_error why=bad_arguments")
        return EXIT_CONFIG

    heartbeat = Heartbeat()
    check_parent()

    for name, d in (("data_dir", args.data_dir), ("status_dir", args.status_dir)):
        if not os.path.isdir(d):
            log("ERROR", f"event=config_error why={name}_not_a_dir path={d}")
            return EXIT_CONFIG
    if not 0 < args.port < 65536:
        log("ERROR", f"event=config_error why=bad_port port={args.port}")
        return EXIT_CONFIG
    if not (STATIC_DIR / "index.html").is_file():
        log("ERROR", f"event=config_error why=no_static_files path={STATIC_DIR}")
        return EXIT_CONFIG

    stop = []
    signal.signal(signal.SIGTERM, lambda signo, _frame: stop.append(signo))
    signal.signal(signal.SIGINT, lambda signo, _frame: stop.append(signo))

    try:
        server = Server((args.bind, args.port), args.data_dir,
                        os.path.join(args.status_dir, STATUS_FILE), STATIC_DIR)
    except OSError as e:
        # In use: maybe an old instance still closing, so let the supervisor
        # retry with backoff. A bad address or a privileged port will not fix itself.
        code = EXIT_RESTART if e.errno == errno.EADDRINUSE else EXIT_CONFIG
        log("ERROR", f"event=listen_failed bind={args.bind} port={args.port} err={e.strerror}")
        return code

    ret = EXIT_RESTART
    try:
        server.timeout = LOOP_TIMEOUT_S
        heartbeat.maybe_beat(time.monotonic())  # first beat right away
        log("INFO", f"event=start bind={args.bind} port={server.server_address[1]} "
                    f"data_dir={args.data_dir} status_dir={args.status_dir}")
        # The heartbeat comes from this loop, so a wedged loop stops beating and
        # the supervisor notices. Requests run on their own threads.
        while not stop:
            server.handle_request()
            heartbeat.maybe_beat(time.monotonic())
        log("INFO", f"event=stop signal={stop[0]}")
        ret = EXIT_CLEAN
    except Exception as e:  # noqa: BLE001 - any surprise is a restart, not a hang
        log("ERROR", f"event=crash err={type(e).__name__}: {e}")
    finally:
        server.server_close()
    return ret


if __name__ == "__main__":
    sys.exit(main())
