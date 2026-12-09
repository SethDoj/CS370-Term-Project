#!/bin/sh
# Integration test: the LAN page (ui/orchid_ui.py) as a supervised child next
# to the real hub, in the same layout as the Pi (hub -S dir = ui -s dir).
# Usage: test_ui.sh BUILD_DIR
# SUP_RUNNER, if set, prefixes the supervisor command (make memcheck), except
# in the kill -9 of the supervisor case, as in test_supervisor.sh.
set -u
build=$(cd "${1:?usage: test_ui.sh BUILD_DIR}" && pwd) || exit 2
here=$(cd "$(dirname "$0")/.." && pwd) || exit 2
sup=$build/supervisor/supervisor
runner=${SUP_RUNNER:-}
py=$(command -v "${PYTHON:-python3}") || { echo "test_ui: no python3"; exit 2; }
case $py in *" "*) echo "test_ui: python path has a space: $py"; exit 2 ;; esac
tmp=$(mktemp -d) || exit 2
# -c commands are split on spaces and the repo path may contain some, so the
# hub and the UI run from copies under /tmp.
mkdir -p "$tmp/data" "$tmp/run" "$tmp/ui" || exit 2
cp "$build/bin/hub" "$tmp/hub" || exit 2
cp "$here/ui/orchid_ui.py" "$tmp/ui/" || exit 2
cp -R "$here/ui/static" "$tmp/ui/" || exit 2
ui=$tmp/ui/orchid_ui.py
fail=0
bgpid=
sup_pid=
sup_status=
case=setup

cleanup() {
    [ -n "$bgpid" ] && kill -9 "$bgpid" 2>/dev/null
    [ -n "$sup_pid" ] && kill -9 "$sup_pid" 2>/dev/null
    pkill -9 -f "$ui" 2>/dev/null
    pkill -9 -f "^$tmp/hub " 2>/dev/null
    rm -rf "$tmp"
}
trap cleanup EXIT

failed() {
    echo "FAIL [$case]: $*"
    fail=1
}

count() {
    _c=$(grep -c -- "$2" "$1" 2>/dev/null)
    echo "${_c:-0}"
}

# wait_for LOG PATTERN [COUNT] [TENTHS]: wait until COUNT lines match.
wait_for() {
    _n=0
    # Invariant: _n tenths of a second have been spent waiting.
    while [ "$(count "$1" "$2")" -lt "${3:-1}" ]; do
        [ "$_n" -ge "${4:-100}" ] && return 1
        sleep 0.1
        _n=$((_n + 1))
    done
}

# start_sup LOG ARGS...: as in test_supervisor.sh, with fds 5 and 7 open so a
# leak into the children would show.
start_sup() {
    _log=$1
    shift
    $r "$sup" "$@" 2>"$_log" 5</dev/null 7</dev/null &
    bgpid=$!
    sup_pid=
    _n=0
    # Invariant: _n tenths of a second waited; stop early if the supervisor exited.
    until [ "$(count "$_log" "event=supervisor_start")" -ge 1 ]; do
        if [ "$_n" -ge 150 ] || ! kill -0 "$bgpid" 2>/dev/null; then
            failed "supervisor did not start"
            cat "$_log"
            wait "$bgpid"
            bgpid=
            return 1
        fi
        sleep 0.1
        _n=$((_n + 1))
    done
    sup_pid=$(sed -n 's/.*event=supervisor_start pid=\([0-9]*\).*/\1/p' "$_log")
}

# stop_sup: SIGTERM the supervisor and collect its exit status (15 s limit).
stop_sup() {
    kill -TERM "$sup_pid" 2>/dev/null
    _n=0
    # Invariant: _n tenths of a second have been spent waiting for exit.
    while kill -0 "$bgpid" 2>/dev/null && [ "$_n" -lt 150 ]; do
        sleep 0.1
        _n=$((_n + 1))
    done
    if kill -0 "$bgpid" 2>/dev/null; then
        failed "supervisor still running 15 s after SIGTERM"
        kill -9 "$sup_pid" "$bgpid" 2>/dev/null
    fi
    wait "$bgpid"
    sup_status=$?
    bgpid=
    sup_pid=
}

child_pid() {
    sed -n "s/.*event=child_start name=$2 pid=\([0-9]*\).*/\1/p" "$1" | tail -n 1
}

