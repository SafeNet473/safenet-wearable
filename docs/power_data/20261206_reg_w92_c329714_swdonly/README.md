# REG0 / REG1 regulator profile — wearable 92, 2026-12-06, main c329714 (valid run)

Board: wearable 92 (DEVICEID 8AC3C6774FB34B27), R12 removed. Firmware safenet-wearable main c329714 (common
0ec3df9, fall_algo cb24a42), float, REMOTE_CALL, reminders on (30 ms scan / 4 s), build/pcb92_c329714.
VBAT 4.20 V from the PPK2 on J2. **DK connected by SWDIO, SWCLK and GND only** (SEL rewired ~15:55; no VDD
link between the boards). SENSE_PWR held low (touch IC off: normal use adds ~0.13 mA). USB out, no scope probe.
`ppk_reg_bench.py --rounds 3 --settle 15 --window 45`; all 12 arms read their config back.

| REG0 | REG1 | mean mA | arms | vs LDO/LDO |
|---|---|---|---|---|
| LDO  | LDO  | 0.746 | 0.758 0.728 0.751 | — |
| LDO  | DCDC | 0.594 (0.574 without arm 9's one-off) | 0.579 0.571 0.633* | −0.15 to −0.17 (−20 to −23 %) |
| DCDC | LDO  | 0.662 | 0.652 0.665 0.669 | −0.084 (−11 %) |
| DCDC | DCDC | 0.523 | 0.521 0.525 0.524 | −0.223 (−30 %) |

\* arm 9: one 5 s block at 1.13 mA (a brief wake-up, under the 4 mA prompt mask); the other blocks ~0.57.

- Matches 12-03 (bec1b92) in shape: REG1 −0.15, REG0 −0.09 there; levels +0.04-0.06 mA from the reminder scan.
- The ~19 mA "REG0 DC/DC" state in ../20261206_reg_w92_c329714 was the old SEL wiring tying the wearable's VDD to
  the DK side; gone after the rewire (probe on or off).
- Run-to-run spread is larger than on 12-03 (sd up to 0.016 on LDO): brief radio wake-ups now that the board scans.
