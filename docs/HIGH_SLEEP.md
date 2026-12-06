# high_sleep: make the wearable sleep as much as possible

For the staged changes prepared on 2026-11-05 (measurement alignment,
30-second diagnostic batching, logging stack and optional profiling), see
[SYSTEM_TUNING.md](SYSTEM_TUNING.md). The measurements below describe the
earlier interrupt implementation.

Branch `high_sleep` (from `fall-alert` at `8a66c88`) in anchors_test. Work only
here, so `fall-alert` and `voice-mesh` keep the firmware that works today. Merge
back only once power and fall detection are verified (section 6).

`fall_algo/` (the Nordic_Algo submodule) stays at `cb24a42` on this branch and is
not edited. Like `main.c` and `barometer.c` before it, the wearable builds its own
copy of what it changes: `wearable/src/imu_fifo.c` replaces
`fall_algo/src/imu_fifo.c` (see `wearable/CMakeLists.txt`). Make changes there,
in `sn_baro.c` and in `fall_task.c`.

**Goal:** the nice!nano wearable keeps full fall detection (IMU at 208 Hz,
barometer check) but wakes the CPU as rarely as possible, and we can show the
saving as a lower average current.

## 1. What is already done (works, committed)

- **IMU interrupt** (`wearable/src/imu_fifo.c`): the LSM6DSO raises INT1 when
  its FIFO holds 26 samples (125 ms at 208 Hz), and the acquisition thread drains
  the FIFO on that interrupt instead of every 10 ms. If no interrupt comes within 250 ms (loose wire) it drains anyway, so
  samples are late, never lost. Without `irq-gpios` it polls every 10 ms as before.
- **Pin.** INT1 is on **P0.11 (D7)**, in
  `boards/promicro_nrf52840_nrf52840_uf2.overlay`. **Not P0.24**: with INT1 wired
  there a red LED lit and the IMU stopped answering on I2C. The firmware never
  touches P0.24, so something on the board or breadboard is on that pin. LE Audio
  also needs P0.24 for the mic.
- **Counters.** The 10 s stats line ends with `irq= irq_timeout= peak=`
  (`imu_fifo_get_irq_stats()` in `imu_fifo_irq.h`).

Verified so far: the sample path (no drops, no overruns, no bus errors, INT1
firing at the expected rate). **Not verified yet:** test falls with this build,
and any current measurement. Until both are done this stays on `high_sleep`.

Measured on 2026-11-04 (wearable 64, on USB):

```
bus_err=0 ovr=0 drops=0 irq=6145 irq_timeout=385 peak=69
bus_err=0 ovr=0 drops=0 irq=6226 irq_timeout=385 peak=69   <- +81 per 10 s, no fallbacks
```

## 2. Wiring (do not add anything else)

| IMU (LSM6DSO) | nice!nano | | Barometer (Adafruit LPS33) | nice!nano |
|---|---|---|---|---|
| VIN | VCC (3.3 V) | | VIN | VCC (3.3 V) |
| GND | GND | | GND | GND |
| SDA | P1.04 | | SDI | P1.04 |
| SCL | P1.06 | | SCK | P1.06 |
| I1 / INT1 | **P0.11** | | SDO | GND (address 0x5c) |
| CS, DO, INT2 | **nothing** | | CS, INT, 3Vo | nothing |

Lessons from 2026-11-03/04, each one cost an hour:

- Extra wires on the IMU (SDO, CS, a wire on the wrong pin) keep it off the bus:
  `IMU not answering ... WHO_AM_I 0x00`. Four wires plus INT1 is all it needs.
- Never leave logic-analyzer probes on INT1 while powering up: their inputs pull
  the line high and the IMU may not start. Probe after boot.
- Breadboard contacts shift when you move one wire. If the IMU disappears after a
  change, reseat all four first.
- The barometer is only started after the IMU answers, so "no BARO lines" usually
  means the IMU failed, not the barometer.

## 3. Build, flash, check

```
source ~/ncs/env_v3.4.1.sh; export ZEPHYR_BASE=~/ncs/v3.4.1/zephyr
cd wearable
west build -b promicro_nrf52840/nrf52840/uf2 -d build_promicro
```

Flash: double-tap reset (the `NICENANO` drive appears), then
`cp build_promicro/wearable/zephyr/zephyr.uf2 /run/media/$USER/NICENANO/`.
A chmod / "No such file" error right after the copy is normal: the board reboots.
A single reset press boots the firmware; two quick ones land in the bootloader.

Console: `picocom -b 115200 /dev/ttyACM0` (quit: Ctrl-A Ctrl-X). Opening it dumps
the stored event log first (several seconds); press reset once with picocom open
to see the boot lines. A good boot:

