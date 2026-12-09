#!/usr/bin/env python3
"""orchid_ui: read-only LAN status page for Orchid Sitter.

Serves ui/static/ and GET /api/status, which is the hub's status.json (see
hub_write_snapshot in src/hub/hub_core.c) plus how old it is. The UI and the hub
share nothing but that file, so the hub never waits on the UI.

Supervised child (CLAUDE.md "Child contract"):
  - fd 3, if it is a pipe, gets one b"h" per HEARTBEAT_S from the main loop.
  - Exit 0 on SIGTERM/SIGINT; 1 on a configuration error; 2 on anything else.
  - PR_SET_PDEATHSIG(SIGTERM), so the UI dies with the supervisor.

Python standard library only. No outbound connections, and nothing in the
page is fetched from outside the LAN.
"""

import argparse
import ctypes
import errno
import http.server
import json
import os
import signal
import stat
import sys
import time
from pathlib import Path
from urllib.parse import urlsplit

EXIT_CLEAN, EXIT_CONFIG, EXIT_RESTART = 0, 1, 2
HEARTBEAT_FD = 3
HEARTBEAT_S = 5
LOOP_TIMEOUT_S = 1.0  # main loop wakes at least this often to beat and check for stop
STALE_S = 60  # the hub rewrites status.json every 10 s; older than this = hub not reporting
STATUS_FILE = "status.json"
STATUS_READ_MAX = 64 * 1024  # the hub's snapshot is at most 4 KiB
STATIC_DIR = Path(__file__).resolve().parent / "static"
PR_SET_PDEATHSIG = 1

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


def set_pdeathsig():
    """Die with the supervisor. Returns 0, or -1 (logged)."""
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.prctl(PR_SET_PDEATHSIG, int(signal.SIGTERM), 0, 0, 0) != 0:
            err = ctypes.get_errno()
            log("ERROR", f"event=pdeathsig_failed err={os.strerror(err)}")
            return -1
    except (OSError, AttributeError) as e:
        log("ERROR", f"event=pdeathsig_failed err={e}")
        return -1
    # The parent may have died before prctl took effect.
    if os.getppid() == 1:
        log("WARN", "event=orphaned_at_start")
    return 0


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
        path = urlsplit(self.path).path
        if path == "/api/status":
            snap = read_status(self.server.status_path, time.time())
            body = json.dumps(snap, allow_nan=False, separators=(",", ":")).encode()
            self._send(200, "application/json", body)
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

    def __init__(self, addr, status_path, static_dir):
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
    if set_pdeathsig() != 0:
        return EXIT_RESTART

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
        server = Server((args.bind, args.port), os.path.join(args.status_dir, STATUS_FILE),
                        STATIC_DIR)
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
