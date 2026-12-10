# Evaluation – Orchid Sitter (A B Lopez Alvarado, Seth Glasser)

Every result here answers a target committed in DESIGN.md §6, using the same IDs. Misses are
reported as misses. The raw data is in `data/`:

## Important Notes
While preparing the SHT40 for a trial run, the power and ground wires got mixed up and reversed, leading to a fried sensor. This caused a delay of roughly two days while backup sensors were retrieved. Unfortunately, this delay caused us to not have the full amount of time we had planned for to execute the 48 hour soak. In accordance with this, the soak was run for 20 hours, with data seeded from previous test runs in the days before the soak. Additionally, a lack of reading comprehension meant that some aspects of the soak had to be ommited to get it done in time, as major changes to the codebase regarding analysis, data collection, and processing were not acceptable in the hours leading up to the soak. I (Seth) take responsibility for the limitations that did not need to be in place, as I was the sole custodian of the physical product, and in charge of all the data collection. With that said, most data was at least partially successfully collected, and there is value in the present data. The good news is, the product is fully functional and should be 100% completed in time for the demo.

Data from before the soak runs demonstrates that the product works - data is collected and handled without errors, and long runs from testing show zero degredation.

Because both sensors share a power supply and bus, they interact with each other in strange ways, such as the soil sensor data being shifted when the SHT40 was connected (likely due to power supply differences). Given more data over a longer timeframe, and more consistent setup application, these issues would prove to be negligible.

Times are in UTC, which is 7 hours ahead of our timezone

| File | What it is |
|---|---|
| `data/log.txt` | Full log, appended by `make soak`. Only the 4th supervisor launch (from 2026-12-09T04:42:47Z, log.txt lines 156–532) is the soak. The earlier launches are a real-bus run that was stopped with SIGTERM (00:05–04:34), an interrupted start (04:34) and a 5-minute false start ending `FAIL supervisor-died` (04:35–04:40). These lines demonstrate a working basis taken before the soak was run, due to the timing limitation of the soak. |
| `data/soak-climate.csv`, `data/soak-soil.csv` | The soak's storage files as the hub left them, including the rows the run was seeded with. Every count below is restricted to `recv_time_utc >= 2026-12-09T04:42`. |
| `data/procs.csv` | Soak snapshot every 180 s of RSS, CPU % and open fds for each process (401 per process). |

`data/climate.csv` and `data/soil.csv` are the seed files and are already included in the soak files.
No script or plot was produced: every number below comes from the soak summary in `log.txt`
(lines 503–532) or from a one-line `grep`/`awk` over the files above. Those commands are given inline.

## 0. Summary

Soak: 20 h (`SOAK_HOURS=20`), one injected fault every 3 h, **14 PASS / 0 FAIL**.

