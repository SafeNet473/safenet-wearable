"""Build the SafeNet test-log workbook (planned trials in a fixed shuffled order).

The trial order comes from SEED, so running this again gives the same order.
Usage: python make_test_log.py [out.xlsx]
"""
import random
import sys


SEED = 20261202
OUT = sys.argv[1] if len(sys.argv) > 1 else "safenet_test_log.xlsx"

FALLS = {
    "F01": "Fall forward while walking (slip)",
    "F02": "Fall backward while walking (slip)",
    "F03": "Lateral fall while walking (slip)",
    "F04": "Fall forward while walking (trip)",
    "F05": "Fall forward while jogging (trip)",
    "F06": "Vertical fall while walking (faint)",
    "F07": "Faint while walking, hands on table",
    "F08": "Fall forward trying to get up",
    "F09": "Lateral fall trying to get up",
    "F10": "Fall forward trying to sit down",
    "F11": "Fall backward trying to sit down",
    "F12": "Lateral fall trying to sit down",
    "F13": "Fall forward while sitting (faint)",
    "F14": "Fall backward while sitting (faint)",
    "F15": "Lateral fall while sitting (faint)",
}
ADLS = {
    "D01": "Walking, normal pace (60 s)",
    "D02": "Walking quickly (100 s)",
    "D03": "Jogging slowly (100 s)",
    "D04": "Jogging quickly (100 s)",
    "D05": "Stairs up and down, slowly",
    "D06": "Stairs up and down, quickly",
    "D07": "Sit in normal chair slowly, get up slowly",
    "D08": "Sit in normal chair quickly, get up quickly",
    "D09": "Sit in low chair slowly, get up slowly",
    "D10": "Sit in low chair quickly, get up quickly",
    "D11": "Try to get up, collapse back into chair",
    "D12": "Sit, lie down slowly on bed, sit up",
    "D13": "Sit, lie down quickly on bed, sit up",
    "D14": "On back, roll to side, roll back",
    "D15": "Bend at the knees (squat) and up",
    "D16": "Bend at the waist, knees straight, and up",
    "D17": "Get into car, sit, get out",
    "D18": "Stumble while walking, recover",
    "D19": "Gentle jump to reach high object",
}
CONF = {
    "X01": "Arm drops onto lap (seated), rest 3 s",
    "X02": "Arm drops onto table from shoulder",
    "X03": "Arm drops to side from overhead (standing)",
    "X10": "Chinese stretching incl. forward bend",
    "X11": "Clap, slap table, rest hand",
    "X12": "Pick up object from floor, hand down 3 s",
    "X13": "Kneel to tie shoe, hand on floor 3 s",
    "X14": "Flop backward onto sofa, lie still",
    "X15": "Sit down on floor quickly",
}
# Optional stress tests (scrum log, 12-02): end of Session 2, only if there is time. Not
# something the target user does, so they are not counted in any false-alarm rate.
STRESS = {
    "X04": "Gaming: mouse flicks with sharp stops (2 min)",
    "X05": "Kung fu: punches, then a still guard",
    "X06": "Kung fu: kicks, dropping into a low horse stance",
    "X07": "Baseball: bat swing with follow-through",
    "X08": "Baseball: overhand throw, arm ends low",
    "X09": "Baseball: catching a ball hard in the glove hand",
}
# Cut on 12-02 to fit a smaller team: D02-D04 (the 60 s walk D01 and the normal-wear day
# cover them), D06 (fast stairs) and D17 (car). Empty this set to put them back.
CUT = {"D02", "D03", "D04", "D06", "D17"}
STATION = {}
for c in ["D01", "D02", "D03", "D04", "D15", "D16", "D18", "D19", "X03", "X10", "X12", "X13"]:
    STATION[c] = "Open space"
for c in ["D05", "D06"]:
    STATION[c] = "Stairs"
for c in ["D07", "D08", "D09", "D10", "D11", "D12", "D13", "D14", "X01", "X02", "X11"]:
    STATION[c] = "Chair and bed"
for c in ["X14", "X15"]:
    STATION[c] = "Mat"
STATION["D17"] = "Car"
for c in STRESS:
    STATION[c] = "Open space"