ui_pids() {
    pgrep -f "$ui" | paste -sd' ' -
}

free_port() {
    "$py" -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

# get PATH: body of http://127.0.0.1:$port/PATH, or nothing (exit 1) on any failure.
get() {
    "$py" -c 'import sys, urllib.request
sys.stdout.write(urllib.request.urlopen(sys.argv[1], timeout=3).read().decode())' \
        "http://127.0.0.1:$port$1" 2>/dev/null
}

# wait_get PATH PATTERN [TENTHS]: retry get (default 10 s) until the body matches.
wait_get() {
    _n=0
    # Invariant: _n tenths of a second have been spent retrying.
    until get "$1" | grep -q -- "$2"; do
        [ "$_n" -ge "${3:-100}" ] && return 1
        sleep 0.1
        _n=$((_n + 1))
    done
}

# check_fds PID: fd 3 is a pipe, every fd above it is a socket (the listener or
# a client connection), and nothing else leaked in.
check_fds() {
    [ "$(readlink "/proc/$1/fd/3" 2>/dev/null | cut -c1-5)" = "pipe:" ] ||
        failed "fd 3 of pid $1 is not the heartbeat pipe: $(readlink "/proc/$1/fd/3")"
    for f in /proc/$1/fd/*; do
        n=${f##*/}
        [ "$n" -le 3 ] && continue
        t=$(readlink "$f" 2>/dev/null) || continue
        case $t in socket:*) ;; *) failed "pid $1 has unexpected fd $n -> $t" ;; esac
    done
}

hub_cmd="hub=$tmp/hub -s $tmp/hub.sock -d $tmp/data -S $tmp/run"
# The supervisor takes at most 7 argv entries per child (CHILD_ARGV_MAX), so
# the script runs through its own #! line, not "python3 script", and -b/-p use
# argparse's attached form. On the Pi, -b and -p keep their defaults.
chmod +x "$ui" || exit 2
ui_args() {
    echo "ui=$ui -d $tmp/data -s $1 -b127.0.0.1 -p$2"
}

# --- 1: UI starts under the supervisor, serves the hub's snapshot -----------
case=1_start
port=$(free_port)
log=$tmp/1.log
r=$runner
if start_sup "$log" -t 15 -c "$hub_cmd" -c "$(ui_args "$tmp/run" "$port")"; then
    wait_for "$log" "ui event=start" 1 150 || failed "ui did not start"
    old=$(child_pid "$log" ui)
    check_fds "$old"
    wait_get /api/status '"hub_stale":false' || failed "no fresh hub snapshot at /api/status"
    get / | grep -q "<title>Orchid Sitter</title>" || failed "/ did not serve the page"

    # Records sent into the hub's socket come back out of /api/history: the C
    # hub writes the CSV rows (CRC and all), the Python UI reads them back.
    "$py" - "$tmp/hub.sock" <<'EOF' || failed "could not send records to the hub"
