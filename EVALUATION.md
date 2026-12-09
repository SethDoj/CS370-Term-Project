# Evaluation – Orchid Sitter (A B Lopez Alvarado, Seth Glasser)

Every result here answers a target committed in DESIGN.md §6, using the same IDs. Misses are
reported as misses. Raw data and scripts live in `tools/eval/` <!-- TODO: create -->; every plot
names the file it was drawn from.

## 0. Summary

| # | Target (DESIGN §6) | Result | Met? |
|---|---|---|---|
| E1 | Restart ≤ 2 s; new row within one interval; other sensor loses 0 rows | TODO | TODO |
| E2 | Hung child killed 30–35 s after last heartbeat | TODO | TODO |
| E3 | Unplug: degrade + recover within one period; 0 restarts | TODO | TODO |
| E4 | Hub `kill -9`: ≤ 1 row lost per sensor per crash | TODO | TODO |
| D1 | Power cut: 0 corrupt rows accepted; ≤ 1 row lost; no `hub_seq` reuse | TODO | TODO |
| D2 | `fdatasync` per row p99 < 50 ms | TODO | TODO |
| S1 | Sample → storage p99 < 250 ms idle, < 500 ms loaded | TODO | TODO |
| S2 | RSS growth < 1 % h1→h48; each process < 1 % CPU | TODO | TODO |
| S3 | 48 h soak, unplug + `kill -9` visible, clean end | TODO | TODO |
| C1 | Probe wet/dry gap ≥ 5× spread in real bark | TODO | TODO |
| M1 | Dry day predicted within ±1 day, every cycle | TODO | TODO |
| M2 | 100 % waterings detected, 0 false | TODO | TODO |

## 1. Setup

<!-- Enough for someone else to reproduce: the exact hardware, software, commit and commands. -->
- Hardware: Raspberry Pi 4 (TODO: RAM), SD card (TODO: make/size/class), SHT40 @0x44 and
  ADS1115 @0x48 on I2C bus 1, capacitive probe in (TODO: bark mix).
- Software: TODO kernel (`uname -a`), OS image, compiler, commit hash under test.
- Load generator: `stress-ng --cpu 4 --timeout …` (TODO: exact command).
- Time source: TODO (NTP on/off during runs; affects any CLOCK_REALTIME comparison).

## 2. Latency (S1, plus restart timing from E1)

**Method.** TODO: where each timestamp is taken (`sample_time_ns` in the sampler; the hub
after `fdatasync` returns), which clock, N samples per condition, duration of each run.

**Data.** For each of idle and `stress-ng --cpu 4`: histogram or CDF plus a table.

| Condition | N | p50 | p90 | p99 | max |
|---|---|---|---|---|---|
| Idle | | | | | |
| Loaded | | | | | |

<!-- Plot: CDF, both conditions on one axis. Say what the tail is (fsync? scheduling?). -->

**Conclusion.** TODO: target met or not; what dominates the tail.

## 3. Resource footprint (S2)

**Method.** TODO: source of the series (hourly supervisor line, or `tools/` sampler of
`/proc/<pid>/status` VmRSS and `/proc/<pid>/stat` utime+stime), sampling interval.

**Steady state** (TODO: which hour window):

| Process | RSS (KB) | CPU % |
|---|---|---|
| supervisor | | |
| climate_sampler | | |
| soil_sampler | | |
| hub | | |

**Over the full soak.** TODO: plot RSS and CPU per process vs. time, 0–48 h, with fault
injections marked. Report RSS at hour 1 vs. hour 48 and the growth %. Note that a restarted
process starts a new RSS line; say which restarts happened.

## 4. Domain metric

<!-- Pick ONE the product lives or dies by. The product is a watering forecast, so M1 is the
honest pick; C1 is the precondition (PROBLEM.md names probe-in-bark as THE risk).
If M1 has too few cycles, report what you have and say so in §7. -->

### 4.1 C1 – Can the probe see drying in bark at all?

**Method / Data / Conclusion.** TODO: 5 readings bone-dry, 5 just-watered, in the real mix;
mean and spread of each; gap ÷ spread.