```
wearable: IMU answered on try 1, driver init 0
baro: LPS33 at 0x5c: 25 Hz, low-pass ODR/9
IMU INT1 on pin 11: FIFO drained every 26 samples (fallback 250 ms)
fall: fall detector running (208 Hz FIFO -> 200 Hz detector, threshold 1.232)
```

Every 10 s check: `bus_err=0 ovr=0 drops=0`, `irq` up by about 208 / watermark
x 10, `irq_timeout` not moving.

## 4. Measure the current (oscilloscope + shunt)

Unplug USB (on USB the board runs from USB). Power from a LiPo or a bench supply
(3.7-4.2 V) into **BAT+**, with a **10 ohm** resistor in the ground lead:

```
supply (+) ------------------> nice!nano BAT+
supply (-) ---[ 10 ohm ]-----> nice!nano GND
             ^          ^
       probe GND     probe tip        1 mA = 10 mV
```

Scope: DC coupling, probe at 1x, 2-5 mV/div, 100-200 ms/div, averaging or
high-res on. Use the **mean** over a few seconds: mean volts / 10 = amps.
Expect a flat idle level, tall short spikes every 100-150 ms (BLE advertising),
and small bumps for CPU wake-ups. Below about 100 uA the scope is near its noise
floor: good for before/after comparisons, not for absolute sleep current.

Record the mean and a screenshot **before** each change and after it, in the same
setup. That table is the result of this branch.

## 5. What to do, in order (one change, then measure, then the next)

Where the CPU wakes today, per second:

| Source | Wake-ups/s | Where |
|---|---|---|
| Barometer poll | **50** | `BAROMETER_POLL_MS 20` in `wearable/src/imu_fifo.c` |
| BLE advertising | about 7-10 | `ADV_PARAM` in `wearable/src/main.c` (100-150 ms) |
| IMU INT1 | about 8 | `FIFO_WATERMARK 26` in `wearable/src/imu_fifo.c` |
| Log lines over USB | 2+ | `GRAV`/`BARO` every second in `wearable/src/fall_task.c` |

**A. Barometer from its FIFO (biggest win, no new wire).** The LPS33HW has a
32-sample FIFO (1.28 s at 25 Hz). Put it in FIFO/stream mode at init
(`wearable/src/sn_baro.c`, our file) and empty it on the IMU's wake-up instead of
polling every 20 ms (the barometer branch of the acquisition loop in
`imu_fifo.c`). Register names to check in the LPS33HW datasheet: `CTRL_REG2`
`FIFO_EN`, `FIFO_CTRL` (mode + watermark), `FIFO_STATUS` (level), then read
`PRESS_OUT_XL..` once per stored sample. The fall check must still see every
sample: compare the `BARO h=` lines and the baro drop in a test fall before/after.

**B. Bigger IMU watermark.** `FIFO_WATERMARK` 26 -> 104 (0.5 s) or 208 (1 s).
The register is 9 bits (WTM8 in `FIFO_CTRL2` bit 0 for values over 255). **Also
raise `SAMPLE_QUEUE_DEPTH` (now 128) above the watermark**, or one drain overflows
the queue: watch `drops=`. Keep `IRQ_FALLBACK_MS` at about twice the watermark
time. Fall detection already looks at a 1.5 s window, so 1 s batches are fine;
verify with test falls.

**C. Battery build.** No per-second log lines, no USB console when on battery
(for example an `EXTRA_CONF_FILE=battery.conf` with logging off). Keep the USB
build for debugging. Check what the board's CDC-ACM defaults need to turn off.

