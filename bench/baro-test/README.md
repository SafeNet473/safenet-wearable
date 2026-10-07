# baro-test — LPS33 barometer on the nRF5340 DK

Bring-up of the barometer for fall detection (height change at impact). Uses the LPS33HW we have in hand; the wearable PCB will use the LPS28DFW.

The LPS33 is the water-resistant version of the LPS22HB: same register map, same `WHO_AM_I = 0xB1`. Zephyr has no LPS33 driver, so we use the **`lps22hb`** driver (`compatible = "st,lps22hb-press"`).

This folder is a copy of `zephyr/samples/sensor/lps22hb` (`README.rst` is the sample's original doc), changed to print pressure in Pa at 10 Hz (`src/main.c`).

## Wiring (DK power off while connecting)

| DK | LPS33 breakout (Adafruit) | Note |
|---|---|---|
| VDD | VIN | breakout has its own regulator |
| GND | GND | |
| P1.03 | SCK (= SCL) | `i2c1`, pins come from the DK board files |
| P1.02 | SDI (= SDA) | |
| GND | SDO | address **0x5C** (open = 0x5D, then change `reg` and `@5c` in the overlay) |
| — | CS | leave open (pulled high = I²C mode) |

The overlay `nRF5340dk_lps22hb.overlay` puts the sensor on `&i2c1` at `0x5c` and adds the alias `baro0`.

## Build and flash

```sh
source ~/ncs/env_v3.4.1.sh
export ZEPHYR_BASE=~/ncs/v3.4.1/zephyr
cd ~/safenet/baro-test
west build -b nrf5340dk/nrf5340/cpuapp -d build_baro -p -- \
  -DEXTRA_DTC_OVERLAY_FILE=$PWD/nRF5340dk_lps22hb.overlay \
  -DCONFIG_LPS22HB_SAMPLING_RATE=10
west flash -d build_baro
```

Check the overlay was applied: `grep -A4 "lps22hb@5c" build_baro/baro-test/zephyr/zephyr.dts`.

## Watch it

```sh
python3 tools/baro_view.py         # live graph, 30 s window (keep still 5 s for the baseline)
python3 tools/baro_view.py -w 60   # 60 s window
picocom -b 115200 /dev/serial/by-id/usb-SEGGER_J-Link_001050016669-if02   # raw lines; quit Ctrl-A Ctrl-X
```

`baro_view.py`: `·` raw samples, `█` 2 s moving average, header shows Δ Pa from the baseline and the implied height (11.4 Pa per metre). One program per serial port — close picocom first.

## Results (2026-10-07)

- Baseline ~97,677 Pa (Ann Arbor, ~260 m). Raw noise ±1.5 Pa per sample (~13 cm); 2 s average ±0.3–0.5 Pa (~3–5 cm).
- Desk → floor **+11.3 Pa**, desk → overhead **−11.3 Pa** (~1 m each way). Returns to baseline within ~1 Pa.
- The `lps22hb` driver does **not** enable the chip's low-pass filter (`EN_LPFP`); all smoothing is ours.

## Next: the baro module interface

Wrap the Zephyr sensor API (`sensor_sample_fetch` / `sensor_channel_get`, kPa) in our own module, found via the `baro0` alias so LPS33 → LPS28DFW is an overlay change only:

- init (+ `device_is_ready`), read once (Pa, °C)
- start/stop 10 Hz sampling (`k_timer` + work item) into a ring buffer
- mean over a time window; pressure step around an event = mean(2–4 s after) − mean(2 s before)
- latest value; suspend/resume later (power budget)

Unit tests on `native_sim/native/64` (ztest): ring buffer, window mean, step, unit conversion; the raw read goes through a function pointer so tests can inject fake samples and errors.

## Troubleshooting

| Symptom | Fix |
|---|---|
| `Device … is not ready` | No answer at 0x5C: SDO→GND, SDA/SCL swapped, CS must be open, power |
| Build error `__device_dts_ord_…` | Overlay not applied or `compatible` misspelled |
| Values don't seem to change when moving | Expected by eye (±1.5 Pa noise vs ~11 Pa/m) — use `baro_view.py` and hold each height a few seconds |
| Board prints `Device found: …` | DK still has the RSSI observer — flash `build_baro` |
