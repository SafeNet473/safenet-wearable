# SafeNet held-out test: how to run a session

Firmware under test from Session 2 on: `s2-arm20` 12a613f (`main` with the arm-ended-down
limit at 20 deg instead of 40), frozen until the end of the wear day. Session 1 ran `main`,
whose fall code is the same as 70edb92 (anchors_test `final_integration` a874884) at 40 deg.
These tools live on branch `eval-tools`, which includes that firmware.
Shared sheet: SafeNet Test Log (Claude artifact). Raw data: `results/` on each laptop (not in git).

## Plan at a glance

| Session | What |
|---|---|
| S0 | Setup and dry run (~1.5 h). Nothing counts. |
| S1 | All 15 falls, D01 (60 s walk, S1 only), the other activities and confounders once (X01 twice) |
| S2 | On the 20 deg firmware, at least a day after S1: 10 falls (F01, F02, F03 toward and away from the wearing arm, F06, F09-F13), the same activities and confounders in a new order. P1 on the **right** wrist. Optional stress tests X04-X09 last, only if there is time |
| S3 | Normal-wear day: 4-6 h of ordinary life, setup and final dump together (~30 min) |
| Spare | Redo trials lost to a reboot, missing label or bad calibration |

Three people by default (P1-P3, one mat: two at the mat as faller and spotter, the third does
activities; rotate every 5 falls). Pn always wears Wn; W5 is the spare. If a fourth person
joins, set `N_PEOPLE = 4` in `eval/make_test_log.py` (P1-P3's orders do not change). Not
planned (cut 12-02): D02-D04, D06, D17; to restore them, empty `CUT` in the same file.
Per person: 39 trials in S1, 33 (+6 optional) in S2. Compare S1 and S2 only on the falls both
have; replay either session at another arm limit with `python eval/arm_sweep.py S2`.

Commands are the same on Windows, macOS and Linux. Use `python` or `python3`, whichever
your machine has. Run them from the repo folder.

## Once per laptop

```
git fetch
git switch eval-tools
python -m pip install pyserial
cp eval/wearables.example.json eval/wearables.json     (Windows: copy eval\wearables.example.json eval\wearables.json)
python eval/session.py check
```
Fix every line `check` marks FIX. Then plug in each wearable this laptop will run, one at a
time, and run `python eval/session.py ports`: put each board's serial into `usb_serial` in
`eval/wearables.json` (same file contents on every laptop is fine), with its `mesh_id`
(`w=` on the Pi dashboard). Run `check` again: each plugged-in wearable should say "ok".

- Linux: if the port won't open, `sudo usermod -aG dialout $USER`, then log out and in.
- macOS: ports are `/dev/cu.usbmodem...`; nothing to configure, the serial lookup finds them.
- Phones must reach the laptop: same Wi-Fi. Campus Wi-Fi often blocks this; use a hotspot.
  Windows asks once to allow Python through the firewall: allow it.
- Optional, to fetch the Pi's dashboard log automatically: `ssh-keygen`, then copy the key to
  `venkiyer@raspberrypi.local` (`ssh-copy-id` on macOS/Linux). `check --pi` tests it.
- Clock: turn on automatic time sync. If time.is says this laptop is more than 1 s off,
  put the offset in `clock_offset_s` for its wearables.

## Start of a session

```
python eval/session.py start S1
```
Starts one viewer per wearable plugged into this laptop and prints each person's phone
address (W1 on port 8770 ... W5 on 8774, the same all week). Keep the window open; Ctrl-C
stops all viewers. Then, per wearable, on USB:

1. Power-cycle (disconnect battery, plug USB) and check the boot line:
   `stillness 2000 ms (max 600 mg), barometer on (min drop 20 cm)`, threshold 1.232.
2. Wearer stands, arm hanging relaxed and still: press **calibrate**. Wait for `... saved`.
3. Check the **Angle from hanging** tile: under ~10° standing, under ~25° walking a few
   steps. If not, calibrate again.
4. Fill in the Setup row (calibration time, battery, enclosure, mesh id).
5. Unplug, strap on firmly (tape a bare PCB so it cannot rotate; tape over the button header).

## During

- The labeller opens the wearer's address on a phone and taps **Label & do it** just before
  each move, in the order shown. Tap another trial in the list only if the order must change.
- After every fall, wait for the 75 s countdown: an alarm pauses fall detection.
- Wrong label: **undo last**. Board reset on battery: **power cycled**.
- In the sheet: Status Done (and Wrist end for falls).
- Halfway: plug each wearable into its own laptop for ~20 s (it dumps its log), then
  `python eval/session.py end S1 --no-pi` for progress and health.

## End of a session

1. Plug every wearable into its own laptop for ~20 s.
2. `python eval/session.py end S1` (fetches the Pi log, scores, prints health).
3. Anything after `!!` in the health lines gets a Deviations row: crash reboots,
   SOS alarms (red input), baro n/a, IMU stalls.
4. Several laptops: copy every laptop's `results/S1/` files into one `results/S1/` and run
   `end` there.
5. Put `results/S1/S1_results.csv` into the Trials sheet (Event kind to Exclusion reason =
   Trials R:AA), or ask Claude to.

## Normal-wear day (S3)

1. Together: `python eval/session.py start S3` (no trial plan, the viewer only logs).
   On USB, per wearable: check the boot line, calibrate, note the start time and battery in the
   Wear sheet. Unplug, strap on (left wrist), and go about the day.
2. Any alarm: cancel with green, then add an Alarms row (time, what you were doing).
3. End of the day: `start S3` again, plug each wearable in for ~20 s (it dumps its log), note
   the end time and battery, then `python eval/session.py end S3`. Alarms found in the logs
   are in `results/wear_alarms.csv`.

## Where things are

| File | What |
|---|---|
| `results/S1/S1_W1_P1.log`, `.labels.txt` | raw records: never edit |
| `results/S1/plan_S1_P1.json` | that person's trial order (same as the sheet) |
| `results/S1/walk_*.log` | Pi dashboard log (delivery, latency) |
| `results/S1/S1_results.csv` | that session's scored trials |
| `results/S1/S1_unmatched.csv` | labels with no planned trial, alarms with no label |
| `results/S1/S1_health.txt` | reboots, SOS, barometer, IMU per wearable |
| `results/trials_filled.csv` | all sessions together, rebuilt every run |
| `results/S1/viewer_W1.out` | a viewer's own messages, if one stops |

## Rules

- No firmware or threshold changes from Session 1 to the end of the wear day.
- A trial is excluded only for: IMU missing or stalled, reboot during it, no calibration,
  missing or ambiguous label. Never for its result. Optional stress tests left undone are
  blank, not excluded, and never count toward a false-alarm rate.
- Stop any fall that hurts. Falls only onto the mat, with a spotter.