# Three people by default, on one mat (the scrum log's "If only three"). If a fourth
# joins, set N_PEOPLE = 4: pairs P1+P2 (Mat 1) and P3+P4 (Mat 2). Every person's order
# has its own seed, so adding P4 does not change P1-P3's plans.
N_PEOPLE = 4
PEOPLE = [f"P{i}" for i in range(1, N_PEOPLE + 1)]
GROUP = {p: "Mat 1" if N_PEOPLE < 4 or i < 2 else "Mat 2" for i, p in enumerate(PEOPLE)}
# S1 and S2 are the scripted test rounds; S3 is the normal-wear day (no scripted trials).
SESSIONS = ("S1", "S2")
# Pn always wears Wn (W5 is the spare, no board swap); left wrist, except P1 on the right
# wrist for all of Session 2.
WEAR = {s: {p: (f"W{i+1}", "Right" if (s, p) == ("S2", "P1") else "Left")
            for i, p in enumerate(PEOPLE)} for s in ("S1", "S2", "S3")}


# Session 2 falls (decided 2026-12-04, before Session 2): one per mechanism, not all 15,
# to fit the team's time. Kept: walking forward/backward (F01, F02; F04 and F05 end like
# F01), the lateral slip twice, toward and away from the wearing arm (a wrist sensor
# sees those differently), the standing faint (F06), the four chair transfers (F09-F12;
# F08 ends like F09/F10) and the seated faint (F13; F14 and F15 alike). Dropped: F04,
# F05, F07, F08, F14, F15. Report Session 1 in full and compare sessions only on the
# falls both have.
S2_FALLS = [("F01", ""), ("F02", ""), ("F03", "toward the wearing arm"),
            ("F03", "away from the wearing arm"), ("F06", ""), ("F09", ""), ("F10", ""),
            ("F11", ""), ("F12", ""), ("F13", "")]


def session_codes(s):
    """Falls as (code, note), then (code, repeats) for activities and optional stress
    tests, per person."""
    adl = [c for c in ADLS if c not in CUT and (s == "S1" or c != "D01")]  # D01 in S1 only
    conf = [("X01", 2)] + [(c, 1) for c in CONF if c != "X01"]
    stress = [(c, 1) for c in STRESS] if s == "S2" else []
    falls = list(S2_FALLS) if s == "S2" else [(c, "") for c in FALLS]
    return falls, [(c, 1) for c in adl] + conf, stress


def activity(code, note=""):
    text = FALLS.get(code) or ADLS.get(code) or CONF.get(code) or STRESS.get(code)
    return "%s, %s" % (text, note) if note else text


def header(ws, cols, widths, fill_from=None):
    from openpyxl.styles import Alignment, Font, PatternFill
    HEAD_FILL = PatternFill("solid", fgColor="E8EEF4")
    SCRIPT_FILL = PatternFill("solid", fgColor="F2F2F2")
    ws.append(cols)
    for i, w in enumerate(widths):
        ws.column_dimensions[ws.cell(1, i + 1).column_letter].width = w
        cell = ws.cell(1, i + 1)
        cell.font = Font(bold=True)
        cell.fill = SCRIPT_FILL if fill_from and i + 1 >= fill_from else HEAD_FILL
        cell.alignment = Alignment(wrap_text=True, vertical="top")
    ws.freeze_panes = "A2"


def plan_rows():
    """Every planned trial, in the sheet's row order. Same SEED -> same order."""
    trial_no = {}
    rows = []
    for s in SESSIONS:
        for person in PEOPLE:
            rng = random.Random(f"{SEED}-{s}-{person}")
            falls, acts, stress = session_codes(s)
            fall_list = list(falls)            # (code, note)
            rng.shuffle(fall_list)
            act_list = [c for c, n in acts for _ in range(n)]
            stations = sorted({STATION[c] for c in act_list})
            rng.shuffle(stations)
            ordered = []
            for st in stations:
                group = [c for c in act_list if STATION[c] == st]
                rng.shuffle(group)
                ordered += group
            seq = [(c, "Fall", "Mat", note) for c, note in fall_list] + \
                  [(c, "ADL" if c.startswith("D") else "Confounder", STATION[c], "")
                   for c in ordered]
            stress_list = [c for c, n in stress for _ in range(n)]
            rng.shuffle(stress_list)
            seq += [(c, "Stress", STATION[c], "") for c in stress_list]   # last: optional
            w, wrist = WEAR[s][person]
            for i, (code, block, st, note) in enumerate(seq, 1):
                k = (person, code)
                trial_no[k] = trial_no.get(k, 0) + 1
                n = trial_no[k]
                rows.append({"row_id": f"{s}-{person}-{i:02d}", "session": s, "person": person,
                             "order": i, "label": f"{code} t{n}",
                             "activity": activity(code, note),
                             "wearable": w, "wrist": wrist, "station": st, "block": block,
                             "code": code, "trial": n, "is_fall": block == "Fall"})
    return rows


