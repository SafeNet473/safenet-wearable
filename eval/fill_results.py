#!/usr/bin/env python3
"""Score the held-out test: match every labelled trial to the wearable's event log.

    python fill_results.py RESULTS_DIR        (mesh ids and offsets from eval/wearables.json)
    usually run through end_session.ps1; see WORKFLOW.md.

RESULTS_DIR layout (one viewer log per wearable per session):
    S1/S1_W1_P1.log  S1/S1_W1_P1.labels.txt  ...  S1/walk_*.log (dashboard)
    S2/...
    S3/S3_W1_P1.log ...       (normal-wear day: alarms only, no planned trials)
    wear/day1_W1_P1.log ...   (other normal wear, optional)

Labels: the labeller types the activity code in the viewer's label box, e.g.
"F04", optionally with the trial ("F04 t2") and words after it ("F04 propped").
Each code is matched to that person's planned rows for that session in order.

Writes to RESULTS_DIR:
    trials_filled.csv  one row per planned trial, in the Trials sheet's order.
                       Columns R to AA can be pasted straight into the sheet.
    unmatched.csv      labels that fit no planned row, and alarms with no label.
    wear_alarms.csv    FALL alarms found in the normal-wear logs.
Uses tools/fall_session.py from the final_integration checkout for parsing and
clock matching, so the verdicts are the same as that tool prints.
"""
import argparse
import csv
import datetime
import glob
import json
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from make_test_log import plan_rows  # noqa: E402

DEFAULT_TOOLS = os.path.join(HERE, "..", "tools")
LOG_RE = re.compile(r"(S\d)_(W\d)_(P\d)\.log$", re.I)
WEAR_RE = re.compile(r"(day\d|S3)_(W\d)_(P\d)\.log$", re.I)
CODE_RE = re.compile(r"^\s*([FDX]\d\d)(?:\s+t(\d+))?\s*(.*)$", re.I)
DASH_RE = re.compile(r"^(\d\d:\d\d:\d\d) SN t=[\d.]+ ALERT .*?\bw=(\S+).*?\bseq=(\S+)")
SHEET_COLS = ["Event kind", "Alerted", "Rejected by", "Score", "still_mg", "drop_cm",
              "Delivered", "Latency s", "Excluded", "Exclusion reason"]
DELIVERY_WINDOW = (-2, 30)   # dashboard ALERT within this many s of the wearable's event
BUSY_LOOKBACK = 75           # an uncancelled alarm this recent may still be running
                             # (S0, 2026-12-02: 13 s grace + 60 s "no anchor came back")


STAMP_RE = re.compile(r"(?<!^)(?=\[\d\d:\d\d:\d\d\.\d+,\d+\])")
TRACE_CM_RE = re.compile(r"EVTRACE .* cm=(.*)$")


def read_dump(fs, log):
    """fs.read_dump on a cleaned copy of the log.

    The board's log buffer can overrun during a dump, so one line is cut off
    and the next is glued onto it (S0 2026-12-02: an EVTRACE ending "cm= 0 -"
    followed by the next line), which fall_session.read_dump cannot parse.
    Glued lines are split at their timestamps and cut-off traces dropped; the
    raw log is never changed.

    Every dump in the log is read, not only the last: the flash log keeps only
    the newest events, so by the end-of-session dump a session's first falls
    can have rolled out, and the halfway dump is where they still are (S1,
    2026-12-03: P3's first 7 falls). Events and traces are merged without
    duplicates; the boot reported is the last dump's."""
    import tempfile
    out = []
    for ln in open(log, errors="replace"):
        for part in STAMP_RE.split(fs.ANSI_RE.sub("", ln.rstrip("\n"))):
            m = TRACE_CM_RE.search(part)
            if m and not all(v == "x" or v.lstrip("-").isdigit() for v in m.group(1).split()):
                continue
            out.append(part)
    begins = [i for i, ln in enumerate(out) if fs.BEGIN_RE.search(ln)] or [0]
    evs, traces, cur = {}, {}, None
    for k, b0 in enumerate(begins):
        seg = out[b0:begins[k + 1] if k + 1 < len(begins) else len(out)]
        fd, tmp = tempfile.mkstemp(suffix=".log")
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                f.write("\n".join(seg) + "\n")
            e_list, cur, t_list = fs.read_dump(tmp)
        finally:
            os.remove(tmp)
        for e in e_list:
            evs[(e["boot"], e["t"], e["kind"])] = e
        for t in t_list:
            traces[(t["boot"], t["t"])] = t
    order = lambda x: (x["boot"], x["t"])
    return sorted(evs.values(), key=order), cur, sorted(traces.values(), key=order)