**D. Only if A-C are not enough:** slower advertising when idle (it must stay fast
enough for the anchors' 1 s sightings window and for alerts), then lower IMU
power modes. Talk to Yagho before changing advertising: location and alerts
depend on it.

## 6. Done means

1. Mean current before and after each step, same setup, in a table here.
2. `bus_err=0 ovr=0 drops=0`, `irq_timeout` flat, over 10 minutes.
3. With the final build, fall detection behaves as on `fall-alert`: the same
   test falls are detected and arm swings are not (at least 5 of each).
4. The root still locates the wearable and gets its alerts.

Commit everything on `high_sleep` in anchors_test. Do not commit inside
`fall_algo/` or push to Nordic_Algo from this work.

## 7. Results on the PCB wearable (2026-11-12)

Wearable #1 (safenet_wearable, ID 91) powered from a 4.2 V bench supply on
VBAT (J2), not a cell; USB unplugged, Keysight DM34461A in series with VBAT on the 100 mA range (see
LE_Audio/DMM.md), SOICbite clip still attached. Means of 70 s at NPLC 10
unless noted. One change per row, cumulative.

| Build | VBAT mean | Wake-up spikes | Notes |
|---|---|---|---|
| pcb-integration as merged (INT1 26, LPS28DFW FIFO, I2C 400 kHz) | 5.89 mA | 65/s, mostly 8 ms apart | audio path always on |
| Amp SD_MODE low (SWD test only) | 3.70 mA | | MAX98357A on VSYS: 2.2 mA |
| Audio path only for prompts and live calls | 2.74 mA | 20/s | floor 1.5-1.6 mA |
| INT1 watermark 104 (0.5 s) + burst FIFO reads | 2.36 mA | 13.5/s | 2 INT1 wake-ups/s, 104 samples each |
| USB device enabled only while VBUS is present | 1.11 mA | | floor 1.61 -> 0.32 mA: USBD enabled with no cable kept the HF crystal on |
| GPIO edges by SENSE, not 4 GPIOTE IN channels | 1.10 mA | | floor 0.29-0.30 -> 0.28 mA |

Regulators, switched at run time over SWD (DCDCEN0/DCDCEN), idle: LDO/LDO 2.69
mA, REG1 DC/DC +0.13 mA, REG0 DC/DC +1.48 mA. The REG1 row was confounded by the
touch pin's pull-down (worn = +0.2 mA); re-measured 2026-11-18 with the touch
state controlled, REG1 DC/DC is -0.15 mA (-20 % of 0.75 mA). With the PPK2 on
2026-12-06 (main c329714, docs/POWER_REPORT.md): REG1 DC/DC -0.17 mA, REG0 DC/DC -0.08 mA, both
-0.22 mA (-30 % of 0.75 mA); the old REG0 +1.48 mA was not reproduced (older firmware). Both stages
now boot on DC/DC (board .dts). In an emergency (grace, call) the app puts both back on LDO
(sn_alarm.c, CONFIG_SN_ALARM_REG_LDO).

Checked with the 104 watermark: bad_tags, bus_errors, overruns, queue_drops
and irq_timeouts all 0; the detector took 2,080 samples and gave 2,000 per
10 s with 0 resets. Without dropping INT1 events that arrive during a drain,
every batch woke the thread a second time for 0-4 samples (38 wake-ups per
10 s instead of 20); imu_fifo.c now drops them and counts them (irq_stale).
Not done yet: test falls with this build (section 6, item 3).

Other floor checks (all over SWD, same setup): the BQ25185 is 4 uA in
battery-only mode (datasheet IQ_BAT), and powering the AT42QT1011 off
(SENSE_PWR) saves 0.11-0.14 mA, mostly its measurement bursts, but it is
the worn sensor and recalibrates on power-up, so it stays on. A power
cycle with the clip off and no SWD access gave the same floor as with the
debugger attached, so SWD access does not skew these numbers.

USB: the console enumerates when a cable is plugged in while the board runs
(no reboot), and USBD switches off with the HF crystal when it is pulled
(checked 2026-11-12). Bench note: /CE is pulled low by R13, so the BQ25185
charges into VBAT whenever USB is present. With a bench supply on VBAT, drive
P1.10 (/CE) high first (over SWD: P1 OUTSET 0x50000808 = 0x400, PIN_CNF[10]
0x50000A28 = 3), or take the supply off. On wearable #1 the missing TS
resistor also blocks charging (TS fault), but don't rely on it.

Sensor settings, switched at run time with the CONFIG_SN_POWERTEST hook
(wearable/src/sn_powertest.h; floor = median of a fast capture):

| Setting | Floor | Average |
|---|---|---|
| IMU high-performance on, barometer AVG 32 (current setup) | 0.29 mA | 1.09 mA |
| IMU high-performance off (CTRL6_C XL_HM_MODE) | 0.23 mA | 1.06 mA |
| Barometer AVG 16 / 8 / 4 | 0.32 / 0.30 / 0.28 mA | within noise |

IMU high-performance off saves about 0.06 mA but raises the accelerometer
noise; it needs the fall checks re-validated before it goes in. Barometer
averaging makes no measurable difference. The fall detector's compute (about
55 ms per 0.5 s batch, roughly 0.6 mA) is now the largest item.

Fall detector cost, double vs float (2026-11-12, wearable #1, bench builds
with CONFIG_SN_POWERTEST, which counts DWT cycles per sample through
acquisition_push_lsm6dsox_sample(); read sn_fall_cycles over SWD):

| Build | Cycles/sample (mean) | CPU | VBAT mean |
|---|---|---|---|
| double (default) | 18,262 | 285 us/sample, 59 ms/s | 1.10 mA |
| float (CONFIG_SN_FALL_FLOAT, = fall_algo's FALL_USE_FLOAT) | 5,445 | 85 us/sample, 18 ms/s | 0.84 mA |

The Cortex-M4F FPU is single precision only, so double is emulated in
software. fall_algo's own check (tests/check_precision.py; on this host it
needs -iquote instead of -I, because src/features.h shadows glibc's
<features.h>) passes on its synthetic streams: 60,000 samples, identical
trigger/decision indices and labels, score error <= 1.2e-4. It is synthetic
only: float stays off until it is checked on real recordings.

