#!/usr/bin/env python3
"""Exploratory, not reported accuracy: replay a session's fall checks at other
"arm ended down" limits (CONFIG_SN_FALL_HANG_MAX_DEG: 40 in Session 1, 20 from Session 2).

    python eval/arm_sweep.py S1                  from the repo folder
    python eval/arm_sweep.py S2 --limits 40,20   only these limits

Each labelled trial's matched event (as fill_results.py matches it) is joined to
its EVTILT gravity vectors and the wearer's last saved calibration, and
fall_task.c's checks are re-run: still <= 600 mg, no more than 60 deg from
hanging before, more than LIMIT deg from hanging after, max baro drop >= 20 cm
or none. At the limit the session ran with (RAN_DEG) this must give the same
alarms as the session did; the script says so before it prints anything else.

A limit chosen on one session is a fair test only on another session's data.
"""
import argparse
import glob
import math
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fill_results as fr  # noqa: E402

TILT = re.compile(r"EVTILT boot=(\d+) t=([\d.]+)s pre=\[(-?\d+) (-?\d+) (-?\d+)\] "
                  r"post=\[(-?\d+) (-?\d+) (-?\d+)\]")
CAL = re.compile(r"calibration: arm hanging = \[(-?\d+) (-?\d+) (-?\d+)\] mg, saved")
STILL_MG, PRE_MAX_DEG, MIN_DROP_CM = 600, 60, 20
# The arm-ended-down limit each session ran with: S1 on main (40), then s2-arm20 (20).
RAN_DEG = {"S1": 40}
DEFAULT_RAN_DEG = 20


def angle(a, b):
    """As fall_task.c angle_deg(): whole degrees, truncated (S2 P2 X15 ended at 20.04,
    which the firmware saw as 20 and rejected at the 20 deg limit)."""
    n = math.hypot(*a) * math.hypot(*b)
    if not n:
        return None
    return int(math.acos(max(-1.0, min(1.0, sum(x * y for x, y in zip(a, b)) / n))) * 57.29578)


def load(results, session, fs):
    rows = []
    for log in sorted(glob.glob(os.path.join(results, session, "%s_W*_P*.log" % session))):
        text = re.sub(r"\x1b\[[0-9;]*m", "", open(log, "rb").read().decode("utf-8", "replace"))
        cals = [tuple(map(int, m.groups())) for m in CAL.finditer(text)]
        if not cals:
            print("%s: no saved calibration in the log, skipped" % log)
            continue
        cal = cals[-1]
        tilt = {(int(m[1]), round(float(m[2]), 3)):
                (tuple(map(int, m.groups()[2:5])), tuple(map(int, m.groups()[5:8])))
                for m in TILT.finditer(text)}
        scored, err, *_ = fr.score_log(fs, log, 15.0)
        if err:
            print("%s: %s, skipped" % (log, err))
            continue
        person = re.search(r"_(P\d)\.log$", log).group(1)
        for r in scored:
            if r["excl"] or "verdict" not in r:
                continue
            code, e = r["text"].split()[0].upper(), r["ev"]
            row = {"person": person, "code": code, "fall": code.startswith("F"),
                   "alarm": r["verdict"] == "ALARM"}
            if e and e["kind"].startswith("FALL") and e["kind"] not in ("FALL_BUSY", "FALL_REPEAT"):
                pp = tilt.get((e["boot"], round(e["t"], 3)))
                if pp:
                    row.update(score=e["score"], still=e["still"], maxdrop=e["max_drop"],
                               pre=angle(pp[0], cal), hang=angle(pp[1], cal))
            rows.append(row)
    return rows


def alerts(row, limit):
    if row.get("hang") is None:
        return row["alarm"]   # no classifier fall, busy, repeat or no vectors: as it was
    still = row["still"] is not None and row["still"] <= STILL_MG
    arm_up = row["pre"] is not None and row["pre"] > PRE_MAX_DEG
    dropped = row["maxdrop"] is None or row["maxdrop"] >= MIN_DROP_CM
    return still and not arm_up and row["hang"] > limit and dropped


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("session", help="S1, S2, ...")
    ap.add_argument("--results", default=os.path.join(HERE, "..", "results"))
    ap.add_argument("--tools", default=os.path.join(HERE, "..", "tools"))
    ap.add_argument("--limits", default="40,35,30,25,20,15,10,0")
    a = ap.parse_args()
    now = RAN_DEG.get(a.session.upper(), DEFAULT_RAN_DEG)
    rows = load(a.results, a.session.upper(), fr.load_fall_session(a.tools))
    falls = [r for r in rows if r["fall"]]
    non = [r for r in rows if not r["fall"]]
    if not falls:
        sys.exit("no scored trials")
    same = (sum(alerts(r, now) for r in falls) == sum(r["alarm"] for r in falls) and
            sum(alerts(r, now) for r in non) == sum(r["alarm"] for r in non))
    print("%s: %d falls, %d non-falls. Replay at %d deg matches the session: %s"
          % (a.session.upper(), len(falls), len(non), now, "yes" if same else "NO, do not use"))
    print("\nlimit  falls caught     false alarms     non-falls alarming that did not at %d" % now)
    for lim in (int(x) for x in a.limits.split(",")):
        f, n = sum(alerts(r, lim) for r in falls), sum(alerts(r, lim) for r in non)
        new = ["%s %s (%.0f)" % (r["person"], r["code"], r["hang"]) for r in non
               if alerts(r, lim) and not alerts(r, now)]
        print("%3d    %2d/%d = %3.0f%%   %2d/%d = %3.0f%%   %s"
              % (lim, f, len(falls), 100 * f / len(falls), n, len(non),
                 100 * n / len(non) if non else 0, ", ".join(new) or "-"))
    print("\nRejected as 'arm ended down' at %d deg, angle from hanging:" % now)
    for name, group in (("falls", falls), ("non-falls", non)):
        v = sorted((r["hang"], r["person"], r["code"]) for r in group
                   if r.get("hang") is not None and r["hang"] <= now and alerts(r, -1))
        print("  %-9s %s" % (name + ":", ", ".join("%s %s %.0f" % (p, c, h) for h, p, c in v) or "-"))


if __name__ == "__main__":
    main()
