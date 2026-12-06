#!/usr/bin/env python3
"""A/B the wearable's sensor noise and offsets across the regulator configs (REG0 DCDCEN0, REG1 DCDCEN),
using the firmware's sn_noisetest block (CONFIG_SN_NOISETEST) read over the DK J-Link.  Built for a busy
bench: many short windows, all configs interleaved per round (forward/backward order), windows with a
mechanical bump (accelerometer p-p far above typical) or a voice prompt (PPK2 current) are dropped, and
configs are compared to LDO/LDO by paired per-round ratios/differences.

    python3 -I noise_bench.py --addr 0x200004F8 --devid 8AC3C6774FB34B27 --out DIR \
        [--rounds 16 --window 8 --lead 40 --current-log PATH]

Each window: one SWD session that reads the previous window's block, writes the next config (read back),
holds SENSE_PWR low (touch IC off: no not-worn prompts, no QT1011 bursts) and bumps .req.  The firmware
clears on its next acquisition pass, so the window starts <= 0.5 s after the switch.  The J-Link is
disconnected during the window.  At the end: REG0/REG1 LDO, SENSE_PWR high.
Writes OUT/windows.csv, OUT/summary.json, OUT/run.log.  Standard library only.
"""
import argparse, csv, json, math, os, statistics as st, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from noisetest import jlink_ordered, split, parse_block, MAGIC, CH, stats as ch_stats

