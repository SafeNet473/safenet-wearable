# Power bench tools (PPK2 + J-Link)

Bench scripts behind `docs/POWER_REPORT.md`. Wearable PCB on a Nordic PPK2 in source mode (VOUT → J2
VBAT, GND → J2 GND), the nRF52840 DK's J-Link on the SOICbite with **SWDIO, SWCLK and GND only**, the
wearable's USB-C unplugged (the BQ25185 would charge into the PPK2).

Setup: `python3 -m venv .venv && .venv/bin/pip install ppk2-api numpy`. Environment overrides:
`PPK2_PORT` (the PPK2's `-if01` serial port under /dev/serial/by-id), `JLINK_USB` (J-Link serial,
noisetest/noise_bench only; ppk_reg_bench uses the default J-Link).

| Script | What |
|---|---|
| `ppk_hold.py` | Keep the PPK2 output on and log 1 s means until a stop file exists. `--setmode` on a cold start only. |
| `ppk_reg_bench.py` | Regulator A/B: REG0/REG1 switched over SWD, current per arm, optional VBAT sweep (`--volts`), `--configs 00,01,11`, `--keep-sense`, `--no-raw`, `--hold-after STOPFILE`. Refuses any other DEVICEID (`--devid`). |
| `runtime_from_sweep.py` | Idle runtime per config from a sweep folder and the cell curve in `src/sn_battery.c`. |
| `noisetest.py` | Clear/read the firmware's `sn_noisetest` block (`CONFIG_SN_NOISETEST`); `window 30` prints mg/Pa/°C stats. |
| `noise_bench.py` | Sensor noise A/B across regulator configs: short interleaved windows, bump/prompt rejection, paired ratios. |
| `call_test.py` | **Places a real call.** SOS over SWD (button pin pulled low), PPK2 current for the whole call, regulators read in grace/after, call phases from the Pi's `safenet-voice` log over SSH. Point the wearable's contacts at a test number first. |
| `prompt_lowv.py` | SOS prompt at falling VBAT with a reset check (RTC1 counter). **Cancels on the wearable, which did not stop the root's call on a REMOTE_CALL build**: same precaution. Check the Pi has no call in progress first. |

PPK2 behaviour these scripts work around:
- The DUT output turns **off a few seconds after the serial port closes**: one process must hold the port.
- `use_source_meter()` (SET_POWER_MODE) **cuts the output**; `set_source_voltage()` while on does not.
- Commands sent while it streams are dropped unless the host keeps reading: send stop and drain first.

J-Link Commander reads numbers as **hex**, counts included (`mem32 X 64` reads 100 words). End every
session with `exit`: a killed session leaves the target's debug port powered (+1.5 mA).
Find the noise block's address with `arm-zephyr-eabi-nm build/<dir>/app/zephyr/zephyr.elf | grep ' sn_noisetest$'`.
