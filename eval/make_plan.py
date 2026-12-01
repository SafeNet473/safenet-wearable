#!/usr/bin/env python3
"""Write one wearer's trial plan for wearable_view.py --plan.

    python make_plan.py S1 P1 out.json
    python make_plan.py S0 P1 out.json nofall     (S0 only: everyday moves, no falls)

S1-S3 come from the shared trial plan (make_test_log.py, same seed and order as
the Trials sheet). S0 is a short practice list that is never scored.
"""
import json
import sys

from make_test_log import ADLS, CONF, FALLS, WEAR, plan_rows

PRACTICE = [("F06", "Fall", "Mat"), ("F11", "Fall", "Mat"), ("D07", "ADL", "Chair and bed"),
            ("X01", "Confounder", "Chair and bed")]
# Everyday moves that the detector must NOT alarm on: tests false alarms,
# crashes and the barometer without anyone falling.
PRACTICE_NOFALL = [("D01", "ADL", "Open space"), ("D07", "ADL", "Chair and bed"),
                   ("D11", "ADL", "Chair and bed"), ("D15", "ADL", "Open space"),
                   ("D18", "ADL", "Open space"), ("X01", "Confounder", "Chair and bed"),
                   ("X02", "Confounder", "Chair and bed"), ("X12", "Confounder", "Open space")]


def main():
    if len(sys.argv) not in (4, 5):
        sys.exit(__doc__)
    nofall = len(sys.argv) == 5 and sys.argv[4] == "nofall"
    session, person, out = sys.argv[1].upper(), sys.argv[2].upper(), sys.argv[3]
    if session == "S0":
        wearable = WEAR["S1"][person][0]
        items = [{"order": i, "code": c, "block": b, "station": st,
                  "activity": FALLS.get(c) or ADLS.get(c) or CONF.get(c)}
                 for i, (c, b, st) in enumerate(PRACTICE_NOFALL if nofall else PRACTICE, 1)]
    else:
        rows = [r for r in plan_rows() if r["session"] == session and r["person"] == person]
        if not rows:
            sys.exit("no planned trials for %s %s" % (session, person))
        wearable = rows[0]["wearable"]
        items = [{k: r[k] for k in ("order", "code", "block", "station", "activity", "row_id")}
                 for r in rows]
    with open(out, "w", encoding="utf-8") as f:
        json.dump({"session": session, "person": person, "wearable": wearable, "items": items},
                  f, indent=1)
    print("plan: %s %s, %d trials -> %s" % (session, person, len(items), out))


if __name__ == "__main__":
    main()
