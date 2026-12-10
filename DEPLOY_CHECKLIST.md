# Pi deploy checklist: full system with the LAN page

A run-through for putting the current build on the Pi with real sensors and checking the LAN
page end to end, including the faults the 48 h soak must show. Replace `user@host` with the Pi's
login. Keep the log from every run: it is the evidence for E3/S3 and the evaluation.

Paths used below (none may contain spaces: the supervisor splits `-c` commands on spaces):

| What | Where |
|---|---|
| Binaries | `/opt/orchid/bin/` |
| UI | `/opt/orchid/ui/orchid_ui.py`, `/opt/orchid/ui/static/` |
| CSV history (SD card) | `/var/lib/orchid/` |
| Status snapshot (tmpfs, never on the card) | `/run/orchid/status.json` |

## A. On the dev machine

- [ ] Build, tests and sanitizers pass (in WSL): `make && make test && make asan`
- [ ] Mark the UI executable in git (the Windows/OneDrive checkout drops the bit):
      `git update-index --chmod=+x ui/orchid_ui.py`
- [ ] Pi has Python 3.9 or newer: `ssh user@host python3 --version`
- [ ] Build and run the whole suite on the Pi's own compiler and Python:
      `make picheck PI=user@host`. This includes `ui/test_orchid_ui.py` and `tests/test_ui.sh`.
      Expect every line to say `all checks passed` / `OK`.

## B. Install on the Pi

```sh
ssh user@host
cd ~/orchid-picheck                       # where picheck built everything
sudo install -d -o "$USER" -g "$USER" /opt/orchid/bin /opt/orchid/ui /var/lib/orchid /run/orchid
install -m 755 build/bin/hub build/bin/climate_sampler build/bin/soil_sampler \
               build/supervisor/supervisor /opt/orchid/bin/
cp -R ui/orchid_ui.py ui/static /opt/orchid/ui/
chmod 755 /opt/orchid/ui/orchid_ui.py
```

- [ ] `/run` is tmpfs: `findmnt -no FSTYPE /run` prints `tmpfs`
- [ ] `/run/orchid` exists and is yours: `ls -ld /run/orchid`. It is gone after a reboot, so
      redo the `install -d` line for it after every reboot (until there is a systemd unit, §G).
- [ ] Sensors are on the bus: `i2cdetect -y 1` shows `44` (SHT40) and `48` (ADS1115)
- [ ] You can open the bus without sudo: `id -nG | grep -w i2c`

## C. Start everything (by hand, first time)

Run from the data directory. The hub's and samplers' default socket (`orchid-hub.sock`) and the
hub's default data dir (`.`) are relative paths. That keeps the hub's command line within the
supervisor's 7-argument limit, with room for the probe calibration.

```sh
cd /var/lib/orchid
/opt/orchid/bin/supervisor \
  -c "hub=/opt/orchid/bin/hub -S /run/orchid" \
  -c "climate=/opt/orchid/bin/climate_sampler" \
  -c "soil=/opt/orchid/bin/soil_sampler" \
  -c "ui=/opt/orchid/ui/orchid_ui.py -d /var/lib/orchid -s /run/orchid" \
  2>> ~/orchid-run.log &
tail -f ~/orchid-run.log
```

Once C1 calibration is measured, use `hub=/opt/orchid/bin/hub -S /run/orchid -W <wet_V> -D <dry_V>`.
That is 7 argv entries, the most the supervisor allows.

Within about 10 s the log should show:

- [ ] `supervisor_start` and four `child_start` lines (hub, climate, soil, ui)
- [ ] hub `event=start ... status_dir=/run/orchid`
- [ ] ui `event=start bind=0.0.0.0 port=8080`
- [ ] hub `peer_connected` twice (one per sampler)
- [ ] No `config_error`, `snapshot_failed` or `exec_failed`

## D. Check the page

- [ ] Snapshot is refreshed every 10 s: `stat -c %y /run/orchid/status.json` (run it twice, 10 s apart)
- [ ] From the Pi: `curl -s localhost:8080/api/status | python3 -m json.tool`
      shows `"hub_stale": false`, `soil.status` and `climate.status` `"OK"`, and plausible values
