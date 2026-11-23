#!/usr/bin/env python3
"""Match a fall-test session's labels to the wearable's event-log dump.

    python3 tools/fall_session.py logs/raw/fall_pcb91_2026-11-23_session.log

Reads the last EVLOG dump in the log (the board prints it each time USB opens)
and <log>.labels.txt, written by the "Test moves" buttons in
tools/wearable_view.py as "hh:mm:ss uptime LABEL" (uptime "-" on battery).

Clock: each boot's start on the wall clock comes from
  1. a label with a board uptime (CONNECT, written when USB lines resume),
  2. else a "POWER CYCLED" label (the board starts about 1 s later).
A "SYNC green-tap" label then snaps to the GREEN marker the board logged
within 15 s of it. Labels belong to the boot after the last POWER CYCLED
before them; the dump's boot is the newest.

For each move label, the events in [-2 s, +WINDOW s] of it are summarised:
ALARM if a FALL passed every check, else the check that rejected it, else the
best classifier score. low20 is the height 10-20 s after the event minus 5-2 s
before it (cm, from the EVTRACE; negative = stayed lower), the candidate
"still on the floor" check. Unlabelled alarms are listed at the end.
"""

import argparse
import collections
import os
import re
import sys

EV_RE = re.compile(r"EVLOG #\d+ boot=(\d+) t=([\d.]+)s (\w+) score=(-?[\d.]+) thr=(-?[\d.]+) "
                   r"f=\[([^\]]*)\] still_mg=(\S+) drop_cm=(\S+) max_drop_cm=(\S+)")
TILT_RE = re.compile(r"EVTILT boot=(\d+) t=([\d.]+)s pre=\[([^\]]*)\] post=\[([^\]]*)\] deg=(-?\d+)")
TRACE_RE = re.compile(r"EVTRACE boot=(\d+) t=([\d.]+)s step_ms=(\d+) pre=(\d+) cm=(.*)")
BEGIN_RE = re.compile(r"EVLOG begin: .* this is boot (\d+)")
ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")
SESSION = {"CONNECT", "SYNC green-tap", "POWER CYCLED", "UNDO"}
MARKERS = {"GREEN", "CANCEL", "LIVE"}
REJECT = {"FALL_MOVING": "moving after", "FALL_NO_DROP": "no baro drop",
          "FALL_ARM_DOWN": "arm ended down", "FALL_ARM_UP": "arm raised before",
          "FALL_BUSY": "busy (earlier check)", "FALL_REPEAT": "repeat (<20 s)"}


def hms(s):
    h, m, x = s.split(":")
    return int(h) * 3600 + int(m) * 60 + float(x)