### 4.2 M1 – Forecast accuracy against weighed ground truth

**Ground truth.** Daily pot weight on a kitchen scale; "dry" = lost 90 % of the water added at
the last watering, relative to dry weight at setup.

| Cycle | Watered | Predicted dry | Actual dry (scale) | Error (days) |
|---|---|---|---|---|
| 1 | | | | |

**Conclusion.** TODO. State the number of cycles explicitly; small-N is a limitation, not a footnote.

### 4.3 Data completeness (drop accounting)

TODO: from the soak, expected rows (duration ÷ period) vs. stored rows per sensor; gaps in
`src_seq`; rows by `status`. Attribute every gap to a cause (injected fault, hub restart, …).

## 5. Fault injection

<!-- One subsection per DESIGN §3 row. Each: what was injected (exact command), what the system
did (with timing), and a REAL log excerpt. Rows still marked planned: say "not tested" and why. -->

### 5.1 Sampler `kill -9` (E1)
- Injected: TODO (`kill -9 $(pidof soil_sampler)`, 20× at random times)
- Observed: TODO (kill → `child_start` distribution; kill → first new row; other sensor's rows)
- Log:
```
TODO paste child_exit signal=9 … child_restart_scheduled … child_start … peer_connected
```

### 5.2 Hang (E2)
- Injected: `kill -STOP` on a sampler.
- Observed: TODO
- Log: TODO

### 5.3 Sensor unplug (E3)
- Injected: TODO (pulled SDA/VCC of each sensor for 10 min, then replugged)
- Observed: TODO (degraded within one period; restart count = 0; other sensor's row count)
- Log:
```
TODO paste i2c_read_failed … sensor_degraded status=IO_ERR … sensor_recovered down_s=N
```

### 5.4 Hub `kill -9` (E4)
### 5.5 Power cut mid-write (D1)
### 5.6 Corrupted record / SHT40 CRC error
### 5.7 Out-of-range value
### 5.8 Storage write error (card full)
### 5.9 I2C bus lockup
### 5.10 Supervisor crash

<!-- Same three bullets each. Injection ideas: a test hook or LD_PRELOAD for card full; a tiny
loopback fs (`mount -o loop` a small image) is the honest way to make ENOSPC. -->

## 6. Mechanism comparisons

### 6.1 D – `fdatasync` per row vs. per 10 rows (D2)

**Method.** TODO: N appends of a real-size row to the SD card in each mode; time each append
including its sync; same card, same filesystem, both idle and loaded.

**Data.** p50 / p99 / max per mode, CDF plot. Also: rows at risk per crash (1 vs. up to 10).

**Conclusion.** TODO: does per-row cost matter at 3 rows/min? (Target: p99 < 50 ms.)

### 6.2 E – Heartbeat watchdog vs. SIGCHLD-only supervision

**Method.** Same fault (`kill -STOP` a sampler) with the heartbeat timeout disabled and enabled.

**Data.** Time to detection and rows lost in each mode.

**Conclusion.** TODO: SIGCHLD alone never sees a hang; this is why the heartbeat pipe exists.

## 7. Limitations

<!-- Close the loop on DESIGN §5, row by row, using what you measured. Then list anything
planned that did not ship. Plain statements, no softening. -->

| DESIGN §5 constraint | What the evaluation showed |
|---|---|
| ADS1115 shares I2C bus 1 with SHT40 | TODO: did the bus-lockup test take out both? |
| Soil probe, not made for bark | TODO: C1 result |
| VEML7700 unused | Light not in the model; TODO: any cycle where that plausibly hurt the forecast |
| Few drying cycles | TODO: M1 rests on N cycles |
| Kitchen scale as ground truth | Measures whole-pot water, not root zone |

**Not built / not tested:** TODO (e.g. hang timeout, hourly status line, LAN page, systemd unit),
and which §6 targets therefore have no result.

**Threats to validity:** TODO (single device, single card, one room's climate, clock sync
during latency runs, injected faults vs. real ones).
