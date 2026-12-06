# Sensor noise vs regulator mode — wearable 92, 2026-12-06

Firmware: safenet-wearable `noisetest` c4c25a4 (= main c329714 + CONFIG_SN_NOISETEST), build/pcb92_noisetest,
float, REMOTE_CALL, ID 92. VBAT 4.2 V from the PPK2; DK on SWDIO/SWCLK/GND only; touch IC off (SENSE_PWR low,
40 s lead-in); busy lab bench, board not isolated.

Method: `bench/reg_bench/noise_bench.py --rounds 16 --window 8`. 16 rounds x 4 configs, order alternating
forward/backward; each window starts <= 0.5 s after the config switch (firmware clears the block on its next pass),
J-Link disconnected during the window. Window stats from the firmware's running sums: noise = successive-difference
sigma (drift-immune), offset = window mean. Windows with an accelerometer p-p > 3x the median (bump) or a > 3 mA
second on the PPK2 (prompt) are dropped: 62 of 64 clean (2 bumps, 0 prompts). Comparisons are paired per round
against LDO/LDO.

## Noise (median of clean windows)

| REG0 / REG1 | pressure Pa | ax mg | ay mg | az mg |
|---|---|---|---|---|
| LDO / LDO   | 1.541 | 1.177 | 1.126 | 1.189 |
| LDO / DCDC  | 1.504 | 1.177 | 1.139 | 1.206 |
| DCDC / LDO  | 1.528 | 1.173 | 1.130 | 1.221 |
| DCDC / DCDC | 1.521 | 1.175 | 1.123 | 1.196 |

Paired ratio vs LDO/LDO (median, rounds higher+/lower-):

| config | pressure | ax | ay | az |
|---|---|---|---|---|
| LDO / DCDC  | 0.988 (6+/9-)  | 1.000 (7+/8-) | 1.013 (10+/5-) | 1.005 (9+/6-) |
| DCDC / LDO  | 0.992 (4+/10-) | 0.992 (6+/8-) | 1.007 (8+/6-)  | 1.016 (10+/4-) |
| DCDC / DCDC | 0.986 (7+/8-)  | 1.004 (8+/7-) | 1.010 (9+/6-)  | 1.002 (8+/7-) |

**No measurable noise change**: every ratio within ±1.6 %, rounds split roughly evenly.

## Offsets (paired mean differences vs LDO/LDO)

- Pressure: −0.75 / −0.73 / −0.68 Pa (LDO/DCDC, DCDC/LDO, DCDC/DCDC), per-round spread 1.4-2.9 Pa, n 14-15;
  room pressure moved over a 16.7 Pa range during the run. Not significant (~1-2 standard errors), and the same
  for REG1-only, which doesn't touch the sensors' supply (VDD), so not a REG0 effect. Bound: |offset| < ~1.5 Pa
  (~12 cm), vs the fall check's 20 cm baro drop.
- Accelerometer z: −0.02 to +0.03 mg. Barometer temperature: within 0.01 °C.

## Conclusion

Neither REG0 nor REG1 on DC/DC measurably changes accelerometer or barometer noise or offset on this board.
Files: windows.csv (every window), summary.json, run.log.
