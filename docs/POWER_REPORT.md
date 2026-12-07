# Wearable power report — PPK2 measurements, December 2026

Measured with a borrowed Nordic Power Profiler Kit II (PPK2) on wearable PCB **92** (DEVICEID
8AC3C6774FB34B27, R12 removed), 2026-12-03 and 2026-12-06. Unless a section says otherwise, figures
are **idle**: advertising, reminder scans and the fall detector running, no falls, prompts or calls.
Calls and prompts have their own section.

## Summary

- **Idle current on main c329714 (4.2 V): 0.746 mA on LDO/LDO, 0.523 mA with both regulators on
  DC/DC (−30 %)**, touch IC off; add ~0.1 mA with the touch IC on (normal use).
- **Idle runtime on the 320 mAh cell: 15.8 days on LDO/LDO, 20.0 days with REG1 on DC/DC, 21.1 days
  with both** (touch IC on, integrated over the cell's discharge curve from 4.15 to 3.33 V).
- With REG0 on DC/DC the battery current rises only ~5 % as the cell drains (not the ~26 % a
  constant-power load would show), so a single 4.2 V measurement overstates runtime by only ~3 %.
- **DC/DC on either regulator has no measurable effect on accelerometer or barometer noise or offset.**
- The nurse-reminder scan (main c329714) costs **+0.04–0.07 mA** at idle.
- **A real call** (SOS → answered → hung up, ~1 min) costs ~0.24 mAh; talking draws **9.8 mA**.
  **Voice prompts peak at ~600 mA** since the speaker went to 0 dB (cell maximum 640 mA): untested near
  empty (open item 1).
- Firmware (merged into main, b1b7c86): both regulators boot on DC/DC and switch to LDO for the whole
  of an emergency (GRACE and LIVE), back to DC/DC after; checked on the board in a grace and a call.

## Setup

| | |
|---|---|
| Board | Wearable PCB 92 (BMD-340, nRF52840 AAD0), REGOUT0 = 2.7 V, R12 removed |
| Supply / meter | PPK2 in source mode on J2 (VBAT), 4.2 V unless stated; ~90 kS/s; USB-C unplugged |
| Firmware | 12-03: main bec1b92; 12-06: main c329714 (reminders on), float detector, REMOTE_CALL, company 0xFFFE |
| Regulator switching | DCDCEN0 (0x40000580, REG0) and DCDCEN (0x40000578, REG1) written at run time over SWD, read back every arm, checked again at the next arm (no resets seen) |
| Debugger | nRF52840 DK J-Link on the SOICbite, **SWDIO + SWCLK + GND only** (see Pitfalls) |
| Touch IC | held off (SENSE_PWR low) for A/Bs so it can't fire voice prompts; on for the VBAT sweep |
| Tools | `tools/power_bench/` (see its README) |

Method: every config once per round, rounds in alternating order (forward/backward) so drift
cancels; 15 s settle + 45 s window per arm (sweep: 10 + 30 s). Voice prompts are masked (200 ms
moving mean > 4 mA, ±2 s). The PPK2 agreed with the earlier DMM (Keysight 34461A) to within 1 µA on
the REG1 DC/DC delta (−0.150 vs −0.151 mA on 2026-11-18); its absolute scale was not cross-checked
in the same session.

## Results

### Regulator configs, idle, 4.2 V, touch IC off

| REG0 | REG1 | 12-03 (bec1b92) | 12-06 (c329714) | vs LDO/LDO (12-06) |
|---|---|---|---|---|
| LDO   | LDO   | 0.686 mA | **0.746 mA** | — |
| LDO   | DC/DC | 0.536 mA | **0.574 mA** | −0.17 mA (−23 %) |
| DC/DC | LDO   | 0.596 mA | **0.662 mA** | −0.08 mA (−11 %) |
| DC/DC | DC/DC | 0.483 mA | **0.523 mA** | −0.22 mA (−30 %) |

Three rounds each; round-to-round spread ≤ 0.016 mA, except one 12-06 REG1 arm with a 5 s wake-up
(0.633; 0.574 without it). The savings are all in the radio/CPU bursts; the sleep floor (~0.19 mA
median) is the same in every mode, and REG0 DC/DC raises it by ~0.01 mA.

**Reminder scan (12-03 → 12-06):** +0.060 / +0.038 / +0.066 / +0.040 mA in the four configs, close
to the expected 30 ms of receive every 4 s (~0.05 mA). c329714 also changed the fall cancel,
prompts and speaker gain, but those are idle-silent.

### Current vs battery voltage and runtime (touch IC on)

Two passes (down, then up); mean of both.

| VBAT (V) | 4.2 | 4.0 | 3.9 | 3.8 | 3.7 | 3.6 | 3.5 | 3.4 | 3.33 |
|---|---|---|---|---|---|---|---|---|---|
| LDO/LDO (mA)     | 0.845 | 0.864 | 0.848 | 0.836 | 0.845 | 0.831 | 0.841 | 0.843 | 0.843 |
| REG1 DC/DC (mA)  | 0.684 | 0.684 | 0.672 | 0.661 | 0.667 | 0.664 | 0.662 | 0.667 | 0.667 |
| both DC/DC (mA)  | 0.615 | 0.615 | 0.617 | 0.629 | 0.631 | 0.636 | 0.647 | 0.648 | 0.648 |

| Config | Idle runtime, 320 mAh | Effective average | Single-point estimate at 4.2 V |
|---|---|---|---|
| LDO / LDO   | **15.8 days** | 0.842 mA | 15.8 days |
| REG1 DC/DC  | **20.0 days** | 0.668 mA | 19.5 days |
| both DC/DC  | **21.1 days** | 0.632 mA | 21.7 days |

Runtime = Σ (charge in each band of the cell's resting curve, `src/sn_battery.c`) ÷ (current at
that band's voltage), from 100 % (4.15 V) to 0 % (3.33 V; the BQ25185 cuts SYS at ~3.0 V, a small
reserve). The two passes agree within ~±0.02 mA except the last windows at 4.2/4.0 V; runtimes are
good to ±3–5 %. The characterization runs measured 340–380 mAh usable; if that holds, scale by
~1.06–1.18 (both DC/DC: ~22–25 days). Falls, prompts and calls are not included.

### Sensor noise and offset vs regulator mode

Firmware hook `CONFIG_SN_NOISETEST` (`src/sn_noisetest.h`, off by default; byte-identical image when off) keeps running statistics
of the raw samples in RAM, read over SWD. 16 rounds × 4 configs × 8 s windows, interleaved; windows
with a mechanical bump (accelerometer p-p > 3× median) or a prompt dropped: 62 of 64 clean.
Noise = successive-difference sigma (immune to drift).

| REG0 / REG1 | pressure | accel x | accel y | accel z |
|---|---|---|---|---|
| LDO / LDO     | 1.541 Pa | 1.177 mg | 1.126 mg | 1.189 mg |
| LDO / DC/DC   | 1.504 Pa | 1.177 mg | 1.139 mg | 1.206 mg |
| DC/DC / LDO   | 1.528 Pa | 1.173 mg | 1.130 mg | 1.221 mg |
| DC/DC / DC/DC | 1.521 Pa | 1.175 mg | 1.123 mg | 1.196 mg |

Paired per-round ratios vs LDO/LDO are all within ±1.6 %, with rounds split roughly evenly.
Offsets: accelerometer ±0.03 mg; pressure −0.7 Pa in every DC/DC config including REG1-only (which
doesn't supply the sensors), within noise (per-round spread 1.4–2.9 Pa; room pressure moved 16.7 Pa
during the run). Any real pressure offset is < ~1.5 Pa (12 cm), against the fall check's 20 cm.

VCC ripple on a scope (1:1 probe at the SOICbite, full bandwidth): ~30 mV p-p on LDO and REG0 DC/DC
alike, the probe's own noise floor. Not a ripple characterization.

## Firmware change (main b1b7c86, from branch `dcdc`)

- Board devicetree: `&reg0 { status = "okay"; }` and `&reg1` initial mode DC/DC.
- `sn_alarm.c` `apply_power()`: in GRACE (confirmed fall, SOS, a call from the root) and LIVE, every
  stage that booted on DC/DC goes to LDO; back to DC/DC when the alarm ends. A silent fall
  CANDIDATE stays on DC/DC (most are rejected). `CONFIG_SN_ALARM_REG_LDO=n` disables the switching.
- Checked on 92: after boot DCDCEN0 = DCDCEN = 1, idle ~0.6 mA with the touch IC on.
- Checked on 92 (2026-12-06, SOS simulated over SWD by pulling the unpopulated button pins low): 1 s
  into the SOS grace DCDCEN0 = DCDCEN = 0 (LDO); after a green cancel the wearable left the alarm and
  both read 1 again, but the root still went LIVE and placed the call (open item 2).
- Checked in real calls (2026-12-06): DCDCEN0 = DCDCEN = 0 during LIVE, both back to 1 after the call.

## Calls and prompts (4.2 V, main b1b7c86 firmware, SOS over SWD, real call answered on a phone)

| Phase | Time | Mean | Peak |
|---|---|---|---|
| SOS prompt + grace | 4.8 s | 21 mA | 617 mA |
| Live, ringing ("calling" prompt) | 4.6 s | 31 mA | 607 mA |
| Live, answered (talking) | 63.5 s | 9.8 mA | 129 mA |
| After the call ends | 20 s | 2.4 mA | 560 mA |

Whole event SOS → hang-up: 863 mC ≈ 0.24 mAh (0.075 % of 320 mAh); a call alone ≈ 30 h of talk on a full
cell. Audio on the Pi: 0 undecryptable, 5-6 concealed frames per ~11k, mic −34 to −43 dBFS RMS.
**Voice prompts peak at ~600 mA** since the speaker went to 0 dB; the cell's maximum discharge is 640 mA.
Prompts at low VBAT were not tested: the low-VBAT run started while the board was in the unintended
call of open item 2, and was stopped.

## Pitfalls found

- **Debugger VDD link fakes a REG0 problem.** With the DK's SEL/target-sense wiring tying the
  wearable's VDD to the DK side, REG0 on DC/DC read a steady ~19 mA (16 kHz ripple). Gone once the DK
  was on SWD + GND only. Always A/B current that way.
- **PPK2 output turns off a few seconds after its serial port closes.** Keep one process holding the
  port (`ppk_hold.py`) for as long as the board needs power.
- **Setting the PPK2's mode cuts its output**; setting the voltage while on does not.
- **PPK2 commands are lost while it streams** unless the host keeps reading; drain before commanding.
- **J-Link Commander numbers are hex**, including `mem32` counts (`mem32 X 64` reads 100 words).
- **A killed J-Link session leaves the debug port powered** (+1.5 mA); end sessions with `exit`.
- The 2026-11-12 "REG0 DC/DC +1.48 mA" result (older firmware, audio always on, USBD holding the HF
  crystal) is superseded.

## Open items

1. **Prompts at low VBAT**: ~600 mA peaks near empty could pull a real cell under the BQ25185's ~3.0 V
   cutoff and reset the wearable mid-alarm. Test on a drained cell, or consider speaker attenuation.
2. **A wearable-side cancel did not stop the root's call** (REMOTE_CALL test build): an SOS simulated over
   SWD and cancelled 1.7 s later still went GRACE → LIVE on the root 5 s later and rang the site-wide
   number for ~2 min. Check whether the cancel reaches the root on a normal build. Before any SOS/fall
   test, point the wearable's contacts at a test number.
3. Absolute PPK2 vs DMM cross-check in one session, if a figure will be quoted externally.
4. Board-to-board spread: only board 92 was measured.

## Data

`docs/power_data/` (summaries, logs; raw per-arm traces are not in the repo):

| Folder | What |
|---|---|
| `20261203_reg_w92/` | 4 configs × 3 rounds, bec1b92 |
| `20261206_reg_w92_c329714/` | 4 configs × 3 rounds, c329714, **REG0 rows invalid** (debugger VDD link); scope captures in `scope/` |
| `20261206_reg_w92_c329714_swdonly/` | the valid c329714 rerun |
| `20261206_vbat_sweep_w92/` | VBAT sweep 4.2–3.33 V, 3 configs, with `runtime.csv` |
| `noise/20261206_w92_c4c25a4/` | sensor noise A/B, `windows.csv` per window |
| `20261206_call_w92/` | real call: run log, Pi call events, phases in `results.json` |