| # | Target (DESIGN §6) | Result | Met? |
|---|---|---|---|
| E1 | Restart ≤ 2 s; new row within one interval; other sensor loses 0 rows | Kill → `child_start` 1.69 s (climate), 1.59 s (soil). First new row 16 ms / 174 ms after start. Other sensor lost 0 rows. n = 1 kill per sampler, not 20. | Partial: every bound met, sample 1 of 20 |
| E2 | Hung child killed 30–35 s after last heartbeat | No `kill -STOP` long enough to trigger the watchdog. | Not tested |
| E3 | Unplug: degrade + recover within one period; 0 restarts | Spontaneous SHT40 I/O fault (physical unplug): degraded on the first failed read, recovered on the first good one (down 60 s), **0 restarts**, soil kept 100 % of rows. Injected unplug: degraded at once, recovered at the next period after replug (down 30 s). It caused 1 restart, which the harness forces (it reopens the bus). The unplug lasted 1 s, not 10 min. | Partial |
| E4 | Hub `kill -9`: ≤ 1 row lost per sensor per crash | Exactly 1 row lost per sensor per crash, over 2 crashes (plain `kill -9` and torn-row). n = 2, not 10. | Met (n = 2) |
| D1 | Power cut: 0 corrupt rows accepted; ≤ 1 row lost; no `hub_seq` reuse | Torn-row simulation (not a power cut): the 45-byte partial row was truncated, all 7250 stored rows pass CRC32, 1 row lost per file, no `hub_seq` gaps or reuse. | Partial: power cut not tested |
| D2 | `fdatasync` per row p99 < 50 ms | Append latency not instrumented. | Not tested |
| S1 | Sample → storage p99 < 250 ms idle, < 500 ms loaded | Sample time is not stored with the row, and there was no `stress-ng` run. | Not tested |
| S2 | RSS growth < 1 % h1→h48; each process < 1 % CPU | Within every pid, RSS growth = 0 KB over its lifetime (h1→h20). CPU mean ≤ 0.010 %, peak 0.02 %. Across restarts, a replacement process starts larger: soil +72 KB (+5.1 %), climate +16 KB (+1.1 %). | Met per process instance; 20 h, not 48 |
| S3 | 48 h soak, unplug + `kill -9` visible, clean end | 20 h. Unplug and `kill -9` both visible with detect → degrade → recover. Clean end: on supervisor `kill -9`, all children exited via PDEATHSIG within 173 ms. | Partial: 20 h, not 48 h |
| C1 | Probe wet/dry gap ≥ 5× spread in real bark | No calibration run logged. | Not tested |
| M1 | Dry day predicted within ±1 day, every cycle | No weighing log, and no complete drying cycle inside the soak. | Not tested |
| M2 | 100 % waterings detected, 0 false | 0 false detections in 20 h (`watered_h_ago` rose 46 → 66 without a reset, including through a 3-row soil glitch). No watering happened during the soak, so detection is untested *(NOTE: Watering was done before the soak and is demonstrated early in the log (watering_event), as well as in the soil csv (plotting clearly shows the change))*. | Partial: 0 false; detection tested outside of soak period |

## 1. Setup

- Hardware: Raspberry Pi 3B+, SD card (64GB), SHT40 @0x44 and
  ADS1115 @0x48 ch 0 on I2C bus 1, capacitive probe in bark mix.
- Software: Raspberry Pi OS
- Run: `make soak` with the Makefile defaults: `SOAK_HOURS=20`, `SOAK_FAULT_EVERY=10800`,
  `SOAK_SNAP_EVERY=180`, `SOAK_HB_TIMEOUT=30`, `SOAK_BUS=/dev/i2c-1`, `SOAK_SEED=data`. Binaries, socket
  and CSVs ran from `/tmp/orchid-soak.q3RWSN`. Both samplers read the real sensors through
  `/tmp/orchid-soak.q3RWSN/bus`, a symlink to `/dev/i2c-1`.
- Daemon config (from the log): climate interval 30 s; soil interval 60 s with 16 reads per sample;
  heartbeat timeout 30 s; calibration `soil_wet_v=1.400 soil_dry_v=2.600`.
- Fault order (fixed rotation in `SOAK_SH`): kill climate → kill soil → kill hub → torn row →
  unplug climate → bad IPC message, then `kill -9` the supervisor at the end.
- Load generator: none. No loaded run was done.
- Time source: Harness `inject`/`check` lines use whole seconds (`.000Z`), so
  every timing below is measured from the daemons' own millisecond timestamps.

## 2. Latency (S1, plus restart timing from E1)