def load_fall_session(tools):
    path = os.path.join(tools, "fall_session.py")
    if not os.path.exists(path):
        sys.exit("fall_session.py not found in %s (use --tools)" % tools)
    spec = importlib.util.spec_from_file_location("fall_session", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


DASH_NAME_RE = re.compile(r"walk_(\d{4}-\d\d-\d\d)_")


def read_dashboard(paths, hms, day=None):
    """wearable mesh id -> wall seconds of day of each alert (first copy of each).

    Dashboard lines carry only hh:mm:ss, and the Pi's service keeps one log for
    days. With day (YYYY-MM-DD), only that day's lines count: the date comes
    from the file name, plus one each time the clock wraps past midnight."""
    out, seen = {}, set()
    for p in paths:
        m = DASH_NAME_RE.search(os.path.basename(p))
        cur = datetime.date.fromisoformat(m.group(1)) if m else None
        prev = None
        for ln in open(p, errors="replace"):
            m = DASH_RE.match(ln.strip())
            if not m:
                continue
            wall, wid, seq = hms(m.group(1)), m.group(2), m.group(3)
            if prev is not None and cur is not None and wall < prev - 12 * 3600:
                cur += datetime.timedelta(days=1)
            prev = wall
            if day and cur and cur.isoformat() != day:
                continue
            if (wid, seq) in seen:
                continue
            seen.add((wid, seq))
            out.setdefault(wid, []).append(wall)
    return out


RESET_RE = re.compile(r"EVLOG boot=(\d+) reset_cause=(0x[0-9a-f]+)")
RESET_NAMES = {0x0: "power-on", 0x1: "reset pin", 0x2: "crash/software", 0x4: "brownout",
               0x10: "watchdog", 0x20: "debugger", 0x100: "CPU lockup"}


def reset_causes(fs, log):
    """boot -> reset cause, from the newest dump in the log."""
    out = {}
    for ln in open(log, errors="replace"):
        m = RESET_RE.search(fs.ANSI_RE.sub("", ln))
        if m:
            out[int(m.group(1))] = int(m.group(2), 16)
    return out


def health(fs, log, evs, start, scored):
    """What went wrong on this wearable this session, in a few counts."""
    if not start:
        return None
    first = min(start)
    boots = sorted({e["boot"] for e in evs if e["boot"] >= first} | set(start))
    causes = reset_causes(fs, log)
    resets = [(b, causes.get(b)) for b in boots if b > first]
    ins = [e for e in evs if e["boot"] >= first]
    return {
        "labels": len(scored),
        "excluded": sum(1 for r in scored if r["excl"]),
        "alarms": sum(1 for e in ins if e["kind"] == "FALL"),
        "sos": sum(1 for e in ins if e["kind"] == "LIVE" and round(e["score"]) == 2),
        "resets": ["boot %d %s" % (b, RESET_NAMES.get(c, "cause ?" if c is None else hex(c)))
                   for b, c in resets],
        "unlabelled": [b for b in boots if b not in start],
        "baro_na": sum(1 for e in ins if e["kind"].startswith("FALL") and e["kind"] != "FALL_BUSY"
                       and e["max_drop"] is None),
        "imu": sum(1 for e in ins if e["kind"] in ("IMU_STALL", "IMU_MISSING")),
    }


BEGIN_UP_RE = re.compile(r"\[(\d+):(\d\d):(\d\d)\.(\d+),\d+\].*EVLOG begin: .*this is boot (\d+)")


def boot_starts(fs, log, labels, evs):
    """boot -> wall-clock second of day at uptime 0, and each label's boot.

    fall_session.boot_starts numbers boots by counting resets back from the
    newest; a reset nobody saw (on battery, no buttons: S0 2026-12-02 had two)
    shifts every older boot by one. Here each CONNECT label is tied to the
    EVLOG dump it caused, which names its boot, so the numbers are the board's.
    A label belongs to the newest boot that started before it."""
    begins = []
    for ln in open(log, errors="replace"):
        m = BEGIN_UP_RE.search(fs.ANSI_RE.sub("", ln))
        if m:
            h, mi, s, frac, b = m.groups()
            begins.append((int(h) * 3600 + int(mi) * 60 + int(s) + float("0." + frac), int(b)))
    start, used = {}, set()
    for lab in labels:
        if lab["up"] is None:
            continue
        st = lab["wall"] - lab["up"]
        # The dump starts within a few seconds of the USB lines resuming.
        for i, (up, b) in enumerate(begins):
            if i not in used and 0 <= up - lab["up"] <= 10:
                used.add(i)
                start.setdefault(b, st)
                break
        else:
            for b, s0 in start.items():   # another uptime label of a known boot
                if abs(s0 - st) < 3:
                    break
    if not start and begins == []:
        # No timestamped dump lines (not a Zephyr console log): fall back to
        # fall_session's numbering, which is right when no reset went unseen.
        _, cur, _ = read_dump(fs, log)
        start, _ = fs.boot_starts(labels, evs, cur)
        return start
    known = sorted(start.items(), key=lambda kv: kv[1])
    for lab in labels:
        before = [b for b, s0 in known if s0 <= lab["wall"]]
        lab["boot"] = max(before) if before else None
    return start


def score_log(fs, log, window):
    """Each move label of one viewer log, scored as fall_session.py does."""
    labels_path = os.path.splitext(log)[0] + ".labels.txt"
    if not os.path.exists(labels_path):
        return None, "no labels file", [], {}, None
    evs, cur, traces = read_dump(fs, log)
    labels = fs.read_labels(labels_path)
    start = boot_starts(fs, log, labels, evs)
    last_t = {}
    for e in evs:
        last_t[e["boot"]] = max(last_t.get(e["boot"], 0), e["t"])
    oldest = min(((e["boot"], e["t"]) for e in evs), default=None)
    missing_imu = {e["boot"] for e in evs if e["kind"] == "IMU_MISSING"}
    stalls = [e for e in evs if e["kind"] == "IMU_STALL"]
    baro_stalls = [e for e in evs if e["kind"] == "BARO_STALL"]
    alarms = [e for e in evs if e["kind"] == "FALL"]
    cancels = [e for e in evs if e["kind"] == "CANCEL"]
    used = set()
    scored = []
    # The board's events only reach the log when it is plugged in (CONNECT dumps them).
    # A trial after the last CONNECT has no data yet; scoring it would read "nothing
    # logged", which looks like a result (S2 P1, 2026-12-04: 29 activities).
    connects = [x["wall"] for x in labels if x["text"] == "CONNECT"]
    last_dump = max(connects) if connects else None
    for i, lab in enumerate(labels):
        if lab["text"] in fs.SESSION:
            continue
        r = {"text": lab["text"], "wall": lab["wall"], "excl": "", "check": []}
        b = lab["boot"]
        if last_dump is not None and lab["wall"] > last_dump - 5:
            r["excl"] = "after the last log dump: plug the wearable in"
            scored.append(r)
            continue
        if b is None or b not in start:
            r["excl"] = "no clock for this boot"
            scored.append(r)
            continue
        # A later boot whose start nobody saw: if this label comes after the
        # last thing boot b logged, it may belong to that unseen boot.
        unseen = [x for x in last_t if x > b and x not in start and
                  not any(k > b and k < x for k in start)]
        if unseen and lab["wall"] > start[b] + last_t.get(b, 0):
            r["excl"] = "after an unlabelled reboot (boot %d): clock unknown" % min(unseen)
            scored.append(r)
            continue
        t0 = lab["wall"] - start[b]
        nxt = next((x["wall"] for x in labels[i + 1:] if x["text"] not in fs.SESSION), None)
        t1 = t0 + window if nxt is None else min(t0 + window, nxt - start[b] - 2)
        if oldest and (b, t0) < oldest:
            r["excl"] = "older than the stored log"
            scored.append(r)
            continue
        win = [e for e in evs if e["boot"] == b and t0 - 2 <= e["t"] <= t1]
        used.update(id(e) for e in win)
        verdict, e, _ = fs.summarise(win)
        r.update(verdict=verdict, ev=e, boot=b, start=start[b])
        if b in missing_imu:
            r["excl"] = "IMU_MISSING this boot"
        elif any(s["boot"] == b and t0 - 30 <= s["t"] <= t1 for s in stalls):
            r["excl"] = "IMU_STALL"
        elif (b + 1) in start and start[b + 1] < lab["wall"] + window:
            r["excl"] = "reboot during trial"
        if any(s["boot"] == b and t0 - 30 <= s["t"] <= t1 for s in baro_stalls):
            r["check"].append("BARO_STALL (kept, flagged)")
        if e and e["kind"].startswith("FALL") and e["max_drop"] is None:
            r["check"].append("baro drop n/a: barometer check passed open")
        prev = [a for a in alarms if a["boot"] == b and t0 - BUSY_LOOKBACK <= a["t"] < t0 - 2]
        if prev and verdict != "ALARM":
            last = max(prev, key=lambda a: a["t"])
            if not any(c["boot"] == b and last["t"] <= c["t"] < t0 for c in cancels):
                r["check"].append("alarm %.0f s before, not cancelled: detector may have been paused"
                                  % (t0 - last["t"]))
        scored.append(r)
    # Only boots this session's labels give a clock for: older boots in flash
    # are earlier sessions (e.g. tuning data), not this test.
    stray = [e for e in alarms if id(e) not in used and e["boot"] in start]
    return scored, "", stray, start, health(fs, log, evs, start, scored)


def verdict_str(r):
    """One label's result in words, for unmatched.csv."""
    if "verdict" not in r:
        return "no data: " + r["excl"]
    e = r["ev"]
    v = r["verdict"] + ("" if not e else " (%s score %.2f still %s maxdrop %s)" % (
        e["kind"], e["score"], e["still"], e["max_drop"]))
    if r["excl"]:
        v += "; excluded: " + r["excl"]
    if r["check"]:
        v += "; " + "; ".join(r["check"])
    return v


def to_sheet(r, wid, dash, offset=0.0):
    """A scored label -> the sheet's analysis columns. offset: the viewer computer's
    clock minus the dashboard computer's clock, in seconds."""
    out = dict.fromkeys(SHEET_COLS, "")
    if "verdict" not in r:
        out.update({"Excluded": "Y", "Exclusion reason": r["excl"]})
        return out
    e = r["ev"]
    alarm = r["verdict"] == "ALARM"
    out["Event kind"] = e["kind"] if e else ""
    out["Alerted"] = "Y" if alarm else "N"
    out["Rejected by"] = "" if alarm else r["verdict"].replace("no: ", "")
    if e:
        out["Score"] = "%.2f" % e["score"]
        out["still_mg"] = "" if e["still"] is None else e["still"]
        out["drop_cm"] = "" if e["drop"] is None else e["drop"]
    if alarm and wid is not None and e:
        ev_wall = r["start"] + e["t"] - offset  # on the dashboard computer's clock
        hits = [w for w in dash.get(wid, []) if DELIVERY_WINDOW[0] <= w - ev_wall <= DELIVERY_WINDOW[1]]
        if dash:
            out["Delivered"] = "Y" if hits else "N"
            out["Latency s"] = "%.0f" % max(0, min(hits) - ev_wall) if hits else ""
    out["Excluded"] = "Y" if r["excl"] else "N"
    out["Exclusion reason"] = r["excl"]
    return out


def load_config(path):
    """eval/wearables.json: COM port, mesh id and clock offset per wearable."""
    if not path or not os.path.exists(path):
        return {}
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def write_csv(path, header, rows):
    with open(path, "w", newline="", encoding="utf-8") as f:
        wr = csv.writer(f)
        wr.writerow(header)
        wr.writerows(rows)


def health_lines(session, hl):
    out = []
    for (w, p), h in sorted(hl.items()):
        if h is None:
            out.append("  %s %s: no clock (no CONNECT label): nothing scored" % (w, p))
            continue
        warn = []
        crashes = [x for x in h["resets"] if "power-on" not in x]
        if crashes:
            warn.append("CRASH REBOOTS: " + ", ".join(crashes))
        if h["unlabelled"]:
            warn.append("boots with no clock: %s" % h["unlabelled"])
        if h["sos"]:
            warn.append("SOS alarms: %d (red input?)" % h["sos"])
        if h["baro_na"]:
            warn.append("baro n/a on %d candidates" % h["baro_na"])
        if h["imu"]:
            warn.append("IMU stalls: %d" % h["imu"])
        pon = len(h["resets"]) - len(crashes)
        out.append("  %s %s: %d labels, %d excluded, %d alarms%s%s" % (
            w, p, h["labels"], h["excluded"], h["alarms"],
            ", %d power-on restarts" % pon if pon else "",
            ("  !! " + "; ".join(warn)) if warn else "  ok"))
    return ["%s health:" % session] + out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("results", help="folder with S1/ S2/ S3/ (and wear/)")
    ap.add_argument("--config", default=os.path.join(HERE, "wearables.json"),
                    help="mesh ids and clock offsets per wearable (default eval/wearables.json)")
    ap.add_argument("--ids", default="", help="mesh ids, overriding the config: W1=91,W2=92")
    ap.add_argument("--tools", default=DEFAULT_TOOLS, help="folder holding fall_session.py")
    ap.add_argument("--window", type=float, default=15.0, help="seconds after a label (default 15)")
    ap.add_argument("--offset", default="",
                    help="per wearable, its viewer computer's clock minus the dashboard "
                         "computer's, in s: e.g. W4=1.5,W5=1.5 (overrides the config)")
    a = ap.parse_args()
    fs = load_fall_session(a.tools)
    cfg = load_config(a.config)
    ids = {w: str(v["mesh_id"]) for w, v in cfg.get("wearables", {}).items() if v.get("mesh_id")}
    ids.update(kv.split("=", 1) for kv in a.ids.split(",") if "=" in kv)
    offsets = {w: float(v.get("clock_offset_s") or 0) for w, v in cfg.get("wearables", {}).items()}
    offsets.update({k.upper(): float(v) for k, v in
                    (kv.split("=", 1) for kv in a.offset.split(",") if "=" in kv)})

    plan = plan_rows()
    by_key = {}
    for row in plan:
        by_key.setdefault((row["session"], row["person"], row["code"]), []).append(row)
    results = {row["row_id"]: None for row in plan}
    unmatched = []
    logs_seen = set()
    healths = {}

    for sess_dir in sorted(glob.glob(os.path.join(a.results, "S[0-9]"))):
        session = os.path.basename(sess_dir).upper()
        logs = [l for l in sorted(glob.glob(os.path.join(sess_dir, "*.log")))
                if LOG_RE.search(os.path.basename(l))]
        if not logs:
            continue
        lab_files = glob.glob(os.path.join(sess_dir, "*.labels.txt"))
        day = datetime.date.fromtimestamp(max(os.path.getmtime(x) for x in lab_files)).isoformat() \
            if lab_files else None
        dash = read_dashboard(glob.glob(os.path.join(sess_dir, "walk_*.log")), fs.hms, day)
        if not dash:
            print("%s: no dashboard alerts for %s (walk_*.log): delivery left blank" % (session, day))
        healths[session] = {}
        for log in logs:
            s, w, p = (x.upper() for x in LOG_RE.search(os.path.basename(log)).groups())
            logs_seen.add((s, p))
            scored, err, stray, start, hl = score_log(fs, log, a.window)
            if err:
                print("%s: %s, skipped" % (log, err))
                continue
            healths[session][(w, p)] = hl
            wid = ids.get(w)
            if dash and wid is None:
                print("%s: no mesh id for %s (wearables.json): delivery left blank" % (log, w))
            # Group labels by code; give planned rows the valid labels first, in order.
            by_code = {}
            for r in scored:
                cm = CODE_RE.match(r["text"])
                if not cm:
                    unmatched.append([s, w, p, fs.fmt(r["wall"]), r["text"], "not an activity code",
                                      verdict_str(r)])
                    continue
                r["note"] = cm.group(3)
                r["tn"] = int(cm.group(2)) if cm.group(2) else None
                by_code.setdefault(cm.group(1).upper(), []).append(r)
            for code, labs in by_code.items():
                rows = by_key.get((s, p, code), [])
                if not rows:
                    for r in labs:
                        unmatched.append([s, w, p, fs.fmt(r["wall"]), r["text"],
                                          "%s is not planned for %s in %s" % (code, p, s),
                                          verdict_str(r)])
                    continue
                free = list(rows)
                pending = []
                for r in labs:   # an explicit trial number wins
                    tgt = next((x for x in free if r["tn"] is not None and x["trial"] == r["tn"]), None)
                    if tgt:
                        results[tgt["row_id"]] = (r, wid, dash, offsets.get(w, 0.0))
                        free.remove(tgt)
                    else:
                        pending.append(r)
                pending.sort(key=lambda r: (bool(r["excl"]), r["wall"]))
                for r in pending:
                    if free:
                        tgt = free.pop(0)
                        results[tgt["row_id"]] = (r, wid, dash, offsets.get(w, 0.0))
                    else:
                        why = "more %s labels than planned (redo of a lost trial?)" % code
                        if r["excl"]:
                            why += "; this one has no usable data: " + r["excl"]
                        unmatched.append([s, w, p, fs.fmt(r["wall"]), r["text"], why,
                                          verdict_str(r)])
            for e in stray:
                when = fs.fmt(start[e["boot"]] + e["t"]) if e["boot"] in start else \
                    "boot %d t=%.0f" % (e["boot"], e["t"])
                unmatched.append([s, w, p, when, "ALARM score %.2f" % e["score"],
                                  "alarm with no label: labelling error or false alarm",
                                  "FALL still %s maxdrop %s" % (e["still"], e["max_drop"])])

    header = ["Row ID", "Label"] + SHEET_COLS + ["Label time", "Label note", "Check"]
    rows_out = []
    counts = {}
    for row in plan:
        got = results[row["row_id"]]
        c = counts.setdefault(row["session"], {"scored": 0, "excluded": 0, "no label": 0})
        if got:
            r, wid, dash, off = got
            cols = to_sheet(r, wid, dash, off)
            extra = [fs.fmt(r["wall"]), r.get("note", ""), "; ".join(r["check"])]
            c["excluded" if cols["Excluded"] == "Y" else "scored"] += 1
        elif (row["session"], row["person"]) in logs_seen and row["block"] != "Stress":
            # (optional stress tests left undone are simply blank, not excluded)
            cols = dict.fromkeys(SHEET_COLS, "")
            cols.update({"Excluded": "Y", "Exclusion reason": "no label found"})
            extra = ["", "", ""]
            c["no label"] += 1
        else:
            cols, extra = dict.fromkeys(SHEET_COLS, ""), ["", "", ""]
        rows_out.append([row["row_id"], row["label"]] + [cols[k] for k in SHEET_COLS] + extra)
    um_header = ["Session", "Wearable", "Person", "Time", "Label or alarm", "Problem", "Result"]
    out = os.path.join(a.results, "trials_filled.csv")
    write_csv(out, header, rows_out)
    write_csv(os.path.join(a.results, "unmatched.csv"), um_header, unmatched)

    # One snapshot per session, next to its raw logs: the record for the report.
    summary = []
    for session in sorted(healths):
        d = os.path.join(a.results, session)
        people = {p for (w, p) in healths[session]}
        mine = [r for r in rows_out if r[0].startswith(session + "-")
                and r[0].split("-")[1] in people]
        if mine:
            write_csv(os.path.join(d, session + "_results.csv"), header, mine)
        write_csv(os.path.join(d, session + "_unmatched.csv"), um_header,
                  [u for u in unmatched if u[0] == session])
        lines = health_lines(session, healths[session])
        c = counts.get(session)
        if c:
            lines.insert(1, "  trials: %d scored, %d excluded, %d with no label (of %d planned)"
                         % (c["scored"], c["excluded"], c["no label"], len(mine)))
        n_um = sum(1 for u in unmatched if u[0] == session)
        lines.append("  unmatched items: %d (see %s_unmatched.csv)" % (n_um, session))
        with open(os.path.join(d, session + "_health.txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
        summary += lines + [""]

    wear = []
    for log in sorted(glob.glob(os.path.join(a.results, "wear", "*.log")) +
                      glob.glob(os.path.join(a.results, "S3", "*.log"))):
        m = WEAR_RE.search(os.path.basename(log))
        if not m:
            continue
        evs, cur, _ = read_dump(fs, log)
        lp = os.path.splitext(log)[0] + ".labels.txt"
        labels = fs.read_labels(lp) if os.path.exists(lp) else []
        start = boot_starts(fs, log, labels, evs)
        for e in evs:
            if e["kind"] == "FALL" and (not start or e["boot"] >= min(start)):
                when = fs.fmt(start[e["boot"]] + e["t"]) if e["boot"] in start else \
                    "boot %d t=%.0f" % (e["boot"], e["t"])
                wear.append([m.group(1), m.group(2).upper(), m.group(3).upper(), when,
                             "%.2f" % e["score"], e["still"], e["drop"]])
    write_csv(os.path.join(a.results, "wear_alarms.csv"),
              ["Day", "Wearable", "Person", "Time", "Score", "still_mg", "drop_cm"], wear)

    print()
    print("\n".join(summary).rstrip())
    print("\nwear alarms: %d" % len(wear))
    print("wrote %s (paste columns Event kind..Exclusion reason into Trials!R:AA)" % out)


if __name__ == "__main__":
    main()
