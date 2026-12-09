# Orchid Sitter build. Run on Linux (WSL Fedora for development, the Pi for deploy).

# GCC < 14 (e.g. Raspberry Pi OS Bookworm's 12.x) has no -std=c23, only -std=c2x.
# Override with `make CSTD=...`. The choice is printed so a fallback is never silent;
# gcc >= 14 treats c2x as c23, so only `make picheck` proves the Pi's compiler accepts our code.
CSTD    := $(shell $(CC) -std=c23 -E -x c /dev/null >/dev/null 2>&1 && echo c23 || echo c2x)
$(info cc: $(CC) $(shell $(CC) -dumpfullversion) | std: -std=$(CSTD))
CFLAGS  := -std=$(CSTD) -D_GNU_SOURCE -Wall -Wextra -Werror -Wvla -O2 -g $(EXTRA_CFLAGS)
LDFLAGS := $(EXTRA_LDFLAGS)
LDLIBS  := -lm

BUILD   ?= build
RUNNER  ?=

COMMON_OBJS  := $(addprefix $(BUILD)/common/,log.o crc.o i2c.o child.o record.o csvlog.o sampler.o)
SENSOR_OBJS  := $(BUILD)/sensors/sht40.o $(BUILD)/sensors/ads1115.o
ANALYSIS_OBJS := $(BUILD)/analysis/analysis.o $(BUILD)/analysis/analysis_load.o
HUB_OBJS     := $(BUILD)/hub/hub_core.o $(ANALYSIS_OBJS)
LIB_OBJS     := $(COMMON_OBJS) $(SENSOR_OBJS) $(HUB_OBJS)
SUP_OBJS     := $(BUILD)/supervisor/backoff.o $(BUILD)/supervisor/child.o
BINS         := $(BUILD)/bin/hub $(BUILD)/bin/climate_sampler $(BUILD)/bin/soil_sampler \
                $(BUILD)/supervisor/supervisor $(BUILD)/stub/fake_child
UNIT_TESTS   := $(addprefix $(BUILD)/tests/,test_log test_crc test_record test_csvlog \
                test_sht40 test_ads1115 test_hub test_backoff test_analysis)
SCRIPT_TESTS := tests/test_fake_child.sh tests/test_supervisor.sh tests/test_ui.sh
SUP_RUNNER   ?=
PYTHON       ?= python3

.PHONY: all test asan memcheck picheck soak soakcheck clean
.SECONDARY: # keep objects built by pattern-rule chains

all: $(BINS)

