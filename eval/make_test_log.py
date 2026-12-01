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
    "D01": "Walking slowly (100 s)",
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

PEOPLE = ["P1", "P2", "P3", "P4", "P5"]
GROUP = {"P1": "A", "P2": "A", "P3": "A", "P4": "B", "P5": "B"}
# Session 3 board swap stays inside each group, so the groups can run on different days.
WEAR = {
    "S1": {p: (f"W{i+1}", "Left") for i, p in enumerate(PEOPLE)},
    "S2": {p: (f"W{i+1}", "Left") for i, p in enumerate(PEOPLE)},
    "S3": {"P1": ("W2", "Right"), "P2": ("W3", "Left"), "P3": ("W1", "Left"),
           "P4": ("W5", "Right"), "P5": ("W4", "Left")},
}


def session_codes(s):
    """(code, repeats) done by one person in session s."""
    adl = [c for c in ADLS if c not in ("D01", "D02", "D03", "D04")]
    if s == "S1":
        adl = list(ADLS)  # D01-D04 (100 s each) only once, in Session 1
    x01 = 2 if s in ("S1", "S2") else 1
    conf = [("X01", x01)] + [(c, 1) for c in CONF if c != "X01"]
    return [(c, 1) for c in FALLS], [(c, 1) for c in adl] + conf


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
    rng = random.Random(SEED)
    trial_no = {}
    rows = []
    for s in ("S1", "S2", "S3"):
        for person in PEOPLE:
            falls, acts = session_codes(s)
            fall_list = [c for c, n in falls for _ in range(n)]
            rng.shuffle(fall_list)
            act_list = [c for c, n in acts for _ in range(n)]
            stations = sorted({STATION[c] for c in act_list})
            rng.shuffle(stations)
            ordered = []
            for st in stations:
                group = [c for c in act_list if STATION[c] == st]
                rng.shuffle(group)
                ordered += group
            seq = [(c, "Fall", "Mat") for c in fall_list] + \
                  [(c, "ADL" if c.startswith("D") else "Confounder", STATION[c]) for c in ordered]
            w, wrist = WEAR[s][person]
            for i, (code, block, st) in enumerate(seq, 1):
                k = (person, code)
                trial_no[k] = trial_no.get(k, 0) + 1
                n = trial_no[k]
                rows.append({"row_id": f"{s}-{person}-{i:02d}", "session": s, "person": person,
                             "order": i, "label": f"{code} t{n}",
                             "activity": FALLS.get(code) or ADLS.get(code) or CONF.get(code),
                             "wearable": w, "wrist": wrist, "station": st, "block": block,
                             "code": code, "trial": n, "is_fall": block == "Fall"})
    return rows


