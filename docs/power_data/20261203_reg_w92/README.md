# REG0 / REG1 regulator profile — wearable 92, 2026-12-03

Board: wearable 92 (DEVICEID 8AC3C6774FB34B27, MAC 54:F8:2A:1A:5C:BB), firmware safenet-wearable main
bec1b92 float (build/pcb92_main, flashed 2026-12-03 18:29). VBAT = 4.20 V from a Nordic PPK2 in source
mode on J2; USB-C out; SOICbite + DK J-Link on; SENSE_PWR held low (touch IC off, so ~0.13 mA below the
normal idle); untouched, on the bench.

Method: `bench/reg_bench/ppk_reg_bench.py --rounds 3 --settle 15 --window 45`. REG0 DCDCEN0 (0x40000580)
and REG1 DCDCEN (0x40000578) written at run time over SWD, read back, and checked again at the start of the
next arm (all 12 matched: no resets). Round order forward / backward / forward. Prompt mask: 200 ms moving
mean > 4 mA, +-2 s.

## Result (clean mean of 3 arms x 45 s, ~90 kS/s)

| REG0 | REG1 | mean mA | sd | vs LDO/LDO |
|---|---|---|---|---|
| LDO  | LDO  | 0.6861 | 0.0037 | — |
| LDO  | DCDC | 0.5363 | 0.0006 | −0.150 (−21.8 %) |
| DCDC | LDO  | 0.5956 | 0.0013 | −0.091 (−13.2 %) |
| DCDC | DCDC | 0.4826 | 0.0011 | −0.204 (−29.7 %) |

Split of the mean into samples < 1 mA ("floor") and >= 1 mA (radio / CPU bursts):

| config | floor part | active part | active time |
|---|---|---|---|
| LDO/LDO   | 0.176 | 0.510 | 14.1 % |
| LDO/DCDC  | 0.175 | 0.361 | 14.1 % |
| DCDC/LDO  | 0.187 | 0.409 | 12.7 % |
| DCDC/DCDC | 0.190 | 0.292 | 11.9 % |

The savings are all in the active bursts; REG0 on DC/DC raises the floor by ~0.012 mA.

## Notes

- REG1 DC/DC −0.150 mA matches the DMM A/B on wearable 93 (2026-11-18: −0.151 / −0.152 mA) almost exactly,
  a good cross-check of the PPK2 for relative measurements.
- REG0 DC/DC *saves* 0.09 mA here, unlike the 2026-11-12 DMM benchmark (+1.48 mA idle). That was older
  firmware with audio always running and USBD holding the HFXO on, so the regimes differ; not re-tested there.
- Arm 0 masked 14 %: a ~2.5 s, 5.6 mA-average event peaking at 63 mA starting ~30 s after SENSE_PWR went low,
  most likely the not-worn voice prompt (30 s delay). The other 11 arms masked nothing.
- Not checked: DC/DC noise effects (advert RSSI/loss, IMU noise, mic noise), and REG0 DC/DC behaviour during
  audio/calls.

## Files

- `summary.csv` — one row per arm; `meta.json` — settings, PPK2 metadata, per-config summary
- `arms/armNN_<config>.npy` — raw float32 samples in µA, ~90.1 kS/s, 45 s each
- `run.log`, `current_1s.log` — run log and 1 s means for the whole session
