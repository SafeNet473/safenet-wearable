# Idle current vs VBAT and runtime — wearable 92, 2026-12-06

Firmware main c329714 float (build/pcb92_c329714), PPK2 source on J2, DK on SWDIO/SWCLK/GND only, **touch IC on**
(firmware's choice; normal use), untouched on the bench, USB out. `ppk_reg_bench.py --volts
4200,4000,3900,3800,3700,3600,3500,3400,3330 --configs 00,01,11 --rounds 2 --settle 10 --window 30 --keep-sense
--no-raw`: pass 1 down (configs forward), pass 2 up (configs backward). Arm 0 caught the handover reboot
(masked). Runtime: `runtime_from_sweep.py . --mah 320` (curve from sn_battery.c, 100 % 4150 mV .. 0 % 3330 mV).

| config (REG0/REG1) | 4.2 V | 3.8 V | 3.5 V | 3.33 V | runtime @320 mAh | effective avg | naive @4.2 V |
|---|---|---|---|---|---|---|---|
| LDO / LDO   | 0.845 | 0.836 | 0.841 | 0.843 | 15.8 d | 0.842 mA | 15.8 d |
| LDO / DCDC  | 0.684 | 0.661 | 0.662 | 0.667 | 20.0 d | 0.668 mA | 19.5 d |
| DCDC / DCDC | 0.615 | 0.629 | 0.647 | 0.648 | 21.1 d | 0.632 mA | 21.7 d |

- REG0 DC/DC current rises only ~5 % from 4.2 to 3.33 V (1/V would be +26 %): the ~0.19 mA sleep floor is the same in
  every mode; only the radio/CPU bursts go through the DC/DC. LDO configs are flat, as expected.
- Down vs up passes agree within ~±0.02 mA except the last windows at 4.2/4.0 V (+0.05-0.09 on LDO configs).
  Runtimes ±3-5 %. Idle only (no falls/prompts/calls). Measured cell capacity was 340-380 mAh: scale by ~1.06-1.18.
