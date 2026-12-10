# Orchid Sitter

A Raspberry Pi 3B+ that tells an orchid owner when to water. It reads soil moisture (capacitive probe
through an ADS1115 ADC) and temperature/humidity (SHT40), stores every reading on the SD card, and
serves a status page on the local network at `http://<pi-ip>:8080`.

Five processes run under one supervisor:

| Process | Role |
|---|---|
| `supervisor` | Starts the others, watches their heartbeats, restarts any that crash or hang |
| `climate_sampler` | Reads the SHT40 every 30 s |
| `soil_sampler` | Reads the ADS1115 every 60 s |
| `hub` | Sole writer of `climate.csv` / `soil.csv`, runs the watering forecast |
| `ui` (`orchid_ui.py`) | Read-only web page on port 8080 |

See [PROBLEM.md](PROBLEM.md) for the problem, [DESIGN.md](DESIGN.md) for the architecture, and
[EVALUATION.md](EVALUATION.md) for measured results.

This README goes from a blank SD card to the running system. Allow about 30 minutes.

---

## 1. What you need

- Raspberry Pi 3B+ or greater with power supply and a microSD card (16 GB or more)
- SHT40 breakout (I2C address `0x44`)
- ADS1115 breakout (I2C address `0x48`, ADDR pin tied to GND)
- Capacitive soil-moisture probe (analog output)
- Jumper wires, and a computer on the same network as the Pi

## 2. Wire the sensors

Both boards share I2C bus 1. Power everything from **3.3 V**, not 5 V.
A breadboard is very helpful for wiring everything together without extra effort.

| Pi header pin | Signal | SHT40 | ADS1115 | Soil probe |
|---|---|---|---|---|
| 1 | 3.3 V | VIN | VDD | VCC |
| 3 | GPIO2 / SDA | SDA | SDA | – |
| 5 | GPIO3 / SCL | SCL | SCL | – |
| 6 | GND | GND | GND, ADDR | GND |
| – | – | – | A0 | AOUT |

*NOTE: The soil probe must be connected to the ADS1115.*

The soil sampler reads ADS1115 channel 0 (`A0`). For a different channel or address, see the
flags in §8.

## 3. Flash and boot the Pi

1. On your computer, open **Raspberry Pi Imager** and choose **Raspberry Pi OS Lite (64-bit)**
   (Bookworm or newer).
2. In the Imager's OS customisation settings, set a hostname (e.g. `orchid`), a username and password, your Wi-Fi, and
   **enable SSH**.
3. Write to the card, put it in the Pi, power on, wait about 2 minutes, then from your computer:

```sh
ssh <user>@orchid.local          # or ssh <user>@<pi-ip>
```

Every command from here on runs **on the Pi**.

## 4. Install packages and enable I2C

```sh
sudo apt update && sudo apt full-upgrade -y
sudo apt install -y build-essential git i2c-tools python3
sudo raspi-config nonint do_i2c 0          # enable I2C bus 1 (0 = enable)
sudo usermod -aG i2c "$USER"               # open /dev/i2c-1 without sudo
sudo reboot
```

After the reboot, SSH back in and check:

```sh
python3 --version        # 3.9 or newer
id -nG | grep -w i2c     # prints a line containing i2c
i2cdetect -y 1           # the grid shows 44 and 48
```

If `44` or `48` is missing, recheck the wiring before going on. The software can't read a sensor
the bus can't see.

Optional, only needed for `make soak` and `make memcheck`: `sudo apt install -y socat valgrind`.

## 5. Build and test

```sh
cd ~
git clone https://github.com/SethDoj/CS370-Term-Project.git
cd CS370-Term-Project
make            # prints "cc: gcc 12.x | std: -std=c2x" on Bookworm; that is expected
make test       # unit tests, supervisor/UI script tests, Python UI tests
make asan       # same tests under AddressSanitizer + UBSan
```

All three must finish without an error. `make test` ends with the UI tests printing `OK`.

## 6. Install

The paths below must not contain spaces: the supervisor splits each child's command line on spaces.

```sh
sudo install -d -o "$USER" -g "$USER" /opt/orchid/bin /opt/orchid/ui /var/lib/orchid /run/orchid
install -m 755 build/bin/hub build/bin/climate_sampler build/bin/soil_sampler \
               build/supervisor/supervisor /opt/orchid/bin/
cp -R ui/orchid_ui.py ui/static /opt/orchid/ui/
chmod 755 /opt/orchid/ui/orchid_ui.py
```

| Path | Holds |
|---|---|
| `/opt/orchid/bin/` | The four binaries |
| `/opt/orchid/ui/` | Web page script and static files |
| `/var/lib/orchid/` | `climate.csv`, `soil.csv`: the history, on the SD card |
| `/run/orchid/` | `status.json`, rewritten every 10 s. `/run` is in RAM, so this saves card wear. It is **gone after every reboot.** |

## 7. Run

The hub and samplers find each other through `orchid-hub.sock` in the current directory, and the
hub writes its CSVs there, so start the supervisor **from the data directory**:

```sh
cd /var/lib/orchid
nohup /opt/orchid/bin/supervisor \
  -c "hub=/opt/orchid/bin/hub -S /run/orchid" \
  -c "climate=/opt/orchid/bin/climate_sampler" \
  -c "soil=/opt/orchid/bin/soil_sampler" \
  -c "ui=/opt/orchid/ui/orchid_ui.py -d /var/lib/orchid -s /run/orchid" \
  2>> ~/orchid-run.log &
tail -f ~/orchid-run.log
```