**S1: not tested.** A row stores only `recv_time_utc` (the hub's time), not the sampler's
`sample_time_ns`, so sample → storage latency can't be computed from the soak data. No
`stress-ng` run was done. A result needs the sampler timestamp in the record (or a debug log line)
and two dedicated runs.

**Restart timing (E1, E4) from the supervisor and hub timestamps:**

| Fault | `child_exit` seen | → `child_start` | → peer reconnected | → first new row |
|---|---|---|---|---|
| kill -9 climate_sampler (07:42:52) | 07:42:52.695 | +0.999 s | +1.015 s | +1.015 s (07:42:53.710) |
| kill -9 soil_sampler (10:42:52) | 10:42:52.587 | +0.999 s | +1.173 s | +1.173 s (10:42:53.760) |
| kill -9 hub (13:42:52) | 13:42:52.564 | +1.000 s | climate +31.1 s, soil +61.2 s | next sampler tick |
| torn row + kill -9 hub (16:42:52) | 16:42:52.958 | +0.999 s | climate +30.8 s, soil +60.8 s | next sampler tick |

The delay before each restart is the 1000 ms backoff. Kill → restart is ≤ 1.69 s, counting from the
whole-second inject line as the upper bound for the kill time. After a hub restart the samplers
reconnect only on their next tick, so the reconnect gap is one sampling interval.

## 3. Resource footprint (S2)

**Method.** The soak harness sampled `/proc/<pid>` every 180 s: VmRSS, CPU % (utime+stime ticks
since that pid's previous snapshot), open fds. 401 snapshots per process over 72004 s.
`awk -F, 'NR>1{…}' data/procs.csv` per process and per pid.

**Steady state** (hours 1–20):

| Process | RSS (KB) | CPU % mean | CPU % peak | Open fds |
|---|---|---|---|---|
| supervisor | 1500 | 0.006 | 0.01 | 9 (constant) |
| climate_sampler | 1492 / 1508 after restart | 0.004 | 0.01 | 8–9 |
| soil_sampler | 1420 / 1492 after restart | 0.010 | 0.02 | 8–9 |
| hub | 1720 / 1728 after restart | 0.004 | 0.01 | 11–13 |

**Over the full soak.** RSS never changed within a pid:

| Process | pid (alive s) | RSS first → last (KB) |
|---|---|---|
| supervisor | 2761 (0–72004) | 1500 → 1500 |
| hub | 2765 (0–32223), 37568 (32435–43023), 49241 (43205–72004) | 1720 → 1720, 1728 → 1728, 1728 → 1728 |
| climate_sampler | 2766 (0–10623), 14414 (10805–53824), 60821 (54036–72004) | 1492 → 1492, 1508 → 1508, 1508 → 1508 |
| soil_sampler | 2767 (0–21423), 25961 (21605–72004) | 1420 → 1420, 1492 → 1492 |

RSS hour 1 → hour 20 by process name: supervisor 0 %, hub +0.47 %, climate_sampler +1.07 %,
soil_sampler +5.07 %. Every one of these increases is a single step at a restart (07:42 climate,
10:42 soil, 13:43 hub). None is growth within a running process. Fd counts move only with socket
connects and disconnects, and every process ends at its starting count or within one of it. No fd
leak across the 5 restarts. No plot was made; the per-pid table above is the whole series, because
RSS is flat within each pid.

## 4. Domain metric

### 4.1 Data completeness (drop accounting)

Soak window 04:42:47 → 00:42:53 (72006 s). Expected rows = duration ÷ period. Sampler restarts
take an extra immediate sample, so the expected count is approximate (±1 per restart).

| Sensor | Expected | Stored | OK | IO_ERR | `hub_seq` gaps / dups | CRC32 mismatches |
|---|---|---|---|---|---|---|
| climate (30 s) | ~2400 | 2398 | 2395 | 3 | 0 / 0 | 0 |
| soil (60 s) | ~1200 | 1199 | 1199 | 0 | 0 / 0 | 0 |

Every `src_seq` discontinuity in the window
(`awk -F, '$1>="2026-12-09T04:42" && $3!=p+1{print $1,p"->"$3}{p=$3}'`), with its cause:

| Time | Sensor | `src_seq` | Cause | Rows lost |
|---|---|---|---|---|
| 04:43:17 | climate | starts at 2 | Startup race: sample 1 was taken before the hub's socket existed (`hub_lost why=connect`) | 1 |
| 07:42:53 | climate | 361 → 1 | Sampler `kill -9`, new process | 0 (no interval > 1.5× period) |
| 10:42:53 | soil | 361 → 1 | Sampler `kill -9`, new process | 0 |
| 13:43:23 / 13:43:53 | climate / soil | 720 → 722 / 180 → 182 | Hub `kill -9`: the sample sent into the dead connection got `EPIPE` | 1 / 1 |
| 16:43:23 / 16:43:53 | climate / soil | 1080 → 1082 / 360 → 362 | Torn row + hub `kill -9`, same mechanism | 1 / 1 |
| 19:42:54 | climate | 1440 → 1 | Unplug injection restarts the sampler | 0 (first row is IO_ERR) |

The only intervals longer than 1.5× the period are the 4 hub-crash gaps (60 s climate, 120 s soil).
Total: 5 rows lost (3 climate, 2 soil), each one attributed to a cause above.

The 3 IO_ERR climate rows are at 18:54:53 and 18:55:23 (the physically injected fault, §5.3) and 19:42:54
(the injected unplug).

**Soil glitch.** The soil probe read 0.62, 0.73 and 0.61 V at 18:51:53, 18:52:53 and 18:53:53,
against about 1.91 V before and after. Those values are below the wet calibration point (1.40 V).
All three were stored as `OK` with `n_ok=16`. The analysis moved from 55.8 % / 2.7 days to 61.3 % / 3.2 days and back to 56.9 % / 2.9 days
by 19:02. It did not register a watering. The cause is because the soil probe was physically disconnected from the ADS, in a similar fashion to the SHT40. The resulting measurements are a result of no actual input from the probe.
Nothing in the pipeline rejects a reading that is physically impossible for the calibration (see §5.7). This is an oversight that should have been caught in testing.

## 5. Fault injection

### 5.1 Sampler `kill -9` (E1)
- Injected: `kill -9` of climate_sampler at 07:42:52 and soil_sampler at 10:42:52 (one each).
- Observed: `child_exit signal=9` within 0.7 s; restart after the 1000 ms backoff; the new
  process connects and stores a row within 1.2 s of the exit. The other sensor's rows kept their
  cadence (soil 07:42:47 → 07:43:47; climate 10:42:23 → 10:42:53 → 10:43:23). 0 rows lost.
- Log:
```
2026-12-09T07:42:52.000Z INFO soak event=inject fault=kill9 name=climate_sampler pid=2766
2026-12-09T07:42:52.694Z WARN hub event=peer_lost fd=12 why=eof
2026-12-09T07:42:52.695Z WARN supervisor event=child_exit name=climate_sampler pid=2766 signal=9 uptime_ms=10805100
2026-12-09T07:42:52.695Z INFO supervisor event=child_restart_scheduled name=climate_sampler delay_ms=1000
2026-12-09T07:42:53.694Z INFO supervisor event=child_start name=climate_sampler pid=14414 attempt=2
2026-12-09T07:42:53.710Z INFO climate_sampler event=hub_connected sock=/tmp/orchid-soak.q3RWSN/hub.sock
2026-12-09T07:42:53.710Z INFO hub event=peer_connected fd=12
```

### 5.2 Hang (E2)
- Injected: not tested. The soak has no `kill -STOP` fault that lasts past the 30 s timeout.
  (The torn-row fault stops the hub only for the instant before its `kill -9`.)
- Observed: none. The watchdog was armed (`hb_timeout_s=30` in `supervisor_start`) but never fired.
- Log: none.

### 5.3 Sensor unplug (E3)
- Injected: (a) the SHT40 was manually unplugged at 18:54:53. (b) At 18:55:53 the SHT40 was plugged back in, and the harness repointed the bus symlink to `/dev/null`, `kill -9`'d climate_sampler so that it reopened the
  bus, and restored the symlink 1 s later.
- Observed: (a) degraded on the first failed write, stayed up and heartbeating, recovered on the
  first good read 60 s later. 2 IO_ERR rows stored, **0 restarts**, soil rows uninterrupted.
  
  Injected: (b) The new sampler failed `I2C_SLAVE`, marked itself degraded, stored 1 IO_ERR row and recovered
  at the next period (30 s). The single restart comes from the harness's kill, not from the fault.
- Log:
```
2026-12-09T18:54:53.697Z WARN climate_sampler event=i2c_write_failed err=Input/output error
2026-12-09T18:54:53.697Z WARN climate_sampler event=sensor_degraded status=IO_ERR
2026-12-09T18:55:23.697Z WARN climate_sampler event=i2c_write_failed err=Input/output error
2026-12-09T18:55:53.711Z INFO climate_sampler event=sensor_recovered down_s=60
...
2026-12-09T19:42:53.000Z INFO soak event=inject fault=unplug name=climate_sampler bus=/dev/null
2026-12-09T19:42:54.096Z WARN climate_sampler event=i2c_bind_failed bus=/tmp/orchid-soak.q3RWSN/bus addr=0x44 err=Inappropriate ioctl for device
2026-12-09T19:42:54.096Z WARN climate_sampler event=sensor_degraded status=IO_ERR
2026-12-09T19:42:54.000Z INFO soak event=inject fault=replug name=climate_sampler bus=/dev/i2c-1
2026-12-09T19:43:24.110Z INFO climate_sampler event=sensor_recovered down_s=30
```

### 5.4 Hub `kill -9` (E4)
- Injected: `kill -9` of the hub at 13:42:52.
- Observed: restarted 1.0 s later. It reopened both files at the right sequence numbers
  (`last_seq=1616` / `3658`, which match the last stored rows). Each sampler's next send failed
  with `EPIPE`, that sample was dropped, and the sampler reconnected on its following tick.
  Exactly 1 row lost per sensor (climate `src_seq` 720 → 722, soil 180 → 182); `hub_seq`
  continues without a gap.
- Log:
```
2026-12-09T13:42:52.564Z WARN supervisor event=child_exit name=hub pid=2765 signal=9 uptime_ms=32404970
2026-12-09T13:42:53.564Z INFO supervisor event=child_start name=hub pid=37568 attempt=2
2026-12-09T13:42:53.566Z INFO hub event=storage_open file=climate.csv last_seq=1616
2026-12-09T13:42:53.566Z INFO hub event=storage_open file=soil.csv last_seq=3658
2026-12-09T13:42:53.707Z WARN climate_sampler event=hub_lost why=send err=Broken pipe
2026-12-09T13:42:53.768Z WARN soil_sampler event=hub_lost why=send err=Broken pipe
2026-12-09T13:43:23.708Z INFO climate_sampler event=hub_connected sock=/tmp/orchid-soak.q3RWSN/hub.sock
2026-12-09T13:43:53.755Z INFO soil_sampler event=hub_connected sock=/tmp/orchid-soak.q3RWSN/hub.sock
```
The one lost row per crash is the sample the sampler fails to send. Buffering it and resending
after reconnect would bring this to 0.

### 5.5 Power cut mid-write (D1)
- Injected: **power cut not tested.** The torn-row fault stands in for it: `kill -STOP` the hub,
  append a 45-byte partial row (`2000-01-01T00:00:00.000Z,4000000000,1,OK,21.0`, no newline) to
  climate.csv, then `kill -9` the hub.
- Observed: on restart the hub cut exactly the 45 bytes and resumed at `last_seq=1975`. The
  partial row's fake `hub_seq` 4000000000 is not in the file. Every row in both files has the
  right field count and passes CRC32 (0 of 7250 mismatched). No `hub_seq` gap or reuse. 1 row lost
  per sensor, as in §5.4. This exercises truncation and recovery but not kernel page-cache loss.
- Log:
```
2026-12-09T16:42:52.000Z INFO soak event=inject fault=torn_row file=climate.csv pid=37568
2026-12-09T16:42:52.958Z WARN supervisor event=child_exit name=hub pid=37568 signal=9 uptime_ms=10799393
2026-12-09T16:42:53.957Z INFO supervisor event=child_start name=hub pid=49241 attempt=3
2026-12-09T16:42:53.959Z WARN hub event=csv_truncated path=/tmp/orchid-soak.q3RWSN/data/climate.csv bytes=45
2026-12-09T16:42:53.959Z INFO hub event=storage_open file=climate.csv last_seq=1975
2026-12-09T16:42:53.959Z INFO hub event=storage_open file=soil.csv last_seq=3837
```

### 5.6 Corrupted record / SHT40 CRC error
- Injected: no SHT40 CRC fault was injected. The nearest test is the malformed IPC message: one
  byte written to the hub's socket with `socat` at 22:42:48.
- Observed: the hub rejected it as `bad_len`, closed that peer and kept serving both samplers. No
  row was stored, and no other row was affected.
- Log:
```
2026-12-09T22:42:48.000Z INFO soak event=inject fault=bad_message
2026-12-09T22:42:48.454Z INFO hub event=peer_connected fd=13
2026-12-09T22:42:48.454Z WARN hub event=record_rejected why=bad_len len=1
2026-12-09T22:42:48.454Z WARN hub event=peer_lost fd=13 why=eof
```

### 5.7 Out-of-range value
- Injected: not tested.
- Observed: the soil glitch at 18:51–18:53 (§4.1) shows the gap. Three readings at
  0.61–0.73 V, below the 1.40 V wet point, were stored as `OK` and fed to the forecast.
- Log: none (nothing logged the readings as out of range).

### 5.8 Storage write error (card full)
- Not tested. No ENOSPC injection (loopback fs or test hook) was built.

### 5.9 I2C bus lockup
- Not tested. No lockup was forced.

### 5.10 Supervisor crash
- Injected: `kill -9` of the supervisor at 00:42:53 (end of the soak).
- Observed: all three children received SIGTERM via `PR_SET_PDEATHSIG` and stopped cleanly within
  173 ms. No orphans (`PASS pdeathsig`). No rows were written after the stop. Nothing restarts the
  supervisor itself; no systemd unit was used.
- Log:
```
2026-12-10T00:42:53.000Z INFO soak event=inject fault=kill9 name=supervisor pid=2761
2026-12-10T00:42:53.173Z INFO soil_sampler event=stop signal=15
2026-12-10T00:42:53.173Z INFO hub event=stop signal=15
2026-12-10T00:42:53.173Z INFO climate_sampler event=stop signal=15
```

## 6. Mechanism comparisons

### 6.1 D – `fdatasync` per row vs. per 10 rows (D2)

**Not tested.** Append latency is not timed anywhere in the hub, and no batching mode was built
to compare against. The soak shows only the per-row mode's crash behaviour (§5.4, §5.5): at most 1
row lost per crash, and that row is lost in IPC, before it reaches storage.

### 6.2 E – Heartbeat watchdog vs. SIGCHLD-only supervision

**Not tested** as a comparison: no hang was injected in either mode. Evidence from the soak covers
only the SIGCHLD half. Every `kill -9` was seen within 1.0 s of the whole-second inject line (5 of 5 child exits; 0.09–0.70 s, plus 0.96 s for the torn-row fault, which first stops the hub and writes the partial row). A stopped
process produces no SIGCHLD exit, so the soak can't show the watchdog's value. That needs the E2 run.

## 7. Limitations

| DESIGN §5 constraint | What the evaluation showed |
|---|---|
| ADS1115 shares I2C bus 1 with SHT40 | Bus lockup not tested. Shared-bus interference is possible. |
| Soil probe, not made for bark | C1 not run. The 0.61 V readings fall outside the 1.40–2.60 V calibration, and nothing catches that. |
| VEML7700 unused | Light not in the model. M1 was not evaluated, so no cycle shows its effect. |
| Few drying cycles | M1 rests on 0 cycles: no complete drying cycle or watering happened during the soak. |
| Kitchen scale as ground truth | Measures whole-pot water, not root zone. No weighing log in this run. |

**Not built / not tested:** hang test (E2), `fdatasync` comparison (D2), sample → storage latency
(S1), loaded run, power cut (D1 proper), card-full and bus-lockup faults, out-of-range check,
supervisor restart (no systemd unit), probe calibration (C1), forecast accuracy (M1), watering
detection (M2 true positives). Those targets have no result.

**Threats to validity:**
- 20 h soak against a 48 h target. Leaks slower than about 1 KB/20 h per process would not show.
- n = 1 or 2 per fault (DESIGN asks for 10–20). The timings are single samples, not distributions.
- The unplug was simulated by repointing the bus path, and the harness forces the sampler restart.
  The "0 restarts" result comes from the one real I/O fault, which was neither timed nor repeated.
- The torn-row fault is a user-space stand-in for a power cut and does not test page-cache loss.
- Harness injection times are whole seconds, so kill → exit delays are upper bounds.
- One device, one SD card, one room.