def build():
    # openpyxl only for building the sheet; the plan itself needs nothing extra.
    from openpyxl import Workbook
    from openpyxl.styles import Alignment, Font, PatternFill
    HEAD_FILL = PatternFill("solid", fgColor="E8EEF4")
    wb = Workbook()

    # ---------------- Guide (first, so it fills the blank Sheet1) ----------------
    g = wb.active
    g.title = "Guide"
    guide = [
        ["SafeNet held-out test log", ""],
        ["", ""],
        ["What", "How"],
        ["One shared sheet", "Everyone edits this same Sheet. Filter Trials by Person and Session to see only your rows. Do not make copies."],
        ["Trials", "One row per planned trial, already in the order to do them. Falls first (mat), then activities grouped by station."],
        ["During a trial", "Labeller taps the Label in wearable_view.py, then here sets Status to Done. For falls also set Wrist end and add a note."],
        ["Redo", "If a trial is lost (reboot, missing label, no calibration) set Status to Redo. Change it to Done when redone on the spare slot."],
        ["Grey columns", "Event kind to Correct are filled by the analysis script after each log dump. Do not type in them."],
        ["Setup", "Fill one row per wearable at the start of each session: PCB, build line, calibration time, battery."],
        ["Wear", "Each person fills their own normal-wear row (Session 3)."],
        ["Alarms", "Any alarm during normal wear: cancel with green, then add a row here (time and what you were doing)."],
        ["Deviations", "Anything off-plan: excluded trial, stopped fall, reboot, swap, firmware issue."],
        ["Progress", "Live counts per person and session, and the results against the pass criteria."],
        ["Do not", "Edit Row ID, Order, Label or Code. Sort the Trials sheet for everyone (use your own filter instead). Change thresholds."],
        ["", ""],
        ["Schedule", ""],
        ["Day 1", "Session 0: setup and dry run (1.5 h). Nothing counts. Firmware frozen from the end of this day."],
        ["Day 2", "Session 1 (about 2 h): all 15 falls, D01 (60 s walk, this session only), the other activities and confounders once (X01 twice)."],
        ["Day 3", "Session 2 (about 1.5 h), at least one day after Session 1, on the 20 deg firmware: 10 falls (F01, F02, F03 toward and away from the wearing arm, F06, F09-F13), the same activities and confounders in a new order, P1 on the right wrist. Optional stress tests (X04 to X09) last, only if there is time."],
        ["Day 4", "Session 3: normal-wear day. 30 min together for setup and the final dump, plus 4 to 6 h of normal life. Any class day."],
        ["Day 5", "Spare (up to 2 h): redo trials lost to a reboot, a missing label or bad calibration."],
        ["", ""],
        ["Trial order seed", SEED],
        ["Firmware", "Session 1: main (fall code = 70edb92 / a874884, arm-ended-down 40 deg). Session 2 on: s2-arm20 12a613f (main + arm-ended-down 20 deg), frozen"],
        ["People", f"{N_PEOPLE} ({', '.join(PEOPLE)}), each always on the same wearable (Pn wears Wn; W5 is the spare). "
                   + ("One mat: two at the mat (faller and spotter), the third does activities; rotate every 5 falls."
                      if N_PEOPLE < 4 else "Pairs P1+P2 on Mat 1 and P3+P4 on Mat 2; faller and spotter swap every 5 falls.")],
        ["Cut", "D02 to D04, D06 and D17 are not planned (12-02, smaller team). Stress tests are not counted in any false-alarm rate."],
    ]
    for r in guide:
        g.append(r)
    g["A1"].font = Font(bold=True, size=14)
    for r in (3, 16):
        g.cell(r, 1).font = Font(bold=True)
        g.cell(r, 2).font = Font(bold=True)
    g.column_dimensions["A"].width = 20
    g.column_dimensions["B"].width = 100
    for row in g.iter_rows(min_row=4):
        row[1].alignment = Alignment(wrap_text=True, vertical="top")
        row[0].alignment = Alignment(vertical="top")

    # ---------------- Progress ----------------
    p = wb.create_sheet("Progress")

    # ---------------- Trials ----------------
    t = wb.create_sheet("Trials")
    cols = ["Row ID", "Session", "Person", "Order", "Label", "Activity", "Status", "Wrist end",
            "Labeller note", "Group", "Wearable", "Wrist", "Station", "Block", "Code", "Trial #",
            "Is fall", "Event kind", "Alerted", "Rejected by", "Score", "still_mg", "drop_cm",
            "Delivered", "Latency s", "Excluded", "Exclusion reason", "Correct"]
    widths = [14, 8, 7, 6, 10, 40, 11, 13, 36, 6, 9, 7, 13, 11, 7, 7, 7, 15, 8, 14, 8, 9, 9, 9, 9, 9, 22, 8]
    header(t, cols, widths, fill_from=cols.index("Event kind") + 1)

    rows = [[d["row_id"], d["session"], d["person"], d["order"], d["label"], d["activity"],
             "Planned", None, None, GROUP[d["person"]], d["wearable"], d["wrist"], d["station"],
             d["block"], d["code"], d["trial"], d["is_fall"]] for d in plan_rows()]
    for r in rows:
        t.append(r)
    last = t.max_row
    for r in range(2, last + 1):
        t.cell(r, 28).value = (f'=IF(OR(S{r}="",Z{r}="Y"),"",IF(Q{r},S{r}="Y",S{r}="N"))')
        t.cell(r, 9).alignment = Alignment(wrap_text=True, vertical="top")

    # ---------------- Setup ----------------
    su = wb.create_sheet("Setup")
    header(su, ["Session", "Wearable", "Person", "Wrist", "Date", "PCB #", "Build line OK",
                "Strap position", "Calibrated at", "Battery start %", "Battery end %",
                "Viewer port", "Log name", "Notes"],
           [8, 9, 7, 7, 11, 8, 11, 14, 12, 11, 11, 9, 16, 30])
    for s in ("S0",) + SESSIONS + ("S3",):
        m = WEAR["S1" if s == "S0" else s]
        for person in PEOPLE:
            w, wrist = m[person]
            su.append([s, w, person, wrist])

    # ---------------- Wear ----------------
    we = wb.create_sheet("Wear")
    header(we, ["Person", "Wearable", "Block", "Date", "Start", "End", "Hours", "Battery start %",
                "Battery end %", "Alarms", "Log dumped", "Notes"],
           [7, 9, 13, 11, 8, 8, 7, 11, 11, 7, 10, 30])
    r = 2
    for blk in ("S3 wear day",):
        for i, person in enumerate(PEOPLE):
            we.append([person, f"W{i+1}", blk, None, None, None,
                       f'=IF(OR(E{r}="",F{r}=""),"",MOD(F{r}-E{r},1)*24)', None, None,
                       f'=COUNTIFS(Alarms!A:A,A{r},Alarms!C:C,C{r})'])
            we.cell(r, 7).number_format = "0.0"
            r += 1

    # ---------------- Alarms ----------------
    al = wb.create_sheet("Alarms")
    header(al, ["Person", "Wearable", "Block", "Time", "What you were doing", "Cancelled with green",
                "Notes"], [7, 9, 13, 8, 40, 12, 30])

    # ---------------- Deviations ----------------
    dv = wb.create_sheet("Deviations")
    header(dv, ["Date", "Session", "Person", "Wearable", "Row ID", "Type", "What happened",
                "Action taken", "Logged by"], [11, 8, 7, 9, 14, 16, 40, 30, 9])

    # ---------------- Progress content ----------------
    from openpyxl.utils import get_column_letter
    T = "Trials!"
    p.append(["Trials done per person and session"])
    p["A1"].font = Font(bold=True, size=13)
    p.append([])
    heads = ["Person"] + [f"{s} {k}" for s in SESSIONS for k in ("done", "planned")] + \
        ["Redo", "Total done"]
    p.append(heads)
    for c in range(1, len(heads) + 1):
        p.cell(3, c).font = Font(bold=True)
        p.cell(3, c).fill = HEAD_FILL
    first, last_p = 4, 3 + len(PEOPLE)
    for i, person in enumerate(PEOPLE):
        rr = first + i
        row = [person]
        for s in SESSIONS:
            row.append(f'=COUNTIFS({T}B:B,"{s}",{T}C:C,A{rr},{T}G:G,"Done")')
            row.append(f'=COUNTIFS({T}B:B,"{s}",{T}C:C,A{rr})')
        row.append(f'=COUNTIFS({T}C:C,A{rr},{T}G:G,"Redo")')
        row.append(f'=COUNTIFS({T}C:C,A{rr},{T}G:G,"Done")')
        p.append(row)
    letters = [get_column_letter(c) for c in range(2, len(heads) + 1)]
    p.append(["All"] + [f"=SUM({c}{first}:{c}{last_p})" for c in letters])
    p.cell(last_p + 1, 1).font = Font(bold=True)

    p.append([])
    p.append(["Results against the pass criteria (fill in after the analysis script runs)"])
    p.cell(last_p + 3, 1).font = Font(bold=True, size=13)
    p.append([])
    p.append(["Metric", "Count", "Of", "Rate", "Target", "Pass"])
    hdr = last_p + 5
    for c in range(1, 7):
        p.cell(hdr, c).font = Font(bold=True)
        p.cell(hdr, c).fill = HEAD_FILL
    sens, lb, adl, conf, wear, dlv, lat = range(hdr + 1, hdr + 8)
    done = f'{T}G:G,"Done",{T}Z:Z,"<>Y",{T}S:S,"<>"'

    def rate(r, op):
        return f'=IF(C{r}=0,"",B{r}/C{r})', f'=IF(D{r}="","",IF(D{r}{op}E{r},"PASS","FAIL"))'
    p.append(["Sensitivity, all staged falls",
              f'=COUNTIFS({T}N:N,"Fall",{done},{T}S:S,"Y")',
              f'=COUNTIFS({T}N:N,"Fall",{done})', rate(sens, ">=")[0], 0.95, rate(sens, ">=")[1]])
    p.append(["Sensitivity, one-sided 95% lower bound", None, None,
              f'=IF(C{sens}=0,"",IF(B{sens}=0,0,BETA.INV(0.05,B{sens},C{sens}-B{sens}+1)))',
              None, None])
    p.append(["False alarms, SisFall ADLs (planned D codes)",
              f'=COUNTIFS({T}N:N,"ADL",{done},{T}S:S,"Y")',
              f'=COUNTIFS({T}N:N,"ADL",{done})', rate(adl, "<=")[0], 0.05, rate(adl, "<=")[1]])
    p.append(["False alarms, wrist confounders (stress tests not counted)",
              f'=COUNTIFS({T}N:N,"Confounder",{done},{T}S:S,"Y")',
              f'=COUNTIFS({T}N:N,"Confounder",{done})', rate(conf, "<=")[0], 0.10,
              rate(conf, "<=")[1]])
    p.append(["False alarms per 4 h, normal wear",
              "=COUNTA(Alarms!A2:A1000)", f"=SUM(Wear!G2:G{1 + len(PEOPLE)})",
              f'=IF(C{wear}=0,"",B{wear}/C{wear}*4)', 1,
              f'=IF(D{wear}="","",IF(D{wear}<=E{wear},"PASS","FAIL"))'])
    p.append(["Delivery, alerts reaching the dashboard",
              f'=COUNTIFS({T}S:S,"Y",{T}X:X,"Y")',
              f'=COUNTIFS({T}S:S,"Y")', rate(dlv, ">=")[0], 1, rate(dlv, ">=")[1]])
    p.append(["Delivery latency, max (s), target 10 s", None, None,
              f'=IF(COUNT({T}Y:Y)=0,"",MAX({T}Y:Y))', 10,
              f'=IF(D{lat}="","",IF(D{lat}<=E{lat},"PASS","FAIL"))'])
    for rr in (sens, lb, adl, conf, dlv):
        p.cell(rr, 4).number_format = "0.0%"
        p.cell(rr, 5).number_format = "0%"
    p.cell(wear, 3).number_format = "0.0"
    p.cell(wear, 4).number_format = "0.00"
    p.append([])
    p.append(["Wear hours are in the Of column of the normal-wear row. Excluded trials and trials with no analysis result yet are left out."])
    p.column_dimensions["A"].width = 40
    for col in letters:
        p.column_dimensions[col].width = 11

    wb.save(OUT)
    print(f"wrote {OUT}: {len(rows)} trials")


if __name__ == "__main__":
    build()