def build():
    # openpyxl only for building the sheet; the plan itself needs nothing extra.
    from openpyxl import Workbook
    from openpyxl.styles import Alignment, Font, PatternFill
    HEAD_FILL = PatternFill("solid", fgColor="E8EEF4")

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
        ["Wear", "Each person fills their own evening normal-wear rows."],
        ["Alarms", "Any alarm during normal wear: cancel with green, then add a row here (time and what you were doing)."],
        ["Deviations", "Anything off-plan: excluded trial, stopped fall, reboot, swap, firmware issue."],
        ["Progress", "Live counts per person and session, and the results against the pass criteria."],
        ["Do not", "Edit Row ID, Order, Label or Code. Sort the Trials sheet for everyone (use your own filter instead). Change thresholds."],
        ["", ""],
        ["Schedule", ""],
        ["Day 1", "Short Session 0 (45 min), then Session 1 (2 h). Dump, process, then evening normal wear."],
        ["Day 2", "Dump wear logs, Session 2 (2 h). Process, then evening normal wear."],
        ["Day 3", "Session 3 (2.5 h): board swap, P1 and P4 right wrist, concurrent-fall block. Spare 1 h for redos."],
        ["", ""],
        ["Trial order seed", SEED],
        ["Firmware", "final_integration a874884 (frozen)"],
        ["Session 3 wearables", "Group A: P1-W2, P2-W3, P3-W1. Group B: P4-W5, P5-W4. P1 and P4 on the right wrist."],
        ["D01 to D04", "100 s walking and jogging, done once per person, in Session 1 only."],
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
    for s in ("S0", "S1", "S2", "S3"):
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
    for blk in ("Day 1 evening", "Day 2 evening"):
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
    T = "Trials!"
    p.append(["Trials done per person and session"])
    p["A1"].font = Font(bold=True, size=13)
    p.append([])
    p.append(["Person", "S1 done", "S1 planned", "S2 done", "S2 planned", "S3 done", "S3 planned",
              "Redo", "Total done"])
    for c in range(1, 10):
        p.cell(3, c).font = Font(bold=True)
        p.cell(3, c).fill = HEAD_FILL
    for i, person in enumerate(PEOPLE):
        rr = 4 + i
        row = [person]
        for s in ("S1", "S2", "S3"):
            row.append(f'=COUNTIFS({T}B:B,"{s}",{T}C:C,A{rr},{T}G:G,"Done")')
            row.append(f'=COUNTIFS({T}B:B,"{s}",{T}C:C,A{rr})')
        row.append(f'=COUNTIFS({T}C:C,A{rr},{T}G:G,"Redo")')
        row.append(f'=COUNTIFS({T}C:C,A{rr},{T}G:G,"Done")')
        p.append(row)
    p.append(["All", "=SUM(B4:B8)", "=SUM(C4:C8)", "=SUM(D4:D8)", "=SUM(E4:E8)", "=SUM(F4:F8)",
              "=SUM(G4:G8)", "=SUM(H4:H8)", "=SUM(I4:I8)"])
    p.cell(9, 1).font = Font(bold=True)

    p.append([])
    p.append(["Results against the pass criteria (fill in after the analysis script runs)"])
    p.cell(11, 1).font = Font(bold=True, size=13)
    p.append([])
    p.append(["Metric", "Count", "Of", "Rate", "Target", "Pass"])
    for c in range(1, 7):
        p.cell(13, c).font = Font(bold=True)
        p.cell(13, c).fill = HEAD_FILL
    done = f'{T}G:G,"Done",{T}Z:Z,"<>Y",{T}S:S,"<>"'
    p.append(["Sensitivity, all staged falls",
              f'=COUNTIFS({T}N:N,"Fall",{done},{T}S:S,"Y")',
              f'=COUNTIFS({T}N:N,"Fall",{done})',
              '=IF(C14=0,"",B14/C14)', 0.95, '=IF(D14="","",IF(D14>=E14,"PASS","FAIL"))'])
    p.append(["Sensitivity, one-sided 95% lower bound", None, None,
              '=IF(C14=0,"",IF(B14=0,0,BETA.INV(0.05,B14,C14-B14+1)))', None, None])
    p.append(["False alarms, SisFall ADLs (D01 to D19)",
              f'=COUNTIFS({T}N:N,"ADL",{done},{T}S:S,"Y")',
              f'=COUNTIFS({T}N:N,"ADL",{done})',
              '=IF(C16=0,"",B16/C16)', 0.05, '=IF(D16="","",IF(D16<=E16,"PASS","FAIL"))'])
    p.append(["False alarms, wrist confounders",
              f'=COUNTIFS({T}N:N,"Confounder",{done},{T}S:S,"Y")',
              f'=COUNTIFS({T}N:N,"Confounder",{done})',
              '=IF(C17=0,"",B17/C17)', 0.10, '=IF(D17="","",IF(D17<=E17,"PASS","FAIL"))'])
    p.append(["False alarms per 4 h, normal wear",
              "=COUNTA(Alarms!A2:A1000)", "=SUM(Wear!G2:G11)",
              '=IF(C18=0,"",B18/C18*4)', 1, '=IF(D18="","",IF(D18<=E18,"PASS","FAIL"))'])
    p.append(["Delivery, alerts reaching the dashboard",
              f'=COUNTIFS({T}S:S,"Y",{T}X:X,"Y")',
              f'=COUNTIFS({T}S:S,"Y")',
              '=IF(C19=0,"",B19/C19)', 1, '=IF(D19="","",IF(D19>=E19,"PASS","FAIL"))'])
    p.append(["Delivery latency, max (s), target 10 s", None, None,
              f'=IF(COUNT({T}Y:Y)=0,"",MAX({T}Y:Y))', 10,
              '=IF(D20="","",IF(D20<=E20,"PASS","FAIL"))'])
    for rr in (14, 15, 16, 17, 19):
        p.cell(rr, 4).number_format = "0.0%"
        p.cell(rr, 5).number_format = "0%"
    p.cell(18, 3).number_format = "0.0"
    p.cell(18, 4).number_format = "0.00"
    p.append([])
    p.append(["Wear hours are in the Of column of the normal-wear row. Excluded trials and trials with no analysis result yet are left out."])
    p.column_dimensions["A"].width = 40
    for col in "BCDEFGHI":
        p.column_dimensions[col].width = 11

    wb.save(OUT)
    print(f"wrote {OUT}: {len(rows)} trials")


if __name__ == "__main__":
    build()
