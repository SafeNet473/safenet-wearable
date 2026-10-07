# imu_test — LSM6DSO(X) on the nRF5340 DK

> Note (barometer): the zephyr has a driver for the lps33 is just the water-resistant version of the lps22hb. same chip and same register layout, so we can use the driver from the lps22hb. → see `../baro-test/`.

Builds the unmodified Zephyr sample `zephyr/samples/sensor/lsm6dso` with our overlay. The `lsm6dso` driver also works for the LSM6DSOX (same `WHO_AM_I = 0x6C`), but it only does basic reads + data-ready; FIFO and free-fall/wake-up interrupts need ST's `lsm6dsox_STdC` library (`CONFIG_USE_STDC_LSM6DSOX`). IMU work is with teammates.

## Wiring (DK power off while connecting)

| DK | IMU breakout |
|---|---|
| VDD | VIN / VDD |
| GND | GND |
| P1.02 | SDA |
| P1.03 | SCL |
| (optional) free GPIO, e.g. P1.04 | INT1 → add `irq-gpios` to the node |

Address `0x6A` (SDO/SA0 low) or `0x6B` (high). Breakout must have I²C pull-ups.

## Overlay

`nrf5340dk_lsm6dso.overlay`: node `lsm6dso@6a` under `&i2c1`, `compatible = "st,lsm6dso"`, alias `imu0`. The sample finds it with `DEVICE_DT_GET_ONE(st_lsm6dso)` — the `compatible` string must match the binding exactly.

## Build and flash

```sh
source ~/ncs/env_v3.4.1.sh
export ZEPHYR_BASE=~/ncs/v3.4.1/zephyr
cd ~/safenet/imu_test
west build -b nrf5340dk/nrf5340/cpuapp -d build_imu ~/ncs/v3.4.1/zephyr/samples/sensor/lsm6dso -p -- \
  -DEXTRA_DTC_OVERLAY_FILE=$PWD/nrf5340dk_lsm6dso.overlay
west flash -d build_imu
picocom -b 115200 /dev/serial/by-id/usb-SEGGER_J-Link_001050016669-if02   # press RESET; quit Ctrl-A Ctrl-X
```

Expected: `accel x:… y:… z:… ms/2` (one axis ≈ ±9.8 lying flat) and `gyro … rad/s` (≈ 0 at rest). Without `irq-gpios` the build warns about `LSM6DSO_TRIGGER_GLOBAL_THREAD` and the sample polls — fine.

To make it our own app: `cp -r ~/ncs/v3.4.1/zephyr/samples/sensor/lsm6dso/. .`, move the overlay to `boards/nrf5340dk_nrf5340_cpuapp.overlay` (picked up automatically), then build without the source path and without `EXTRA_DTC_OVERLAY_FILE`.

## Troubleshooting

| Symptom | Fix |
|---|---|
| Build error `__device_dts_ord_…` | Overlay not applied or `compatible` misspelled |
| Devicetree syntax error | Every property and every closing `}` needs `;` |
| Sensor not ready / I²C errors | SDA/SCL swapped, wrong address (0x6A ↔ 0x6B), no pull-ups, power |
