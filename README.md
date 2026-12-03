# safenet-wearable

Firmware for the SafeNet **wearable**: fall detection (LSM6DSO(X) + barometer),
the touch "worn" sensor, red/green buttons, voice prompts, battery reporting,
the BLE beacon the anchors locate it by, and the encrypted voice call over an
anchor.

| Path | What |
|---|---|
| `app/` | The wearable app (was `wearable_voice/`). Boards: the SafeNet PCB (`safenet_wearable`) and the breadboard Pro Micro |
| `src/` | The wearable's modules, shared by `app/` and `fall_dk/` (was `wearable/src/`) |
| `boards/safenet/safenet_wearable/` | Board definition for the PCB (`-DBOARD_ROOT=<this repo>`) |
| `fall_sensors.overlay`, `Kconfig.fall` | IMU/barometer devicetree and fall detector settings, shared by both apps |
| `fall_dk/` | Fall detection only, on the nRF5340 DK (was the `wearable/` app) |
| `fall_algo/` | Richard's fall algorithm, submodule (SafeNet473/Nordic_Algo) |
| `bench/` | Bring-up apps: `baro-test`, `imu_test`, `touch_test` |
| `tools/` | Host tools: voice prompt clips (`make_clips.py`), live views (`wearable_view.py`, `touch_view.py`), fall session matching (`fall_session.py`) |
| `docs/` | Power (`HIGH_SLEEP.md`), tuning, not-worn handoff notes |
| `common/` | safenet-common (submodule): protocol, provisioning, shared nRF code |

## Get it

```sh
git clone --recurse-submodules git@github.com:SafeNet473/safenet-wearable.git
```

## Build

nRF Connect SDK 3.4.1, from the NCS directory with its toolchain env sourced.
`BOARD_ROOT` must be on the command line for the PCB (sysbuild needs it).

```sh
cd ~/ncs/v3.4.1
# PCB wearable 91, bench company ID (keeps the other team's wearable 99 out)
west build -p always -b safenet_wearable -d ~/safenet-wearable/build/pcb91 ~/safenet-wearable/app -- \
  -DBOARD_ROOT=$HOME/safenet-wearable -DCONFIG_SN_COMPANY_ID=0xFFFE \
  -DCONFIG_SN_WEARABLE_ID=91 -DCONFIG_SN_REMOTE_CALL=y
# Breadboard Pro Micro
west build -p always -b promicro_nrf52840/nrf52840/uf2 -d ~/safenet-wearable/build/wv2 ~/safenet-wearable/app -- \
  -DBOARD_ROOT=$HOME/safenet-wearable -DCONFIG_SN_COMPANY_ID=0xFFFE
```

Flashing the PCB through the nRF52840 DK: `.claude/skills/flash-wearable-pcb/SKILL.md`.

## Provisioning

A provisioned wearable uses the company ID, wearable ID and voice key the Pi's
setup tool wrote to its flash (`SN SET company=<c> id=<n> key=<hex>` on its
USB console). An unprovisioned one uses the build's `CONFIG_SN_COMPANY_ID`,
`CONFIG_SN_WEARABLE_ID` and the public development key `CONFIG_CIS_DEV_KEY`.

## Related repos

safenet-common (protocol, at `common/`), safenet-anchor, safenet-root,
safenet-rpi.