def fmt(sec):
    sec = int(round(sec)) % 86400
    return "%02d:%02d:%02d" % (sec // 3600, sec % 3600 // 60, sec % 60)


def read_dump(path):
    """Events of the last dump: list of dicts, and the boot it was printed in."""
    lines = [ANSI_RE.sub("", ln) for ln in open(path, errors="replace")]
    start = max((i for i, ln in enumerate(lines) if BEGIN_RE.search(ln)), default=None)
    if start is None:
        sys.exit("no EVLOG dump in " + path)
    cur = int(BEGIN_RE.search(lines[start]).group(1))
    evs, seen, traces = [], set(), []
    for ln in lines[start:]:
        if "EVLOG end" in ln:
            break
        m = EV_RE.search(ln)
        if m:
            b, t, kind = int(m.group(1)), float(m.group(2)), m.group(3)
            if (b, t, kind) in seen:
                continue
            seen.add((b, t, kind))
            num = lambda v: None if v == "-" else int(v)
            evs.append({"boot": b, "t": t, "kind": kind, "score": float(m.group(4)),
                        "still": num(m.group(7)), "drop": num(m.group(8)),
                        "max_drop": num(m.group(9)), "deg": None})
            continue
        m = TRACE_RE.search(ln)
        if m:
            cm = [None if v == "x" else int(v) for v in m.group(5).split()]
            traces.append({"boot": int(m.group(1)), "t": float(m.group(2)),
                           "step": int(m.group(3)) / 1000, "pre": int(m.group(4)), "cm": cm})
            continue
        m = TILT_RE.search(ln)
        if m:
            b, t = int(m.group(1)), float(m.group(2))
            for e in reversed(evs):
                if e["boot"] == b and abs(e["t"] - t) < 0.002 and e["kind"].startswith("FALL"):
                    e["deg"] = int(m.group(5))
                    break
    return evs, cur, traces


def stayed(tr):
    """Height 10-20 s after the trigger minus 5-2 s before it, cm (down < 0):
    medians, so the arm-swing pressure spikes around the event don't count."""
    def med(lo, hi):
        v = sorted(c for i, c in enumerate(tr["cm"])
                   if c is not None and lo <= (i - tr["pre"]) * tr["step"] <= hi)
        return v[len(v) // 2] if v else None
    a, b = med(-5, -2), med(10, 20)
    return None if a is None or b is None else b - a


def read_labels(path):
    out = []
    for ln in open(path):
        p = ln.rstrip("\n").split(" ", 2)
        if len(p) < 3:
            continue
        out.append({"wall": hms(p[0]), "up": None if p[1] == "-" else hms(p[1]), "text": p[2]})
    # UNDO drops the move label before it.
    kept = []
    for lab in out:
        if lab["text"] == "UNDO":
            for i in range(len(kept) - 1, -1, -1):
                if kept[i]["text"] not in SESSION:
                    del kept[i]
                    break
        else:
            kept.append(lab)
    return kept


def boot_starts(labels, evs, cur):
    """boot -> wall-clock second of day at uptime 0."""
    # A boot ends at a POWER CYCLED label, or where two uptime labels put the
    # boot start more than 10 s apart (a reset nobody labelled, e.g. a flash).
    cycles, last_start = [], None
    for i, lab in enumerate(labels):
        if lab["text"] == "POWER CYCLED":
            cycles.append(i)
            last_start = None
        elif lab["up"] is not None:
            st = lab["wall"] - lab["up"]
            if last_start is not None and abs(st - last_start) > 10:
                cycles.append(i - 0.5)
            last_start = st
    for i, lab in enumerate(labels):
        lab["boot"] = cur - sum(1 for c in cycles if c > i)
    start, how = {}, {}
    for lab in labels:
        if lab["up"] is not None:
            start.setdefault(lab["boot"], []).append(lab["wall"] - lab["up"])
    start = {b: sorted(v)[len(v) // 2] for b, v in start.items()}
    how = {b: "uptime label" for b in start}
    for i in cycles:
        if i != int(i):
            continue
        b = labels[i]["boot"] + 1
        if b not in start:
            start[b], how[b] = labels[i]["wall"] + 1.0, "POWER CYCLED label"
    # Snap to the green tap logged by the board.
    for lab in labels:
        b = lab["boot"]
        if lab["text"] != "SYNC green-tap" or b not in start:
            continue
        greens = [e for e in evs if e["boot"] == b and e["kind"] == "GREEN"]
        best = min(greens, key=lambda e: abs(start[b] + e["t"] - lab["wall"]), default=None)
        if best and abs(start[b] + best["t"] - lab["wall"]) < 15:
            start[b], how[b] = lab["wall"] - best["t"], "green tap"
    return start, how


def summarise(win):
    alarms = [e for e in win if e["kind"] == "FALL"]
    falls = [e for e in win if e["kind"].startswith("FALL")]
    marks = sorted({e["kind"] for e in win if e["kind"] in MARKERS - {"GREEN"}})
    if alarms:
        e = max(alarms, key=lambda e: e["score"])
        verdict = "ALARM"
    elif falls:
        e = max(falls, key=lambda e: e["score"])
        verdict = "no: " + REJECT.get(e["kind"], e["kind"])
    else:
        adl = [e for e in win if e["kind"] == "ADL"]
        e = max(adl, key=lambda e: e["score"], default=None)
        verdict = "no: classifier ADL" if e else "no: nothing logged"
    return verdict, e, marks


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("log")
    ap.add_argument("--labels", help="default: <log>.labels.txt")
    ap.add_argument("--window", type=float, default=15.0, help="seconds after a label (default 15)")
    a = ap.parse_args()
    labels_path = a.labels or os.path.splitext(a.log)[0] + ".labels.txt"
    evs, cur, traces = read_dump(a.log)
    labels = read_labels(labels_path)
    start, how = boot_starts(labels, evs, cur)

    print("dump printed in boot %d; %d events" % (cur, len(evs)))
    for b in sorted({e["boot"] for e in evs} | set(start)):
        s = "%s (%s)" % (fmt(start[b]), how[b]) if b in start else "unknown: events of this boot are skipped"
        print("  boot %d starts %s" % (b, s))
    oldest = min(((e["boot"], e["t"]) for e in evs), default=None)
    if oldest:
        print("  oldest stored event: boot %d t=%.1f s (labels before it have no data)" % oldest)
    print()

    used = set()
    rows = []
    print("%-8s %-24s %-24s %7s %5s %5s %5s %5s %6s  %s" % (
        "time", "move", "verdict", "score", "deg", "still", "drop", "max", "low20", "markers"))
    for i, lab in enumerate(labels):
        if lab["text"] in SESSION:
            continue
        b = lab["boot"]
        if b not in start:
            print("%-8s %-24s (boot %d: no clock)" % (fmt(lab["wall"]), lab["text"], b))
            continue
        t0 = lab["wall"] - start[b]
        nxt = next((x["wall"] for x in labels[i + 1:] if x["text"] not in SESSION), None)
        t1 = t0 + a.window if nxt is None else min(t0 + a.window, nxt - start[b] - 2)
        if oldest and (b, t0) < oldest:
            print("%-8s %-24s (older than the stored log)" % (fmt(lab["wall"]), lab["text"]))
            continue
        win = [e for e in evs if e["boot"] == b and t0 - 2 <= e["t"] <= t1]
        used.update(id(e) for e in win)
        verdict, e, marks = summarise(win)
        g = lambda k: "-" if e is None or e.get(k) is None else str(e[k])
        tr = next((x for x in traces if x["boot"] == b and t0 - 2 <= x["t"] <= t1), None)
        low = None if tr is None else stayed(tr)
        print("%-8s %-24s %-24s %7s %5s %5s %5s %5s %6s  %s" % (
            fmt(lab["wall"]), lab["text"][:24], verdict, "-" if e is None else "%.2f" % e["score"],
            g("deg"), g("still"), g("drop"), g("max_drop"), "-" if low is None else str(low),
            " ".join(marks)))
        rows.append((lab["text"], verdict))

    print()
    by = collections.OrderedDict()
    for move, verdict in rows:
        by.setdefault(move, []).append(verdict == "ALARM")
    print("%-24s %4s %6s" % ("move", "n", "alarms"))
    for move, v in by.items():
        print("%-24s %4d %6d" % (move, len(v), sum(v)))

    stray = [e for e in evs if e["kind"] == "FALL" and id(e) not in used]
    if stray:
        print("\nalarms with no label:")
        for e in stray:
            w = fmt(start[e["boot"]] + e["t"]) if e["boot"] in start else "boot %d t=%.0f" % (e["boot"], e["t"])
            print("  %s score %.2f deg %s still %s drop %s/%s" % (
                w, e["score"], e["deg"], e["still"], e["drop"], e["max_drop"]))


if __name__ == "__main__":
    main()
