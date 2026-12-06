#!/usr/bin/env python3
"""Real-call power test: SOS over SWD (no cancel), PPK2 current for the whole call, regulators read in
GRACE and LIVE and after the end, phases taken from the root Pi's log.

    .venv/bin/python -I call_test.py --devid 8AC3C6774FB34B27 --out DIR --pi venkiyer@HOST --stop STOPFILE

SAFETY: this places a real phone call to the wearable's configured numbers. Point them at a test
number first (tools/sn_contacts.py on the Pi) and have someone answer.
"""
import argparse, json, os, re, subprocess, sys, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ppk_reg_bench import open_ppk, Reader
from noisetest import jlink_ordered

DCDCEN0, DCDCEN = 0x40000580, 0x40000578
P1_CNF14 = 0x50000A38
PRESS, RELEASE = 0x30004, 0x2000C

def regs(devid, extra=()):
    w = [x for _, x in jlink_ordered(["mem32 0x10000060 0x2", "mem32 0x%08X 0x1" % DCDCEN0,
                                       "mem32 0x%08X 0x1" % DCDCEN] + list(extra))]
    if ((w[1] << 32) | w[0]) != devid:
        raise SystemExit("WRONG TARGET")
    return time.time(), (w[2], w[3])

def pi_log(pi, since, alias):
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", "-o", "HostKeyAlias=" + alias, pi,
           "journalctl -u safenet-voice -u safenet-sip --since '%s' --no-pager -o short-unix | grep -i -E 'call |phone:|live:'" % since]
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=20).stdout
    except subprocess.TimeoutExpired:
        return ""

ap = argparse.ArgumentParser()
ap.add_argument("--devid", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--pi", required=True)
ap.add_argument("--alias", default="35.3.248.244")
ap.add_argument("--wid", default="92")
ap.add_argument("--max", type=float, default=240)
ap.add_argument("--stop", required=True)
a = ap.parse_args()
devid = int(a.devid, 16)
os.makedirs(a.out, exist_ok=True)
logf = open(os.path.join(a.out, "current_1s.log"), "a", buffering=1)
runlog = open(os.path.join(a.out, "run.log"), "a", buffering=1)
def say(m):
    line = "%s %s" % (time.strftime('%H:%M:%S'), m); print(line, flush=True); runlog.write(line + "\n")

p, _ = open_ppk(4200, setmode=False)
rd = Reader(p, logf); rd.start()
marks = {}
try:
    since = time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(time.time() - 5))
    t_regs, r0 = regs(devid); marks["regs_before"] = (t_regs, r0); say("before: REG0/REG1 DCDCEN %s" % (r0,))
    if r0 != (1, 1):
        raise SystemExit("not idle on DC/DC before the test (a call in progress?): aborting")
    time.sleep(5)
    with rd.lock:
        rd.rec = []
    t0 = time.time(); marks["t0"] = t0
    jlink_ordered(["mem32 0x10000060 0x2", "w4 0x%08X 0x%X" % (P1_CNF14, PRESS), "sleep 300",
                   "w4 0x%08X 0x%X" % (P1_CNF14, RELEASE)])
    marks["red"] = time.time(); say("SOS pressed (red) over SWD")
    time.sleep(2); t, r = regs(devid); marks["regs_grace"] = (t, r); say("+%.1f s REG0/REG1 %s" % (t - t0, r))
    live_read = False; ended = None; events = []
    while time.time() - t0 < a.max:
        time.sleep(3)
        out = pi_log(a.pi, since, a.alias)
        events = [l for l in out.splitlines() if ("wearable " + a.wid) in l or "phone:" in l or "live:" in l]
        if not live_read and any("call LIVE" in l for l in events):
            time.sleep(4); t, r = regs(devid); marks["regs_live"] = (t, r); live_read = True
            say("+%.1f s (LIVE) REG0/REG1 %s" % (t - t0, r))
        if any("call ENDED" in l for l in events):
            ended = time.time(); say("+%.1f s call ENDED on the Pi" % (ended - t0)); break
    time.sleep(6)
    t, r = regs(devid); marks["regs_after"] = (t, r); say("+%.1f s after: REG0/REG1 %s" % (t - t0, r))
    time.sleep(5)
    with rd.lock:
        chunks, rd.rec = rd.rec, None
    t_end = time.time()
    s = np.concatenate(chunks).astype(np.float32) if chunks else np.zeros(0, np.float32)
    np.save(os.path.join(a.out, "call_raw_uA.npy"), s)
    fs = len(s) / (t_end - t0)
    open(os.path.join(a.out, "pi_events.log"), "w").write("\n".join(events) + "\n")
    # phases from the Pi's unix timestamps
    ev = []
    for l in events:
        m = re.match(r"^(\d+\.\d+)\s", l)
        if m:
            ev.append((float(m.group(1)), l))
    def tpi(key):
        for t, l in ev:
            if key in l:
                return t
    bounds = dict(grace=tpi("call GRACE"), live=tpi("call LIVE"), ended=tpi("call ENDED"))
    sa = s.astype(np.float64) / 1000.0
    def seg(a_t, b_t):
        if a_t is None or b_t is None or b_t <= a_t:
            return None
        i, j = int((a_t - t0) * fs), int((b_t - t0) * fs)
        x = sa[max(i, 0):min(j, len(sa))]
        return dict(s=round(b_t - a_t, 1), mean_mA=float(x.mean()), peak_mA=float(x.max()), charge_mC=float(x.sum() / fs)) if len(x) else None
    phases = dict(
        pre_idle=seg(t0 - 0.0, marks["red"] - 0.05) if False else None,
        sos_to_live=seg(marks["red"], bounds["live"]),
        live=seg(bounds["live"], bounds["ended"]),
        after_end_10s=seg(bounds["ended"], bounds["ended"] + 10 if bounds["ended"] else None),
        whole=seg(t0, t_end))
    # SWD sessions power the debug port (~1.5 mA) for ~1 s each: listed so they can be discounted
    res = dict(fs=fs, marks={k: v for k, v in marks.items()}, pi_bounds=bounds, phases=phases)
    json.dump(res, open(os.path.join(a.out, "results.json"), "w"), indent=1, default=str)
    for k, v in phases.items():
        if v:
            say("%-14s %6.1f s  mean %7.2f mA  peak %6.0f mA  %8.0f mC" % (k, v["s"], v["mean_mA"], v["peak_mA"], v["charge_mC"]))
finally:
    say("holding output ON until %s exists" % a.stop)
    while not os.path.exists(a.stop) and rd.err is None:
        time.sleep(0.5)
    rd.stop_evt.set(); rd.join(10); p.ser.close(); say("done")