Within about 30 s the log should show:

- `event=supervisor_start ... hb_timeout_s=30`, then four `event=child_start` lines
- hub `event=start ... soil_wet_v=1.400 soil_dry_v=2.600`
- ui `event=start bind=0.0.0.0 port=8080`
- hub `event=peer_connected` twice (one per sampler)
- no `config_error` or `exec_failed`

A `climate_sampler event=hub_lost why=connect` line right at startup is normal: the sampler
started before the hub's socket existed, and it reconnects on its next tick.

Press Ctrl-C to leave `tail`. The system keeps running.

## 8. Open the page

From the Pi:

```sh
curl -s localhost:8080/api/status | python3 -m json.tool
```

`hub_stale` is `false`, and `soil.status` and `climate.status` are `"OK"`. Then find the Pi's
address with `hostname -I` and open `http://<pi-ip>:8080` on a phone or laptop on the same
network. The page shows the watering advice, current readings, per-sensor health, and charts. The
charts fill in over the first hour.

## 9. Calibrate the soil probe (recommended)

The moisture % and forecast use placeholder calibration (1.40 V wet, 2.60 V dry). To fix it, put
the probe in your bark mix. Read the `volts` column of `/var/lib/orchid/soil.csv` once with the
mix bone dry and once just after watering, then restart with the measured values:

```sh
-c "hub=/opt/orchid/bin/hub -S /run/orchid -W <wet_volts> -D <dry_volts>"
```

That is 7 argv entries, the most the supervisor allows per child.

**Flag reference** (defaults in brackets; run any binary with a bad flag to print its usage):

| Program | Flags |
|---|---|
| `supervisor` | `-c "name=/path/prog args…"` (one per child, up to 7 argv each), `-t` heartbeat timeout s [30] |
| `hub` | `-s` socket [`orchid-hub.sock`], `-d` data dir [`.`], `-S` status dir, `-W` wet V [1.40], `-D` dry V [2.60] |
| `climate_sampler` | `-b` bus [`/dev/i2c-1`], `-a` addr [`0x44`], `-s` socket, `-i` interval s [30] |
| `soil_sampler` | `-b` bus [`/dev/i2c-1`], `-a` addr [`0x48`], `-c` channel [0], `-s` socket, `-i` interval s [60] |
| `orchid_ui.py` | `-d` data dir (required), `-s` status dir (required), `-b` bind [`0.0.0.0`], `-p` port [8080] |

## 10. Stop, restart, reboot

```sh
kill -TERM $(pgrep -x supervisor)     # clean stop: every child exits code=0, then shutdown_complete
```

The CSVs persist, and the hub continues the sequence numbers on the next start.

**After a reboot**, `/run/orchid` no longer exists and nothing starts the system automatically.
Recreate the directory and repeat §7:

```sh
sudo install -d -o "$USER" -g "$USER" /run/orchid
```

**Start at boot (NOT RECOMMENDED, untested).** The repo has no systemd unit yet. This one matches the
manual command and recreates `/run/orchid` at each boot. Save it as
`/etc/systemd/system/orchid.service`, replacing `<user>`:

```ini
[Unit]
Description=Orchid Sitter
After=network.target

[Service]
User=<user>
WorkingDirectory=/var/lib/orchid
RuntimeDirectory=orchid
ExecStart=/opt/orchid/bin/supervisor -c "hub=/opt/orchid/bin/hub -S /run/orchid" -c "climate=/opt/orchid/bin/climate_sampler" -c "soil=/opt/orchid/bin/soil_sampler" -c "ui=/opt/orchid/ui/orchid_ui.py -d /var/lib/orchid -s /run/orchid"
KillSignal=SIGTERM
Restart=always

[Install]
WantedBy=multi-user.target
```

```sh
sudo systemctl daemon-reload && sudo systemctl enable --now orchid
journalctl -u orchid -f
```

Stop any copy started by hand first, or the two will fight over the socket and port 8080.

## 11. Troubleshooting

| Symptom | Check |
|---|---|
| `i2cdetect` shows nothing | I2C not enabled (§4), or wiring: SDA/SCL swapped, or no 3.3 V/GND |
| Log shows `sensor_degraded status=IO_ERR` | Sensor not answering: loose wire or wrong address. The sampler keeps retrying and logs `sensor_recovered` when it comes back. No restart is needed. |
| Log shows `Permission denied` on `/dev/i2c-1` | User not in `i2c` group, or you didn't log out and back in after `usermod` |
| `config_error` in the log | A typo in a `-c` command, or more than 7 argv entries for one child |
| Page says "hub is not reporting" | `/run/orchid` missing (after a reboot), or the hub is stopped: `pgrep -a hub` |
| Page won't load from the phone | `ss -tlnp \| grep 8080` should show `0.0.0.0:8080`; phone must be on the same network |
| Both sensors degraded at once | Likely an I2C bus lockup (the page shows a banner). Power-cycle the Pi. |

## 12. Going further

- [DEPLOY_CHECKLIST.md](DEPLOY_CHECKLIST.md) has the full on-device check, including unplug,
  `kill -9` and hang fault tests and boundary checks.
- `make soakcheck` is a 1-hour miniature of the soak. `make soak` runs the full soak (20 h by
  default, `SOAK_HOURS=48` for 48 h) and injects a fault every 3 h. It uses the real sensors and
  appends to `data/log.txt`. Stop the running system first.
- `make picheck PI=<user>@<host>` builds and tests on the Pi from a development machine.
