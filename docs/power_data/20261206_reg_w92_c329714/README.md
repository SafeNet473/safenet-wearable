# REG0 / REG1 regulator profile — wearable 92, 2026-12-06, main c329714

> **REG0 DC/DC rows are a setup artifact.** At the time the DK's SWD SEL/target-sense wiring tied the wearable's
> VDD to the DK side. After the user rewired it (~15:55, DK on SWDIO/SWCLK/GND only) REG0 DC/DC drew a normal
> ~0.65 mA; with the probe on and off alike. Valid rerun: ../20261206_reg_w92_c329714_swdonly/. The LDO and
> REG1 rows here are still usable. `scope/` holds the VCC ripple captures (second run overwrote the first).

Board: wearable 92 (DEVICEID 8AC3C6774FB34B27), R12 removed (speaker gain), firmware safenet-wearable main
c329714 (common 0ec3df9, fall_algo cb24a42), float, REMOTE_CALL, reminders on (default: 30 ms scan / 4 s),
build/pcb92_c329714. VBAT 4.20 V from the PPK2 on J2 (board reports 4.22 V), SOICbite + J-Link on,
SENSE_PWR held low (touch IC off: normal use adds ~0.13 mA), USB out. `ppk_reg_bench.py --rounds 3
--settle 15 --window 45`; all 12 arms read their config back.

| REG0 | REG1 | mean mA | sd | arms | 12-03 (bec1b92) |
|---|---|---|---|---|---|
| LDO  | LDO  | 0.7418 | 0.0059 | 0.7413 0.7363 0.7479 | 0.6861 |
| LDO  | DCDC | 0.5792 | 0.0005 | 0.5789 0.5798 0.5790 | 0.5363 |
| DCDC | LDO  | 18.859 | 0.047  | 18.812 18.907 18.858 | 0.5956 |
| DCDC | DCDC | 18.770 | 0.013  | 18.757 18.768 18.784 | 0.4826 |

- LDO/LDO +0.056 mA vs 12-03 ≈ the reminder scan (30 ms RX / 4 s). REG1 DC/DC saves 0.163 mA (−22 %).
- **REG0 DC/DC now draws ~19 mA continuously** (median 18.5, ~16 kHz ripple). Not firmware: the 12-03 image
  (bec1b92, no reminder scan) does the same (19.3 mA, manual toggle 15:31), and in that state the CPU is asleep,
  HFCLK on RC (radio not running), I2S/PWM/USBD/SAADC disabled. Appears/disappears within 1 s of the DCDCEN0
  write. Same board gave 0.596 mA on 12-03; R12 removal is the only known hardware change since. A PPK2-source /
  DC/DC interaction is not excluded (one instrument). Unresolved; REG0 kept on LDO.
- Prompt mask (200 ms mean > 4 mA) masks the whole REG0 arms, so their "clean" mean is nan; use mean_mA.