DEVID = 0x10000060
DCDCEN0, DCDCEN = 0x40000580, 0x40000578
P0_OUT, P0_OUTSET, P0_OUTCLR, SENSE = 0x50000504, 0x50000508, 0x5000050C, 1
CONFIGS = [(0, 0), (0, 1), (1, 0), (1, 1)]
NAME = lambda c: "%s/%s" % ("DCDC" if c[0] else "LDO", "DCDC" if c[1] else "LDO")   # REG0/REG1

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", type=lambda x: int(x, 0), required=True)
    ap.add_argument("--devid", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--rounds", type=int, default=16)
    ap.add_argument("--window", type=float, default=8)
    ap.add_argument("--lead", type=float, default=40, help="s with SENSE_PWR low before the first window")
    ap.add_argument("--current-log", help="1 s current log (ppk hold / ppk_reg_bench) to flag prompts")
    ap.add_argument("--bump-factor", type=float, default=3.0)
    a = ap.parse_args()
    devid = int(a.devid, 16); addr = a.addr
    os.makedirs(a.out, exist_ok=True)
    runlog = open(os.path.join(a.out, "run.log"), "a", buffering=1)
    def say(m):
        line = "%s %s" % (time.strftime('%H:%M:%S'), m); print(line, flush=True); runlog.write(line + "\n")

    def swd(cfg, restore=False):
        """One session: DEVICEID, the block twice (untorn = identical copies), then write cfg, SENSE_PWR,
        req+1 and read them back."""
        for attempt in range(4):
            r0 = jlink_ordered(["mem32 0x%08X 0x2" % DEVID, "mem32 0x%08X 0x40" % addr, "mem32 0x%08X 0x40" % addr])
            dv, b1, b2 = split(r0, 2, 64, 64)
            if ((dv[1] << 32) | dv[0]) != devid:
                raise SystemExit("WRONG TARGET")
            hdr, chs = parse_block(b1)
            if hdr["magic"] != MAGIC:
                raise SystemExit("bad magic: firmware without CONFIG_SN_NOISETEST or wrong --addr")
            torn = not (b1 == b2 and hdr["seq"] % 2 == 0)
            if not torn:
                break
            time.sleep(0.1)
        nreq = (hdr["req"] + 1) & 0xFFFFFFFF
        r1 = jlink_ordered(["mem32 0x%08X 0x2" % DEVID,
                            "w4 0x%08X %d" % (DCDCEN0, cfg[0]), "w4 0x%08X %d" % (DCDCEN, cfg[1]),
                            "w4 0x%08X %d" % (P0_OUTSET if restore else P0_OUTCLR, SENSE),
                            "w4 0x%08X 0x%X" % (addr + 4, nreq),
                            "mem32 0x%08X 0x1" % DCDCEN0, "mem32 0x%08X 0x1" % DCDCEN, "mem32 0x%08X 0x1" % P0_OUT,
                            "mem32 0x%08X 0x1" % (addr + 4)])
        dv, *rb = split(r1, 2, 1, 1, 1, 1)
        if ((dv[1] << 32) | dv[0]) != devid:
            raise SystemExit("WRONG TARGET")
        v = [x[0] for x in rb]
        ok = len(v) == 4 and (v[0], v[1]) == tuple(cfg) and v[3] == nreq and bool(v[2] & SENSE) == restore
        return dict(req=hdr["req"], ack=hdr["ack"], torn=torn, chs=chs, set_ok=ok, nreq=nreq)

    order = []
    for r in range(a.rounds):
        order += [(r, c) for c in (CONFIGS if r % 2 == 0 else CONFIGS[::-1])]
    say("lead-in: SENSE_PWR low, LDO/LDO, %d s" % a.lead)
    swd((0, 0)); time.sleep(a.lead)
    rows = []; prev = None
    for i, (r, c) in enumerate(order + [(None, None)]):
        last = c is None
        res = swd((0, 0) if last else c, restore=last)
        t_now = time.time()
        if prev is not None:
            pr, pc, t0, preq = prev
            valid = (res["ack"] == preq) and not res["torn"]
            s = ch_stats(res["chs"])
            row = dict(win=i - 1, round=pr, config=NAME(pc), t_start=time.strftime('%H:%M:%S', time.localtime(t0)),
                       t_end=time.strftime('%H:%M:%S', time.localtime(t_now)), dur=round(t_now - t0, 2),
                       acked=res["ack"] == preq, torn=res["torn"])
            for ch in CH:
                for k in ("n", "mean", "std", "noise", "p2p"):
                    row["%s_%s" % (ch, k)] = s.get(ch, {}).get(k)
            row["valid"] = valid
            rows.append(row)
            say("win %2d r%2d %-9s n_acc=%s press_noise=%s Pa ax/ay/az noise=%s/%s/%s mg p-p=%s/%s/%s%s" % (
                i - 1, pr, NAME(pc), row["ax_n"], fmt(row["press_noise"]), fmt(row["ax_noise"]), fmt(row["ay_noise"]),
                fmt(row["az_noise"]), fmt(row["ax_p2p"], 0), fmt(row["ay_p2p"], 0), fmt(row["az_p2p"], 0),
                "" if valid else "  INVALID(ack/torn)"))
        if not res["set_ok"]:
            raise SystemExit("config/SENSE/req write did not read back at window %d" % i)
        if last:
            break
        prev = (r, c, time.time(), res["nreq"])
        time.sleep(a.window)
    say("restored LDO/LDO, SENSE_PWR high")

    # prompt flags from the current log
    cur = {}
    if a.current_log and os.path.exists(a.current_log):
        for line in open(a.current_log):
            p = line.split()
            if len(p) >= 3 and p[1] == "mean":
                try: cur[p[0]] = float(p[2])
                except ValueError: pass
    for row in rows:
        secs = [k for k in cur if row["t_start"] <= k <= row["t_end"]]
        row["max_1s_mA"] = max((cur[k] for k in secs), default=None)
        row["prompt"] = row["max_1s_mA"] is not None and row["max_1s_mA"] > 3.0
    # bump flags: any axis p-p > factor x that axis' median p-p over valid windows
    med_p2p = {ax: st.median([w[ax + "_p2p"] for w in rows if w["valid"] and w[ax + "_p2p"] is not None])
               for ax in ("ax", "ay", "az")}
    for row in rows:
        row["bump"] = any(row[ax + "_p2p"] is not None and row[ax + "_p2p"] > a.bump_factor * med_p2p[ax]
                          for ax in ("ax", "ay", "az"))
        row["clean"] = row["valid"] and not row["bump"] and not row["prompt"]

    with open(os.path.join(a.out, "windows.csv"), "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0].keys())); w.writeheader(); w.writerows(rows)

    # summary: per config medians over clean windows; paired per-round comparisons vs LDO/LDO
    metrics = ["press_noise", "ax_noise", "ay_noise", "az_noise", "temp_noise"]
    means = ["press_mean", "ax_mean", "ay_mean", "az_mean", "temp_mean"]
    summ = {"med_p2p_mg": med_p2p, "windows": len(rows), "clean": sum(r["clean"] for r in rows),
            "bump": sum(r["bump"] for r in rows), "prompt": sum(r["prompt"] for r in rows), "per_config": {}, "paired": {}}
    for c in CONFIGS:
        cw = [r for r in rows if r["config"] == NAME(c) and r["clean"]]
        summ["per_config"][NAME(c)] = {m: (st.median([r[m] for r in cw if r[m] is not None]) if cw else None) for m in metrics}
        summ["per_config"][NAME(c)]["n_clean"] = len(cw)
    base = NAME((0, 0))
    by_round = {}
    for r in rows:
        if r["clean"]: by_round.setdefault(r["round"], {})[r["config"]] = r
    for c in CONFIGS[1:]:
        nm = NAME(c); d = {}
        for m in metrics:
            ratios = [rd[nm][m] / rd[base][m] for rd in by_round.values() if nm in rd and base in rd and rd[base][m]]
            d[m + "_ratio"] = dict(median=st.median(ratios) if ratios else None, n=len(ratios),
                                   higher=sum(x > 1 for x in ratios), lower=sum(x < 1 for x in ratios))
        for m in means:
            diffs = [rd[nm][m] - rd[base][m] for rd in by_round.values() if nm in rd and base in rd]
            d[m + "_diff"] = dict(median=st.median(diffs) if diffs else None, n=len(diffs),
                                  spread=st.pstdev(diffs) if len(diffs) > 1 else None)
        summ["paired"][nm + " vs " + base] = d
    json.dump(summ, open(os.path.join(a.out, "summary.json"), "w"), indent=1)
    say("windows %d, clean %d (bump %d, prompt %d); median p-p mg %s" % (
        summ["windows"], summ["clean"], summ["bump"], summ["prompt"], {k: round(v, 1) for k, v in med_p2p.items()}))
    for nm, v in summ["per_config"].items():
        say("%-9s n=%2d  press %s Pa  ax/ay/az %s/%s/%s mg" % (nm, v["n_clean"], fmt(v["press_noise"]),
            fmt(v["ax_noise"]), fmt(v["ay_noise"]), fmt(v["az_noise"])))
    for k, d in summ["paired"].items():
        say("%s: noise ratio press %s ax %s ay %s az %s | offset press %s Pa, az %s mg, temp %s C" % (
            k, rat(d["press_noise_ratio"]), rat(d["ax_noise_ratio"]), rat(d["ay_noise_ratio"]), rat(d["az_noise_ratio"]),
            fmt(d["press_mean_diff"]["median"], 2), fmt(d["az_mean_diff"]["median"], 2), fmt(d["temp_mean_diff"]["median"], 3)))

def fmt(x, nd=3):
    return "-" if x is None else ("%.*f" % (nd, x))

def rat(d):
    return "-" if d["median"] is None else "%.3f(%d+/%d-)" % (d["median"], d["higher"], d["lower"])

if __name__ == "__main__":
    main()
