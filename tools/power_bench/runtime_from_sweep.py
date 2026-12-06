#!/usr/bin/env python3
"""Idle runtime per regulator config from a VBAT sweep (ppk_reg_bench.py --volts ...) and the cell's
resting voltage vs charge-left curve (safenet-wearable src/sn_battery.c, 320 mAh 402535 LiPo).

    python3 -I runtime_from_sweep.py SWEEP_DIR [--mah 320]

Current at each voltage = mean of the clean arm means over all passes.  The curve is walked from 100 %
(4150 mV) to 0 % (3330 mV); each segment's charge is divided by the current interpolated at the segment's
mid voltage.  At ~1 mA the cell sits at its resting voltage, so the resting curve applies.
Writes SWEEP_DIR/runtime.csv and prints a table.
"""
import argparse, csv, os, statistics as st

CURVE = [(4150, 100), (4100, 97), (4050, 93), (4000, 89), (3950, 84), (3900, 80), (3850, 75), (3800, 69),
         (3750, 64), (3700, 58), (3650, 50), (3620, 44), (3600, 37), (3580, 30), (3550, 22), (3520, 18),
         (3500, 15), (3470, 10), (3450, 8), (3420, 4), (3400, 3), (3330, 0)]

def interp(x, pts):
    pts = sorted(pts)
    if x <= pts[0][0]: return pts[0][1]
    if x >= pts[-1][0]: return pts[-1][1]
    for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
        if x0 <= x <= x1:
            return y0 + (y1 - y0) * (x - x0) / (x1 - x0)

ap = argparse.ArgumentParser()
ap.add_argument("sweep")
ap.add_argument("--mah", type=float, default=320.0)
a = ap.parse_args()
rows = list(csv.DictReader(open(os.path.join(a.sweep, "summary.csv"))))
cur = {}
for r in rows:
    if r["prev_config_ok"] == "False" or r["clean_mean_mA"] in ("", "nan"):
        continue
    cur.setdefault(r["config"], {}).setdefault(int(r["mv"]), []).append(float(r["clean_mean_mA"]))
out = []
print("%-22s %s" % ("config", "  ".join("%5d" % v for v in sorted(next(iter(cur.values())), reverse=True))))
for cfg, byv in cur.items():
    pts = [(v, st.mean(x)) for v, x in byv.items()]
    print("%-22s %s  mA" % (cfg, "  ".join("%.3f" % i for _, i in sorted(pts, reverse=True))))
    hours = 0.0
    for (v1, p1), (v0, p0) in zip(CURVE, CURVE[1:]):
        dq = (p1 - p0) / 100.0 * a.mah
        hours += dq / interp((v0 + v1) / 2, pts)
    i_hi, i_lo = interp(4150, pts), interp(3330, pts)
    out.append(dict(config=cfg, hours=hours, days=hours / 24, avg_mA=a.mah / hours, i_4150=i_hi, i_3330=i_lo,
                    i_at_4200=interp(4200, pts)))
print()
print("%-22s %8s %7s %9s %10s %10s %16s" % ("config", "hours", "days", "avg mA", "I@4.15V", "I@3.33V", "naive days @4.2V"))
for o in out:
    print("%-22s %8.0f %7.1f %9.3f %10.3f %10.3f %16.1f" % (o["config"], o["hours"], o["days"], o["avg_mA"], o["i_4150"],
          o["i_3330"], a.mah / o["i_at_4200"] / 24))
with open(os.path.join(a.sweep, "runtime.csv"), "w", newline="") as fh:
    w = csv.DictWriter(fh, fieldnames=list(out[0].keys())); w.writeheader(); w.writerows(out)
