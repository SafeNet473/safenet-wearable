---
name: flash-wearable-pcb
description: Build and flash firmware onto the SafeNet wearable PCB (u-blox BMD-340, board safenet_wearable) over SWD with an nRF52840 DK as the J-Link. Use when asked to flash, program, reflash or debug a wearable PCB, or when JLinkExe cannot connect, verify fails, or a flash seems to do nothing.
---

# Flash the SafeNet wearable PCB with the nRF52840 DK

Read all of "Rules" first. Most failed flashes come from skipping one of them.

## Rules

1. **Never full-erase the board.** No `west flash --erase`, `nrfjprog --recover/--eraseall`, or UICR erase.
   It resets REGOUT0 to 1.8 V (the DK would then over-drive it at 2.7 V) and wipes the u-blox
   factory BLE MAC at UICR 0x10001080. Flash only with `JLinkExe` + `loadfile`, which erases just
   the pages it writes. Do NOT use `west flash` for this board.
2. **Identify the board BEFORE flashing.** The wearable ID (`CONFIG_SN_WEARABLE_ID`) is compiled into
   the firmware, so flashing erases it. Read the chip first (see "Which board is this") and tell the user.
3. **SWD at 100 kHz only.** The SOICbite link gives random bit errors at higher speeds. Trust only
   verified writes ("Verifying flash ... Done"). A failed verify/program: just retry (it has taken 3 tries).
4. **One J-Link user at a time.** A leftover `JLinkRTTLogger`/`JLinkExe` holds the probe and the next
   connect fails with "Cannot connect to the probe". `pgrep -a JLink`, and ask the user before killing
   one they started. If `lsusb` shows no SEGGER device the DK is unplugged or unpowered.
5. **Run JLinkExe non-interactively**: `-NoGui 1 -CommandFile <file>`. Never an interactive prompt.

## Hardware (what must be true)

- DK: SW9 = **USB** (high-voltage mode), both USB ports plugged in. The DK's own REGOUT0 is 2.7 V
  permanently to match the wearables (all PCBs are at REGOUT0 = 2.7 V; no need to check before flashing).
  Set SW9 back to VDD before flashing Argons (3.3 V parts).
- Wire the wearable's debug header JP1 (SOICbite: 1 VCC, 2 SWCLK, 3 IMU_INT1, 4 SDA, 5 SCL,
  6 RESET_N, 7 SWDIO, 8 GND) to the DK's **P20** (2.54 mm): wearable VCC -> P20 pin 3 (SWD1_VTG,
  NOT pin 1, and no pin 1-3 jumper), SWDIO -> pin 4, SWCLK -> pin 5, GND. The DK ignores SWD
  until pin 3 sees the target's voltage. The wearable must be powered (battery/VBAT or USB).
- The J-Link on this DK reports VTref = 3.3 V whatever the target is; ignore it.
- If it connects to the DK's own chip instead of the wearable ("no target" / the DK's DEVICEID
  EED05364421963D9), VCC is not reaching pin 3: reseat the SOICbite clip, power the wearable.
  A powered-off wearable can back-power through the SWD pull-ups and keep the DK routed to P20.
  Pull the pin 3 wire to get the DK's own chip back.

## Which board is this

```
printf 'connect\nmem32 0x10000060 2\nmem32 0x10001080 2\nexit\n' > id.jlink
JLinkExe -device NRF52840_XXAA -if SWD -speed 100 -autoconnect 1 -NoGui 1 -CommandFile id.jlink
```
DEVICEID (0x10000060, low word first) and the factory MAC (0x10001080). Map:

