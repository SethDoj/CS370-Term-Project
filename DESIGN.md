# Design Document – Orchid Sitter (A B Lopez Alvarado, Seth Glasser)

This is the design as it ended; §9 lists what the M2 version got wrong. Items marked
**(planned)** are designed but not yet in the code; everything else matches `src/`.

## 1. Architecture

```
  SHT40 temp/RH                               Capacitive soil probe (analog)
  I2C 0x44                                              |  analog volts, continuous
      |  1 read / 30 s                          ADS1115 ADC, I2C 0x48
      |                                                 |  16 conversions / 60 s
 ===== kernel space: stock i2c-dev on bus 1 (/dev/i2c-1); no custom driver =====
      |                                                 |
 climate_sampler                                  soil_sampler
 1 read / 30 s                                    16 conversions -> median, 1 record / 60 s
      |  40 B record, 2 / min                           |  40 B record, 1 / min
      \_______________________    _____________________/
                              v  v   Unix domain socket, SOCK_SEQPACKET
   +----------------------------------------------------------------+
   | hub  (single-threaded epoll loop: sockets, timerfd, signalfd)  |
   |   check record CRC, range-check values, stamp time + hub_seq   |
   |     |-- append, 3 rows / min --> storage layer (D)             |
   |     |       climate.csv, soil.csv: append-only, CRC-32 and     |
   |     |       fdatasync per row, ~300 KB/day on ext4/SD          |
   |     |-- every 5 min --> analysis engine (planned)              |
   |     |       watering detection, drying rate vs. VPD, forecast  |
   |     |-- every 10 s --> status.json on tmpfs (/run/orchid):     |
   |             tmp + rename, no fsync; not part of D (§4)         |
   +----------------------------------------------------------------+
            |  status.json, 1 / 10 s          |  climate.csv, soil.csv
            v  (read-only)                    v  (read-only tail)
   interface: ui/orchid_ui.py (Python stdlib), LAN status page, HTTP :8080, GET only

 supervisor (mechanism E): fork/exec of every process above, heartbeat pipe on fd 3
   <-- heartbeat: 1 byte / 5 s from every child (contract: <= 10 s)
   SIGCHLD -> restart with backoff (1 s doubling, cap 60 s, reset after 5 min up)
   exit 1 (config error) -> logged, not restarted; children get PR_SET_PDEATHSIG
   no heartbeat for > 30 s -> SIGKILL + restart (planned)
   hourly log line: liveness, RSS, cumulative record/fault counts (planned)
```

| Process | Role | Status |
|---|---|---|
| supervisor | Starts, watches and restarts every other process; hourly status log | Built (timeout kill and hourly line planned) |
| climate_sampler | Reads the SHT40 every 30 s | Built |
| soil_sampler | Reads the soil probe through the ADS1115 every 60 s | Built |
| hub | Aggregates records, sole writer to storage, runs analysis | Built (analysis planned) |
| interface | Serves status, recommendation and 24 h / 7 day history on the LAN (§1.3) | Built |

Every process is one thread running one event loop (`poll`/`epoll` over a signalfd, timerfds
and sockets), so every wake-up has a single cause we can name.

### 1.1 Why this shape: from the user's needs

- **Awake for days unattended.** An orchid dries over 4–10 days; a device that silently stops
  recording puts the user back on calendar watering. Hence a supervisor that survives any
  child dying (E), and history that survives a power cut (D).
- **One failed sensor must not cost the other.** Each sensor has its own process, so a hung
  I2C read or a crash in one sampler cannot stop the other; the analysis hedges its advice
("no humidity data; forecast from soil moisture only").
- **A crash and an unplug are different failures.** A crashed sampler is restarted. An
  unplugged sensor leaves its process alive, heartbeating and sending `IO_ERR` records; it
  re-probes every sample instead of restarting in a loop.
- **The sensors cooperate in one decision.** Temperature and RH give vapor-pressure deficit
  (VPD); the analysis fits soil drying rate against VPD to forecast days until dry. No single
  threshold can do this: the same moisture reading means "water tomorrow" in a dry room and
  "wait four days" in a humid one.

### 1.2 IPC choice

At a few records per minute, shared memory's speed buys nothing. `SOCK_SEQPACKET` sockets give
what we need: a dead peer shows up at once as EOF/`EPOLLHUP`, each record is one message, and
no lock can be left held by a process that died mid-write. Each record carries a CRC-32, so
the hub rejects anything mangled. Heartbeats go on a separate pipe to the supervisor, so a
child is judged alive by the process that can restart it, and a hub outage does not look like
every sampler hanging.