# Every object is rebuilt when any header changes: few files, no stale structs.
$(BUILD)/%.o: src/%.c $(wildcard src/*/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/bin/hub: $(BUILD)/hub/hub.o $(HUB_OBJS) $(COMMON_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS)

$(BUILD)/bin/%_sampler: $(BUILD)/%_sampler.o $(SENSOR_OBJS) $(COMMON_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/supervisor/supervisor: $(BUILD)/supervisor/supervisor.o $(SUP_OBJS) $(BUILD)/common/log.o
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/stub/fake_child: $(BUILD)/stub/fake_child.o $(BUILD)/common/log.o
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/tests/%: tests/%.c $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(LDLIBS)

$(BUILD)/tests/test_backoff: $(SUP_OBJS)

test: $(UNIT_TESTS) $(BINS)
	@for t in $(UNIT_TESTS); do echo "== $$t"; $(RUNNER) ./$$t || exit 1; done
	@for s in $(SCRIPT_TESTS); do echo "== $$s"; SUP_RUNNER="$(SUP_RUNNER)" sh $$s $(BUILD) || exit 1; done
	@echo "== ui/test_orchid_ui.py"; PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -m unittest discover -s ui -q

asan:
	$(MAKE) BUILD=build-asan \
	    EXTRA_CFLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all" \
	    EXTRA_LDFLAGS="-fsanitize=address,undefined" test

memcheck:
	$(MAKE) BUILD=build RUNNER="sh tests/valgrind.sh" SUP_RUNNER="sh tests/valgrind.sh" test

# Build and test on the Pi's own compiler: make picheck PI=user@host
picheck:
	@test -n "$(PI)" || { echo "usage: make picheck PI=user@host"; exit 1; }
	rsync -a --delete --exclude=build/ --exclude=build-asan/ --exclude=.git/ \
	    --exclude='milestone transcripts/' ./ $(PI):orchid-picheck/
	ssh $(PI) 'cd orchid-picheck && make clean test asan'

# Soak: run supervisor + hub + both samplers for SOAK_SECS, injecting one fault every
# SOAK_FAULT_EVERY seconds, rotating through: kill -9 a sampler, kill -9 the hub, torn CSV
# row, simulated sensor unplug, malformed IPC message. At the end the
# supervisor is kill -9'd and no child may outlive it (PDEATHSIG). Everything is appended to
# SOAK_LOG. Exit 1 on any FAIL. Every SOAK_SNAP_EVERY seconds each process's RSS, CPU %
# (since the previous snapshot of the same pid) and open fds go to soak-STAMP-procs.csv.
# Binaries, socket and CSVs live in a /tmp dir, because supervisor -c splits on spaces and
# the socket path must fit sun_path; the CSVs are copied next to SOAK_LOG at the end.
SOAK_HOURS       ?= 20
SOAK_SECS        ?= $(shell expr $(SOAK_HOURS) \* 3600)
SOAK_FAULT_EVERY ?= 10800
SOAK_SNAP_EVERY  ?= 180
SOAK_HB_TIMEOUT  ?= 30
SOAK_BUS         ?= /dev/i2c-1
SOAK_LOG         ?= data/log.txt
SOAK_SEED        ?= data

soak: $(BINS)
	@BUILD="$(BUILD)" SOAK_SECS="$(SOAK_SECS)" SOAK_FAULT_EVERY="$(SOAK_FAULT_EVERY)" \
	    SOAK_SNAP_EVERY="$(SOAK_SNAP_EVERY)" SOAK_HB_TIMEOUT="$(SOAK_HB_TIMEOUT)" SOAK_BUS="$(SOAK_BUS)" SOAK_LOG="$(SOAK_LOG)" \
	    SOAK_SEED="$(SOAK_SEED)" \
	    sh -c "$$SOAK_SCRIPT"

# 1-hour miniature: every fault runs at least once.
soakcheck:
	$(MAKE) soak SOAK_SECS=3600 SOAK_FAULT_EVERY=300

# Plain sh (dash on the Pi). Kept raw via $(value ...), so every $ is the shell's.
define SOAK_SH
set -u
mkdir -p "$(dirname "$SOAK_LOG")" && touch "$SOAK_LOG" || exit 2
ldir=$(cd "$(dirname "$SOAK_LOG")" && pwd)
log=$ldir/$(basename "$SOAK_LOG")
base=$(wc -l < "$log")
stamp=$(date -u +%Y%m%dT%H%M%SZ)
saved=
dir=$(mktemp -d /tmp/orchid-soak.XXXXXX) || exit 2
for b in bin/hub bin/climate_sampler bin/soil_sampler supervisor/supervisor; do
    cp "$BUILD/$b" "$dir/" || exit 2
done
mkdir "$dir/data" && ln -s "$SOAK_BUS" "$dir/bus" || exit 2
# Seed the hub with copies of existing history (SOAK_SEED is only ever read), so
# hub_seq continues and the analysis loads the last 7 days.
seed_climate=0
seed_soil=0
for f in climate soil; do
    [ -f "$SOAK_SEED/$f.csv" ] || continue
    cp "$SOAK_SEED/$f.csv" "$dir/data/$f.csv" || exit 2
    _r=$(($(wc -l < "$dir/data/$f.csv") - 1))
    eval "seed_$f=$_r"
    echo "soak: seeded $f.csv from $SOAK_SEED ($_r rows)"
done
sock=$dir/hub.sock
res=$dir/soak-results
: > "$res"
procs=$dir/procs.csv
echo "time_utc,elapsed_s,name,pid,rss_kb,cpu_pct,fds" > "$procs"
hz=$(getconf CLK_TCK 2>/dev/null || echo 100)
sup=
fails=0

note() { echo "$(date -u +%Y-%m-%dT%H:%M:%S.000Z) INFO soak $*" >> "$log"; }
lines() { wc -l < "$log"; }
# since MARK: log lines added after line MARK.
since() { tail -n +$(($1 + 1)) "$log"; }
# wait_log MARK PATTERN SECS: wait until a line after MARK matches PATTERN.
wait_log() {
    _t=0
    until since "$1" | grep -q -- "$2"; do
        [ "$_t" -ge "$3" ] && return 1
        sleep 1
        _t=$((_t + 1))
    done
}
result() {
    echo "$1 $2" >> "$res"
    note "event=check result=$1 check=$2"
    [ "$1" = FAIL ] && fails=$((fails + 1))
    return 0
}
# expect NAME MARK PATTERN SECS
expect() {
    if wait_log "$2" "$3" "$4"; then result PASS "$1"; else result FAIL "$1"; fi
}
# cpid NAME: pid of the running child whose binary is $dir/NAME.
cpid() { pgrep -P "$sup" -f "^$dir/$1( |\$)" | head -n 1; }
# restarted NAME MARK: NAME was started again after MARK (backoff caps at 60 s).
restarted() { expect "restart-$1" "$2" "supervisor event=child_start name=$1 " 75; }

# 1. Sampler crash.
kill9() {
    _p=$(cpid "$1")
    [ -n "$_p" ] || { result FAIL "kill9-$1 not_running"; return; }
    _m=$(lines)
    note "event=inject fault=kill9 name=$1 pid=$_p"
    kill -9 "$_p"
    expect "kill9-$1" "$_m" "child_exit name=$1 pid=$_p signal=9" 10
    restarted "$1" "$_m"
}
f_kill_climate() { kill9 climate_sampler; }
f_kill_soil() { kill9 soil_sampler; }
# 2. Hub crash: samplers notice at their next send and reconnect one sample later.
f_kill_hub() {
    _m=$(lines)
    kill9 hub
    expect "hub-lost-seen" "$_m" "climate_sampler event=hub_lost" 75
    expect "hub-reconnect" "$_m" "climate_sampler event=hub_connected" 75
}
# 3. Torn row: freeze the hub, leave half a row at the tail, crash it.
f_torn() {
    _p=$(cpid hub)
    [ -n "$_p" ] || { result FAIL "torn-row hub_not_running"; return; }
    _m=$(lines)
    note "event=inject fault=torn_row file=climate.csv pid=$_p"
    kill -STOP "$_p"
    printf '2000-01-01T00:00:00.000Z,4000000000,1,OK,21.0' >> "$dir/data/climate.csv"
    kill -9 "$_p"
    expect "torn-row-cut" "$_m" "hub event=csv_truncated path=$dir/data/climate.csv" 75
    restarted hub "$_m"
}
# 4. Unplug: the bus symlink points at /dev/null (I2C_SLAVE fails) when the sampler
# reopens it, then is restored. Recovery needs a real sensor on SOAK_BUS.
f_unplug() {
    _p=$(cpid climate_sampler)
    [ -n "$_p" ] || { result FAIL "unplug climate_not_running"; return; }
    _m=$(lines)
    note "event=inject fault=unplug name=climate_sampler bus=/dev/null"
    ln -sfn /dev/null "$dir/bus"
    kill -9 "$_p"
    expect "unplug-degraded" "$_m" "climate_sampler event=sensor_degraded" 75
    _m=$(lines)
    ln -sfn "$SOAK_BUS" "$dir/bus"
    note "event=inject fault=replug name=climate_sampler bus=$SOAK_BUS"
    if [ -r "$SOAK_BUS" ] && [ -w "$SOAK_BUS" ]; then
        expect "unplug-recovered" "$_m" "climate_sampler event=sensor_recovered" 75
    else
        result SKIP "unplug-recovered $SOAK_BUS not accessible"
    fi
}
# 5. Malformed IPC message (one byte) straight to the hub's socket.
f_badmsg() {
    if ! command -v socat >/dev/null; then
        result SKIP "bad-message socat not installed"
        return
    fi
    _m=$(lines)
    note "event=inject fault=bad_message"
    printf x | socat -u - "UNIX-CONNECT:$sock,type=5" >> "$log" 2>&1
    expect "bad-message-rejected" "$_m" "hub event=record_rejected why=bad_len" 10
}

# snap_one NAME PID NOW: one procs.csv row. CPU % is utime+stime ticks used since this
# pid's previous row; empty on a pid's first row (just started or restarted).
snap_one() {
    [ -n "$2" ] && [ -r "/proc/$2/stat" ] || return 0
    _tk=$(sed 's/.*) //' "/proc/$2/stat" 2>/dev/null | awk '{print $12 + $13}')
    [ -n "$_tk" ] || return 0
    _rss=$(awk '/^VmRSS/ {print $2}' "/proc/$2/status" 2>/dev/null)
    _fds=$(ls "/proc/$2/fd" 2>/dev/null | wc -l)
    eval "_pp=\${pp_$1:-} _pt=\${pt_$1:-} _ps=\${ps_$1:-}"
    _cpu=
    if [ "$_pp" = "$2" ] && [ "$3" -gt "$_ps" ]; then
        _cpu=$(awk -v d=$((_tk - _pt)) -v s=$(($3 - _ps)) -v hz="$hz" \
            'BEGIN {printf "%.2f", d * 100 / hz / s}')
    fi
    eval "pp_$1=$2 pt_$1=$_tk ps_$1=$3"
    echo "$(date -u +%Y-%m-%dT%H:%M:%SZ),$(($3 - start)),$1,$2,${_rss:-},$_cpu,$_fds" >> "$procs"
}
snapshot() {
    _now=$(date +%s)
    snap_one supervisor "$sup" "$_now"
    for _n in hub climate_sampler soil_sampler; do
        snap_one "$_n" "$(cpid "$_n")" "$_now"
    done
}

# Copy the run's CSVs next to the log as soak-STAMP-NAME.csv. Never overwrites:
# noclobber makes the create fail if the name exists, and then .1, .2, ... are tried.
save_csv() {
    [ -n "$saved" ] && return
    saved=1
    for f in climate soil procs; do
        src=$dir/data/$f.csv
        [ "$f" = procs ] && src=$procs
        [ -f "$src" ] || continue
        dst=$ldir/soak-$stamp-$f.csv
        n=1
        until (set -C; cat "$src" > "$dst") 2>/dev/null; do
            if [ ! -e "$dst" ] || [ "$n" -gt 99 ]; then
                echo "soak: could not save $f.csv; it is still at $src"
                note "event=csv_save_failed file=$src"
                continue 2
            fi
            dst=$ldir/soak-$stamp-$f.$n.csv
            n=$((n + 1))
        done
        echo "soak: saved $dst"
        note "event=csv_saved file=$dst"
    done
}

cleanup() {
    [ -n "$sup" ] && kill -9 "$sup" 2>/dev/null
    pkill -9 -f "^$dir/" 2>/dev/null
    save_csv
}
trap cleanup EXIT
trap 'note "event=interrupted"; exit 130' INT TERM

"$dir/supervisor" -t "$SOAK_HB_TIMEOUT" \
    -c "hub=$dir/hub -s $sock -d $dir/data" \
    -c "climate_sampler=$dir/climate_sampler -b $dir/bus -s $sock" \
    -c "soil_sampler=$dir/soil_sampler -b $dir/bus -s $sock" >> "$log" 2>&1 &
sup=$!
echo "soak: ${SOAK_SECS}s, fault every ${SOAK_FAULT_EVERY}s, log $log, work dir $dir"
if ! wait_log "$base" "hub event=start " 15; then
    echo "soak: hub did not start; see $log"
    exit 1
fi

start=$(date +%s)
end=$((start + SOAK_SECS))
next_fault=$((start + SOAK_FAULT_EVERY))
next_snap=$((start + SOAK_SNAP_EVERY))
snapshot
set -- f_kill_climate f_kill_soil f_kill_hub f_torn f_unplug f_badmsg
while [ "$(date +%s)" -lt "$end" ]; do
    if ! kill -0 "$sup" 2>/dev/null; then
        result FAIL "supervisor-died"
        sup=
        break
    fi
    if [ "$(date +%s)" -ge "$next_fault" ]; then
        f=$1
        shift
        set -- "$@" "$f"
        "$f"
        next_fault=$((next_fault + SOAK_FAULT_EVERY))
    fi
    if [ "$(date +%s)" -ge "$next_snap" ]; then
        snapshot
        next_snap=$((next_snap + SOAK_SNAP_EVERY))
    fi
    sleep 5
done
[ -n "$sup" ] && snapshot

# 6. Supervisor death: PDEATHSIG must take every child down with it.
if [ -n "$sup" ]; then
    note "event=inject fault=kill9 name=supervisor pid=$sup"
    kill -9 "$sup"
    wait "$sup" 2>/dev/null
    sup=
    sleep 3
    left=$(pgrep -f "^$dir/" | tr '\n' ' ')
    if [ -z "$left" ]; then result PASS pdeathsig; else result FAIL "pdeathsig survivors=$left"; fi
fi
pkill -9 -f "^$dir/" 2>/dev/null # no writer left before copying
save_csv

{
    echo "=== soak summary: $(date -u +%Y-%m-%dT%H:%M:%SZ), ${SOAK_SECS}s, work dir $dir"
    for e in child_exit child_restart_scheduled sensor_degraded sensor_recovered \
             hub_lost hub_connected csv_truncated record_rejected; do
        echo "  $e: $(since "$base" | grep -c "event=$e ")"
    done
    for f in climate soil; do
        [ -f "$dir/data/$f.csv" ] || continue
        _r=$(($(wc -l < "$dir/data/$f.csv") - 1))
        eval "_s=\$seed_$f"
        echo "  $f.csv rows: $_r ($_s seeded, $((_r - _s)) added by this run)"
    done
    awk -F, 'NR > 1 {
        n = $3
        if (!(n in first)) { first[n] = $5; order[++k] = n }
        last[n] = $5
        if ($5 + 0 > max[n] + 0) max[n] = $5
        if ($6 != "") { sum[n] += $6; c[n]++; if ($6 + 0 > pk[n] + 0) pk[n] = $6 }
        if (pid[n] != $4) { pids[n]++; pid[n] = $4 }
    } END {
        for (i = 1; i <= k; i++) {
            n = order[i]
            printf "  %s: rss_kb first=%s max=%s last=%s, cpu_pct avg=%.2f peak=%.2f, pids=%d\n",
                n, first[n], max[n], last[n], c[n] ? sum[n] / c[n] : 0, pk[n], pids[n]
        }
    }' "$procs"
    echo "  checks: $(grep -c '^PASS' "$res") pass, $(grep -c '^FAIL' "$res") fail," \
         "$(grep -c '^SKIP' "$res") skip"
    sed 's/^/  /' "$res"
} | tee -a "$log"
[ "$fails" -eq 0 ]
endef
export SOAK_SCRIPT = $(value SOAK_SH)

clean:
	rm -rf build build-asan