| DEVICEID | MAC ends | Wearable ID |
|---|---|---|
| 22645B0C88839BC1 | 5C:B9 | 91 (PCB #1) |
| 8AC3C6774FB34B27 | 5C:BB | 92 |
| A85EC3C8FD0328C2 | 5C:BA | 93 |
| ACAB733A20ECBAB7 | 5C:A6 | 94 |
| AE55CF85834342C8 | 5C:A7 | none yet |

If DEVICEID is the DK's own (EED05364421963D9) you are talking to the DK, not the wearable.
Do not guess an ID. If the board is not in the table, ask the user.

## Build

Needs NCS v3.4.1: its toolchain environment sourced (each machine has its own way, e.g. the
nRF Connect toolchain's env script) and `ZEPHYR_BASE` pointing at its `zephyr/`. Without
`ZEPHYR_BASE`, `west build` outside the NCS folder fails with "unknown command build".
Run the commands below from the root of this repo. `BOARD_ROOT` must be on the command line
(sysbuild ignores the app's own).

Voice wearable app:
```
export ZEPHYR_BASE=<NCS v3.4.1>/zephyr     # after sourcing the toolchain environment
west build -p always -b safenet_wearable -d build/pcb91 app -- \
  -DBOARD_ROOT=$PWD -DCONFIG_SN_COMPANY_ID=0xFFFE -DCONFIG_SN_WEARABLE_ID=91 -DCONFIG_SN_REMOTE_CALL=y
```
- `-DCONFIG_SN_WEARABLE_ID=` must be the board's ID from the table.
- `-DCONFIG_SN_COMPANY_ID=0xFFFE` for bench use, or anchors hear the other team's wearable 99.
- Use a fresh build dir per ID (e.g. `build/pcb93`); old dirs can fail to reconfigure.
- Output: `<build dir>/app/zephyr/zephyr.hex`, e.g. `build/pcb91/app/zephyr/zephyr.hex` (`build/` is git-ignored).

Mic app (streams the mic over RTT, no USB): `bench/mic_test`, on the `mic-test` branch until
it merges. Build it like the app with no `-D` options except BOARD_ROOT. Record:
`bench/mic_test/tools/mic_rtt.sh 10 /tmp/mic.wav`; live meter:
`python3 bench/mic_test/tools/mic_meter.py`.

## Flash

```
printf 'connect\nr\nh\nloadfile /ABS/PATH/zephyr.hex\nr\ng\nexit\n' > flash.jlink
timeout 90 JLinkExe -device NRF52840_XXAA -if SWD -speed 100 -autoconnect 1 -NoGui 1 -CommandFile flash.jlink
```
Success = "Verifying flash ... Done" and "O.K." (about 12 s for a small image). Use a temp
dir you can write for the two files. Afterwards, check it is running: RTT
(`JLinkRTTLogger -Device NRF52840_XXAA -If SWD -Speed 1000 -RTTChannel 0 out.txt`, press Enter to quit),
or the USB console `pcb` command / LEDs for the voice app.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| "Cannot connect to the probe" | Another J-Link process holds it, or DK unplugged. `pgrep -a JLink`; `lsusb`. |
| Connects but wrong chip (DK's DEVICEID) | VCC not on P20 pin 3, wearable unpowered, or clip off. Reseat the SOICbite clip. |
| Verify or program fails | Link is flaky. Retry at 100 kHz, reseat the clip. Never raise the speed. |
| RTT logger cannot find the control block | Over the flaky link RTT may not be found; read a RAM struct with `mem32` instead. |
| RTT logger keeps running | It quits on a keypress; `timeout` SIGTERM is unreliable. Pipe a newline to it after N seconds. |
| Flashed fine but board silent | APPROTECT/UICR changes are NOT needed on these boards (not locked). Check power (VBAT/USB) and that REGOUT0 is still 2.7 V (read 0x10001304; 0xFFFFFFFB = 2.7 V). |
| Someone suggests `--erase`/recover | Refuse. See Rule 1. |

## Do not

- Write UICR with `-device nRF52840_XXAA` `w4` (the loader erases/restores the whole UICR page; a
  misread over a marginal link is then written permanently). If UICR must change, use
  `-device Cortex-M4`, halt, NVMC CONFIG=1, write, CONFIG=0, and verify. Ask the user first.
- Push or commit without the user asking.
