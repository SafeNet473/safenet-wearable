#!/usr/bin/env python3
"""Voice prompt at low VBAT: does the wearable survive its SOS prompt as the battery drains?

For each VBAT (PPK2 source, set while on) it simulates an SOS press over SWD (red button pin P1.14
pulled low for 300 ms: the buttons need not be fitted, the pins only have the internal pull-up),
cancels with green (P1.15) after ~1.7 s and once more as a backup, records the current around it,
and checks for a reset with the RTC1 counter (Zephyr's system clock: a reset restarts it).
Stops at the first reset, then returns to --rest mV and keeps holding power until STOPFILE exists.

    .venv/bin/python -I prompt_lowv.py --devid 8AC3C6774FB34B27 --out DIR --volts 3800,3500,3400 --stop STOPFILE

WARNING: an SOS that isn't cancelled within its grace places a real call; this script cancels twice.
"""
import argparse, json, os, subprocess, sys, tempfile, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ppk_reg_bench import open_ppk, Reader
from noisetest import jlink_ordered

RTC1_COUNTER = 0x40011504
P1_CNF14, P1_CNF15, P1_IN = 0x50000A38, 0x50000A3C, 0x50000810
PRESS, RELEASE = 0x30004, 0x2000C          # pull-down / pull-up, keeping SENSE consistent
DCDCEN0, DCDCEN = 0x40000580, 0x40000578

def rtc_and_regs(devid):
    r = jlink_ordered(["mem32 0x10000060 0x2", "mem32 0x%08X 0x1" % RTC1_COUNTER,
                       "mem32 0x%08X 0x1" % DCDCEN0, "mem32 0x%08X 0x1" % DCDCEN])
    w = [x for _, x in r]
    if ((w[1] << 32) | w[0]) != devid:
        raise SystemExit("WRONG TARGET")
    return time.time(), w[2], (w[3], w[4])

def sos_and_cancel(devid):
    def press(cnf):
        return ["w4 0x%08X 0x%X" % (cnf, PRESS), "sleep 300", "w4 0x%08X 0x%X" % (cnf, RELEASE)]
    cmds = ["mem32 0x10000060 0x2"] + press(P1_CNF14) + ["sleep 1000",
            "mem32 0x%08X 0x1" % DCDCEN0, "mem32 0x%08X 0x1" % DCDCEN] + press(P1_CNF15) + \
           ["sleep 1000"] + press(P1_CNF15) + ["sleep 500", "mem32 0x%08X 0x1" % DCDCEN0,
           "mem32 0x%08X 0x1" % DCDCEN, "mem32 0x%08X 0x1" % P1_CNF14, "mem32 0x%08X 0x1" % P1_CNF15]
    w = [x for _, x in jlink_ordered(cmds)]
    if ((w[1] << 32) | w[0]) != devid:
        raise SystemExit("WRONG TARGET")
    return dict(grace_regs=(w[2], w[3]), after_regs=(w[4], w[5]), pins=(w[6], w[7]))

ap = argparse.ArgumentParser()
ap.add_argument("--devid", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--volts", required=True)
ap.add_argument("--rest", type=int, default=4200)
ap.add_argument("--stop", required=True)
a = ap.parse_args()
devid = int(a.devid, 16)
os.makedirs(a.out, exist_ok=True)
logf = open(os.path.join(a.out, "current_1s.log"), "a", buffering=1)
runlog = open(os.path.join(a.out, "run.log"), "a", buffering=1)
def say(m):
    line = "%s %s" % (time.strftime('%H:%M:%S'), m); print(line, flush=True); runlog.write(line + "\n")

p, _ = open_ppk(a.rest, setmode=False)
rd = Reader(p, logf); rd.start()
results = []
try:
    for mv in [int(v) for v in a.volts.split(",")]:
        p.set_source_voltage(mv); say("VBAT %d mV" % mv); time.sleep(6)
        t0, c0, regs0 = rtc_and_regs(devid)
        with rd.lock:
            rd.rec = []
        ts = time.time()
        sos = sos_and_cancel(devid)
        time.sleep(4)
        with rd.lock:
            chunks, rd.rec = rd.rec, None
        s = (np.concatenate(chunks) if chunks else np.zeros(0, np.float32)).astype(np.float64) / 1000.0
        fs = len(s) / max(time.time() - ts, 1e-3)
        t1, c1, regs1 = rtc_and_regs(devid)
        rtc_s = ((c1 - c0) & 0xFFFFFF) / 32768.0
        reset = abs(rtc_s - (t1 - t0)) > 1.0 or regs0 != (1, 1)
        k = max(1, int(0.001 * fs))
        ms = np.convolve(s, np.ones(k) / k, mode='valid') if len(s) > k else s
        k1 = max(1, int(1.0 * fs))
        sec = np.convolve(s, np.ones(k1) / k1, mode='valid') if len(s) > k1 else s
        res = dict(mv=mv, peak_mA=float(s.max()) if len(s) else None, peak_1ms_mA=float(ms.max()) if len(ms) else None,
                   peak_1s_mean_mA=float(sec.max()) if len(sec) else None, mean_mA=float(s.mean()) if len(s) else None,
                   charge_mC=float(s.sum() / fs) if len(s) else None, rtc_s=round(rtc_s, 2), wall_s=round(t1 - t0, 2),
                   reset=bool(reset), grace_regs=sos["grace_regs"], after_regs=sos["after_regs"], regs_before=regs0)
        results.append(res)
        np.save(os.path.join(a.out, "prompt_%dmV.npy" % mv), s.astype(np.float32))
        say("%d mV: peak %.0f mA (1 ms %.0f, 1 s %.1f), mean %.2f mA, %.0f mC; grace regs %s after %s; rtc %.2f s / wall %.2f s %s" % (
            mv, res["peak_mA"], res["peak_1ms_mA"], res["peak_1s_mean_mA"], res["mean_mA"], res["charge_mC"],
            res["grace_regs"], res["after_regs"], rtc_s, t1 - t0, "RESET" if reset else "ok"))
        if reset:
            say("reset detected: stopping the sweep")
            break
finally:
    p.set_source_voltage(a.rest); say("VBAT back to %d mV" % a.rest)
    json.dump(results, open(os.path.join(a.out, "results.json"), "w"), indent=1)
    say("holding output ON until %s exists" % a.stop)
    while not os.path.exists(a.stop) and rd.err is None:
        time.sleep(0.5)
    if rd.err is not None:
        say("PPK2 reader failed: %r" % (rd.err,))
    rd.stop_evt.set(); rd.join(10); p.ser.close(); say("done")