- [ ] After a few minutes, `curl -s 'localhost:8080/api/history?hours=1'` has numbers (not only
      `null`) in `temp_c`, `rh_pct` and `soil_v`
- [ ] From a phone on the same Wi-Fi, open `http://<pi-ip>:8080` (find the IP with `hostname -I`)
- [ ] The advice card matches the hub's newest analysis line:
      `grep event=analysis ~/orchid-run.log | tail -1`
- [ ] On the phone: tap a chart and the readout stays on screen; switch to **7 days**; open
      **Show as table**. Try dark mode if the phone has it.
- [ ] If the phone can't connect: `ss -tlnp | grep 8080` should show `0.0.0.0:8080`. Then check
      any firewall (`sudo nft list ruleset`, or `sudo ufw status` if installed).

## E. Fault tests (save the log lines and phone screenshots for each)

The climate sampler reads every 30 s, the soil sampler every 60 s, and the snapshot updates
every 10 s, so allow up to about 40 s / 70 s for the page to change.

1. **Unplug the SHT40** for about 2 minutes, then replug.
   - [ ] Log: `sensor_degraded status=IO_ERR` from climate, then `sensor_recovered down_s=N`
   - [ ] Page: Temperature/humidity badge shows `degraded (IO_ERR)`, the temperature and
         humidity tiles show `–`, then it returns to `OK`
   - [ ] No restarts: `grep -c 'child_start name=climate' ~/orchid-run.log` is still 1
2. **Unplug the soil probe / ADS1115** for about 2 minutes, then replug. Same checks for soil.
3. **Both sensors at once** (disconnect the shared I2C lines, or both boards) for about 2 minutes.
   - [ ] Page shows the "Both sensors are failing at once ... I²C bus" banner, which clears on replug
4. **Kill the UI:** `kill -9 $(pgrep -f orchid_ui.py)`
   - [ ] Log: `child_exit name=ui ... signal=9`, then `child_start name=ui` about 1 s later
   - [ ] Page loads again after a refresh; the hub log shows nothing (no restart)
5. **Kill the hub:** `kill -9 $(pgrep -x hub)`
   - [ ] Log: hub `child_exit signal=9` and a restart; samplers reconnect (`peer_connected`)
   - [ ] Page carries on: the restarted hub writes a new snapshot at startup; history has at
         most a row or two missing
6. **Hub hung (stale page):** `kill -STOP $(pgrep -x hub)`, wait 70 s, then `kill -CONT $(pgrep -x hub)`.
   The supervisor's heartbeat timeout is still planned, so nothing will kill the hub. That is
   expected for now.
   - [ ] Page shows "The hub is not reporting. Last update ... ago" and dims the advice
   - [ ] After `CONT` the banner clears within about 10 s
7. **Clean stop:** `kill -TERM <supervisor pid>`. The pid is in the `supervisor_start pid=` line.
   - [ ] Log: every child exits with `code=0`, then `shutdown_complete`
   - [ ] Nothing is left: `pgrep -fa 'orchid|/opt/orchid'` prints nothing; `ss -tlnp | grep 8080` is empty

## F. Boundary and hygiene checks (while running)

- [ ] Only one network listener, nothing outbound: `ss -tunp` shows `LISTEN 0.0.0.0:8080` for
      python3, and the only established TCP connections are from LAN clients to port 8080
- [ ] No stray fds in the UI: `ls -l /proc/$(pgrep -f orchid_ui.py)/fd` shows 0, 1, 2, fd 3 as a
      `pipe:`, and sockets only
- [ ] Nothing written to the card for the snapshot: `findmnt -T /run/orchid` shows tmpfs

## G. Not done yet (needed before the 48 h soak)

- A systemd unit: `WorkingDirectory=/var/lib/orchid`, `RuntimeDirectory=orchid` (recreates
  `/run/orchid` at every boot), `Restart=always`. DESIGN.md §3 lists it as planned.
- The supervisor's 30 s heartbeat timeout (E2) is planned, so a hung child is not yet killed.
- Probe calibration (C1): the hub still uses the placeholder 1.40 V / 2.60 V. Every moisture %
  on the page depends on it.
