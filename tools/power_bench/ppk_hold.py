#!/usr/bin/env python3
"""Keep the PPK2 output on (source mode) and log 1 s mean/max current until STOPFILE exists.

    .venv/bin/python -I ppk_hold.py --mv 4200 --log hold.log --stop hold.stop [--setmode]

The PPK2 turns its DUT output off a few seconds after the serial port closes, so this process
must stay running for as long as the board needs power.  --setmode sends source mode + voltage,
which cuts the output first (use it on a cold start, not to take over from another holder).
"""
import argparse, os, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ppk_reg_bench import open_ppk, Reader

ap = argparse.ArgumentParser()
ap.add_argument("--mv", type=int, default=4200)
ap.add_argument("--log", required=True)
ap.add_argument("--stop", required=True)
ap.add_argument("--setmode", action="store_true")
a = ap.parse_args()
logf = open(a.log, "a", buffering=1)
p, _ = open_ppk(a.mv, a.setmode)
rd = Reader(p, logf); rd.start()
logf.write("hold start %s, %d mV\n" % (time.strftime('%H:%M:%S'), a.mv))
while not os.path.exists(a.stop) and rd.err is None:
    time.sleep(0.5)
if rd.err is not None:
    logf.write("reader failed: %r\n" % (rd.err,))
rd.stop_evt.set(); rd.join(10); p.ser.close()
logf.write("hold ended %s\n" % time.strftime('%H:%M:%S'))