### 1.3 LAN interface

`ui/orchid_ui.py` is a supervised child like the others, written in Python with only the standard
library (`CLAUDE.md` allows Python under `ui/`; no graded mechanism lives there). It shares
nothing with the hub but files, so a UI crash or a slow phone can never stall the hub.

- **Inputs.** The hub writes `status.json` (`-S` dir) every 10 s and after each analysis: the
  analysis result, each sensor's newest stored record, and the soil calibration and watering
  threshold. History is read straight from the CSVs, with the same row rules as
  `analysis_load.c` (CRC valid, `OK`/`PARTIAL`, torn tail skipped), so the page and the
  forecast see the same data.
- **Endpoints.** `GET /` (page), `GET /api/status` (`status.json` plus its age; missing,
  malformed or older than 60 s → `hub_stale`), `GET /api/history?hours=1..168` (10-minute
  means up to 48 h, hourly beyond). Other methods get 501. Static paths cannot leave `ui/static/`.
- **Page.** Advice and reason, current readings, per-sensor health (OK / partial / degraded /
  stale, with sensor age including the snapshot's own age), a "likely I2C bus fault" banner
  when both sensors are degraded at once, a "hub not reporting" banner, and moisture,
  temperature and humidity charts (one axis each) with a table view. Nothing is fetched from
  off the device.
- **Child contract.** Heartbeat on fd 3 every 5 s from the main loop (a wedged loop stops
  beating). Exit 0 on SIGTERM, 1 on bad configuration, 2 if the port is in use (often transient,
  so retried with backoff) or on any unexpected error. PDEATHSIG comes from the supervisor,
  which sets it before `execv`; the UI does not repeat it, because `ctypes` would load libffi,
  which keeps an extra fd open.
- **Command line.** The supervisor accepts at most 7 argv entries per child (`CHILD_ARGV_MAX`),
  so the UI runs through its `#!` line with `-b`/`-p` at their defaults:
  `-c "ui=/opt/orchid/ui/orchid_ui.py -d /var/lib/orchid -s /run/orchid"`.

## 2. Mechanism mapping

| Mechanism | Implemented by | Why the user needs it |
|---|---|---|
| **E: multi-process with supervision** | `src/supervisor/` (spawn, reap, backoff, heartbeat pipes, PDEATHSIG); one process per sensor; `hub` aggregates over Unix sockets | Nobody watches the device for days. A crash or hung read must cost only that sensor's data and be repaired without a person. A dead monitor that looks alive is worse than none. |
| **D: crash-consistent storage** | `src/common/csvlog.c` (append-only, CRC-32 and `fdatasync` per row, torn-tail repair); `src/hub/hub_core.c` (sole writer, `hub_seq` continues across restarts) | The forecast is fitted over days of readings. A home Pi loses power; if a cut corrupted the history, the user would be back to guessing for a week. |

## 3. Failure modes

| Component | Failure | Detected by | Response | Log shows |
|---|---|---|---|---|
| Sampler | Crash / `kill -9` | SIGCHLD; hub sees EOF | Restart with backoff; other sampler unaffected | `child_exit signal=9`, `child_restart_scheduled`, `child_start`; hub `peer_lost`, `peer_connected` |
| Any child | Hang | No heartbeat > 30 s **(planned)** | SIGKILL, restart **(planned)** | `child_exit signal=9` **(planned)** |
| SHT40 / ADS1115 | Unplugged, NACK, timeout | I2C error → `IO_ERR` | Stays up, heartbeats, reopens device every sample; `IO_ERR` row stored; no restart | `i2c_read_failed` / `ads1115_timeout`, `sensor_degraded status=IO_ERR`, `sensor_recovered down_s=N` |
| SHT40 | Corrupted reading | SHT40 CRC → `CRC_ERR` | Degraded; raw words stored | `sensor_degraded status=CRC_ERR` |
| soil_sampler | Some of 16 conversions fail | `n_ok` < 16 → `PARTIAL` | Median of good conversions stored | `sensor_partial` |
| Either sensor | Impossible value | Hub range check | Row stored as `OUT_OF_RANGE`; analysis ignores it | `out_of_range` |
| I2C bus 1 | Lockup (SDA held low) | Both samplers degrade in one period | Both retry; LAN page shows a "likely I2C bus fault" banner while both are degraded; needs power cycle | Two `sensor_degraded` close together |
| hub | Crash / `kill -9` | SIGCHLD; samplers' `send` fails | Restart; samplers reconnect next sample; readings during the outage dropped (a reading or two) | `hub_lost`, `hub_connected`; `csv_truncated` if torn |
| hub | Malformed record | Record CRC / length | Dropped | `record_rejected why=…` |
| Storage | Power cut mid-write | Last row fails CRC on start | Cut to last valid row; `hub_seq` continues | `csv_truncated bytes=N`, `storage_open last_seq=N` |
| Storage | Write/sync error (card full) | `write`/`fdatasync` fails | Reopen on next record; that record lost; rate-limit lines **(planned)** | `csv_write_failed` / `csv_sync_failed` |
| interface | Crash / `kill -9` | SIGCHLD | Restart with backoff; hub does not depend on it (`tests/test_ui.sh`) | `child_exit signal=9`, `child_start`, ui `event=start` |
| interface | Port in use / bad config | `bind` fails / argument check | Port in use: exit 2, retried with backoff. Bad dir or address: exit 1, not restarted | ui `listen_failed` / `config_error why=…` |
| interface | Hub down or not writing | `status.json` missing, malformed or > 60 s old | Page shows "hub not reporting", dims last values; sensors go stale | (page only) |
| hub | Can't write `status.json` (e.g. `/run/orchid` missing) | `open`/`write`/`rename` fails | Logged once, retried every 10 s, never fatal; data storage unaffected | `snapshot_failed step=… err=…`, `snapshot_recovered failed_n=N` |
| supervisor | Crash | PDEATHSIG kills children | systemd `Restart=always` **(planned)** | journal, new `supervisor_start` |

## 4. Storage and data

| File | Columns (each row ends in a CRC-32 over the rest) | Rate | Size |
|---|---|---|---|
| `climate.csv` | `recv_time_utc, hub_seq, src_seq, status, temp_c, rh_pct, raw_t, raw_rh, crc32` | 1 / 30 s | ~215 KB/day |
| `soil.csv` | `recv_time_utc, hub_seq, src_seq, status, raw_median, volts, n_ok, crc32` | 1 / 60 s | ~85 KB/day |

`status` is `OK`, `CRC_ERR`, `IO_ERR`, `PARTIAL` or `OUT_OF_RANGE`; failed readings are rows
too, so an outage is visible in the data, not only the log.

**Write discipline.** The hub is the only writer: one `write()` per row on an `O_APPEND` file,
then `fdatasync`. At 3 rows a minute this is cheap, and a crash can lose at most the row being
written; batching would put a whole batch at risk (§6, D2).

**Power dies mid-write.** Only the last row can be torn. On start the hub reads each file
backwards, cuts it to the last row whose CRC checks, syncs, and continues `hub_seq`. A bad row
earlier in a file is kept and skipped by readers, so good rows after it survive.

**Status snapshot (not part of D).** `status.json` is derived state, rebuilt from memory every
10 s, so it gets neither `fsync` nor directory sync: write to `status.json.tmp`, then `rename`.
The rename alone means a reader sees the old file or the new one, never part of one. It lives
on tmpfs (`/run/orchid`) so it never reaches the SD card. A snapshot every 10 s would be 8,640
forced syncs a day, about twice the CSVs' 4,320, and the hub is single-threaded: a sync
stalled behind the card would delay records waiting on the socket and add to S1. After a
power cut the file is simply missing until the hub's first write.

**Retention.** No rotation: ~110 MB a year fits a 16 GB card for many years. Logs go to
stderr, which the systemd journal caps by size.

## 5. Constraints and substitutions

| Ideal | What we use | What it costs |
|---|---|---|
| ADC on SPI (MCP3008), off the I2C bus | ADS1115 on I2C bus 1 | One bus lockup takes out both sensors; process isolation cannot help. Detected (§3), not fixable in software; spare Pi 4 buses (`i2c3`–`i2c6`) could split them. |
| Moisture sensor made for orchid media | Capacitive probe made for soil | Reads poorly in chunky bark; we calibrate dry and wet in the real mix (C1). |
| Light as a model input | VEML7700 bought, unused | Model uses VPD and soil moisture only; light is an optional extension. |
| Months of drying cycles | A few 4–10 day cycles before M5 | M1 rests on a handful of cycles. Replayed or synthesized data is labelled everywhere. |
| Ground-truth moisture instrument | Kitchen scale, daily pot weight | Measures total water, not root zone; enough to say when the pot is dry. |

## 6. Evaluation plan

Targets are commitments now; the evaluation report shows where we hit or missed them.

| # | What | Method | Target |
|---|---|---|---|
| E1 | Sampler crash recovery | `kill -9` each sampler 20× at random; time kill → `child_start` and → first new row | Restart ≤ 2 s; new row within one interval; other sensor loses 0 rows |
| E2 | Hang detection | `kill -STOP` a sampler; time to SIGKILL | Killed 30–35 s after last heartbeat |
| E3 | Unplug, no restart storm | Unplug each sensor 10 min, replug | Degraded and recovered within one period; 0 restarts; other sensor keeps 100% of rows |
| E4 | Hub crash | `kill -9` hub 10×; count missing rows by timestamp | ≤ 1 row lost per sensor per crash |
| D1 | Power-cut recovery | Pull power 20× during high-rate test appends; check every CRC | 0 corrupt rows accepted; ≤ 1 row lost per file; no `hub_seq` reuse |
| D2 | fsync discipline (comparison) | Append latency with `fdatasync` per row vs. per 10 rows on the SD card; p50/p99 | Per-row p99 < 50 ms: under 0.1% of hub time at 3 rows/min, so batching buys nothing and risks 10 rows |
| S1 | Sample → storage latency | `sample_time_ns` vs. sync time, idle and under `stress-ng --cpu 4` | p99 < 250 ms idle, < 500 ms loaded |
| S2 | Resource footprint | Hourly RSS and CPU per process over the soak, plotted | RSS growth < 1% hour 1 → 48; each process < 1% CPU |
| S3 | 48 h soak | Full system, one unplug, one `kill -9` | Both faults show detect → degrade → recover; clean end |
| C1 | Probe calibration | Volts in real mix, bone dry vs. just watered, 5× each | Wet/dry gap ≥ 5× their spread |
| M1 | Forecast accuracy | Daily weight; "dry" = lost 90% of the water added at last watering (vs. dry weight at setup) | Predicted dry day within ±1 day, every cycle |
| M2 | Watering detection | Hand-logged waterings vs. detected | 100% detected; 0 false over the soak |

## 7. Ownership map

| Subsystem | Owner |
|---|---|
| Supervisor (`src/supervisor/`) | A B Lopez Alvarado |
| Sensor drivers and samplers (`src/sensors/`, `*_sampler.c`, `sampler.c`, `i2c.c`) | Seth Glasser |
| Hub and storage (`src/hub/`, `csvlog.c`, `record.c`) | Seth Glasser |
| Statistics and analysis | Seth Glasser |
| UI / LAN interface | A B Lopez Alvarado |

Ownership means first authorship and answering at the defense, not exclusivity. Each partner
reviews the other's diffs at every milestone.

## 8. AI-use plan

**We use Claude Code for** planning, explaining kernel and library behaviour, drafting code we
review line by line, tests, adversarial review of diffs, and checking documents against the
spec. Hardware bugs go to it with real evidence (dmesg, captures), never a verbal description.

**We do not use it in the product.** The device calls no model or cloud service and embeds no
pretrained model; the analysis (VPD, drying-rate fit, watering detection, forecast) is ours.

**Checking the boundary:** the C code in `src/` opens only `AF_UNIX` sockets
(`grep -rn AF_INET src/` returns nothing); the only network listener is the LAN page
`ui/orchid_ui.py`, which serves GET requests and makes no outbound connections, and whose page
loads nothing from off the device (checked by `ui/test_orchid_ui.py`); `CLAUDE.md` states the
boundary as a hard constraint for every agent session.

## 9. Changelog: what the M2 version got wrong

M2 (commit `8775515`, 2026-10-26) had only the architecture; §2–§8 are new. Corrections:

- **ADC.** Planned MCP3008 on SPI; bought ADS1115 on I2C, so both sensors share bus 1.
- **Sensors.** M2 had a `light_sampler` for the VEML7700; dropped, as the model never needed light.
- **Storage.** Daily segments plus `state.bin` (tmp + fsync + rename) at ~150 KB/day became one
  CSV per sensor, CRC per row, no rotation, ~300 KB/day: text rows are larger than M2 assumed.
- **Recovery.** M2 cut the log at the *first* bad CRC, losing good rows after it; now only a
  torn tail is cut.
- **Heartbeats.** M2 sent them to the hub every 10 s with a `SENSOR_ERR` status; they now go to
  the supervisor on fd 3 every 5 s.
- **Degraded state.** The hub was to mark channels `DEGRADED`; the sampler now does, since it
  sees the I2C error.
- **Record size.** ~32 B guessed; 40 B actual, with its own CRC-32.