import socket, struct, sys, time, zlib
def rec(sensor, status, seq, v0, v1, raw0, n_ok):
    # struct record (src/common/record.h): 40 bytes, native order, CRC-32 last
    body = struct.pack("=BBBBIqddHH", 1, sensor, status, n_ok, seq, time.time_ns(), v0, v1, raw0, 0)
    return body + struct.pack("=I", zlib.crc32(body))
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.connect(sys.argv[1])
s.send(rec(1, 0, 1, 21.5, 60.0, 0x6666, 0))  # climate OK
s.send(rec(2, 0, 1, 2.0, 0.0, 16000, 16))    # soil OK: 2.0 V = 50 % at the default calibration
s.send(rec(2, 2, 2, 0.0, 0.0, 0, 0))         # soil IO_ERR: stored, never charted
s.close()
EOF
    hist_ok() {
        get "/api/history?hours=1" | "$py" -c 'import json, sys
h = json.load(sys.stdin)
got = [[v for v in h[k] if v is not None] for k in ("temp_c", "rh_pct", "soil_v", "moisture_pct")]
sys.exit(0 if got == [[21.5], [60.0], [2.0], [50.0]] else 1)' 2>/dev/null
    }
    n=0
    # Invariant: n tenths of a second spent waiting for the rows to show up.
    until hist_ok; do
        if [ "$n" -ge 50 ]; then
            failed "history does not show exactly the two good readings: $(get "/api/history?hours=1")"
            break
        fi
        sleep 0.1
        n=$((n + 1))
    done
    # The degraded soil sensor reaches the page with the next 10 s snapshot.
    wait_get /api/status '"soil":{"at":"[^"]*","hub_seq":2,"status":"IO_ERR","volts":null' 150 ||
        failed "soil IO_ERR not in /api/status: $(get /api/status)"

    # --- 2: kill -9 of the UI: logged, restarted, page back, hub untouched --
    case=2_kill_ui
    kill -9 "$old"
    wait_for "$log" "event=child_exit name=ui pid=$old signal=9" 1 50 ||
        failed "kill -9 of ui pid $old not logged"
    wait_for "$log" "event=child_start name=ui" 2 50 || failed "ui not restarted within 5 s"
    new=$(child_pid "$log" ui)
    [ "$new" != "$old" ] || failed "restarted ui has the old pid $old"
    wait_for "$log" "ui event=start" 2 150 || failed "restarted ui did not start serving"
    wait_get /api/status '"hub_stale":false' || failed "page not back after restart"
    check_fds "$new"
    [ "$(count "$log" "event=child_start name=hub")" -eq 1 ] || failed "hub restarted too"
    [ "$(count "$log" "event=child_exit name=hub")" -eq 0 ] || failed "hub exited"

    # --- 3: SIGTERM stops the UI cleanly (exit 0, not restarted) ------------
    case=3_sigterm
    stop_sup
    [ "$sup_status" -eq 0 ] || failed "supervisor exit status $sup_status, want 0"
    grep -q "ui event=stop signal=15" "$log" || failed "ui did not log a clean stop"
    grep -q "event=child_exit name=ui pid=$new code=0" "$log" || failed "ui exit not code 0"
    left=$(ui_pids)
    [ -z "$left" ] || failed "ui survived shutdown: $left"
fi
[ "$fail" -eq 0 ] || cat "$log"

# --- 4: a bad UI config is exit 1, not restarted, and the hub keeps running --
case=4_config
log=$tmp/4.log
r=$runner
if start_sup "$log" -c "$hub_cmd" -c "$(ui_args "$tmp/nonexistent" "$(free_port)")"; then
    wait_for "$log" "event=child_config_error name=ui action=not_restarted" 1 150 ||
        failed "ui exit 1 not logged as config error"
    grep -q "ui event=config_error why=status_dir_not_a_dir" "$log" ||
        failed "ui did not say which setting was bad"
    sleep 2
    [ "$(count "$log" "event=child_start name=ui ")" -eq 1 ] || failed "ui (exit 1) was restarted"
    kill -0 "$(child_pid "$log" hub)" 2>/dev/null || failed "hub is not running"
    stop_sup
    [ "$sup_status" -eq 0 ] || failed "supervisor exit status $sup_status, want 0"
fi
[ "$fail" -eq 0 ] || cat "$log"

# --- 5: kill -9 of the supervisor takes the UI with it (PR_SET_PDEATHSIG) ----
# Python ignores SIGPIPE, so a heartbeat into the dead pipe would not kill the
# UI: only PDEATHSIG can make this pass.
case=5_kill_supervisor
port=$(free_port)
log=$tmp/5.log
r=
if start_sup "$log" -c "$(ui_args "$tmp/run" "$port")"; then
    wait_for "$log" "ui event=start" 1 150 || failed "ui did not start"
    kill -9 "$sup_pid"
    wait "$bgpid"
    bgpid=
    sup_pid=
    n=0
    # Invariant: n tenths of a second spent waiting for the UI to die.
    while [ -n "$(ui_pids)" ] && [ "$n" -lt 30 ]; do
        sleep 0.1
        n=$((n + 1))
    done
    left=$(ui_pids)
    if [ -n "$left" ]; then
        failed "ui survived kill -9 of the supervisor: $left"
        kill -9 $left 2>/dev/null
    fi
    grep -q "ui event=stop signal=15" "$log" || failed "ui did not stop on its SIGTERM"
fi
[ "$fail" -eq 0 ] || cat "$log"

[ "$fail" -eq 0 ] && echo "test_ui: all checks passed"
exit "$fail"
