#!/usr/bin/env python3
"""Profile the nRF52840 regulator configs (REG0 DCDCEN0 0x40000580, REG1 DCDCEN 0x40000578)
at run time over SWD, measuring VBAT current with a Nordic PPK2 in source mode.

Needs: `pip install ppk2-api numpy` (run with that interpreter), the PPK2 VOUT on J2 VBAT,
the DK J-Link on the SOICbite, the wearable's USB-C OUT, and --devid of the board on the clip
(the script refuses any other DEVICEID).

PPK2 quirks this handles (2026-12-03):
- its DUT output turns OFF a few seconds after the serial port closes, so one reader thread
  keeps the port open and streaming for the whole run, and after it (--hold-after) until STOP;
- SET_POWER_MODE turns the output off, so it is never sent (assumes source mode is already set,
  use --setmode on a cold start);
- commands sent while streaming are lost unless the stream is drained (quiet()).

Arms: every config once per round, rounds alternate forward/backward order.  Each arm: one SWD
session (DEVICEID guard, read the previous config back, write, read back, hold SENSE_PWR low so
the touch IC can't fire prompts), --settle s, then --window s recorded.  Raw samples per arm go
to OUT/arms/*.npy (float32 uA), the summary to OUT/summary.csv and OUT/meta.json.
"""
import argparse, csv, json, os, re, subprocess, sys, threading, time
import numpy as np
from ppk2_api.ppk2_api import PPK2_API

PORT = os.environ.get('PPK2_PORT', '/dev/serial/by-id/usb-Nordic_Semiconductor_PPK2_C7F64806958F-if01')  # the bench's PPK2; override with PPK2_PORT
DEVID = 0x10000060
DCDCEN0, DCDCEN = 0x40000580, 0x40000578      # REG0, REG1
P0_OUT, P0_OUTSET, P0_OUTCLR = 0x50000504, 0x50000508, 0x5000050C
SENSE = 1 << 0                                 # P0.00 SENSE_PWR (touch IC supply)
CONFIGS = [(0, 0), (0, 1), (1, 0), (1, 1)]     # (REG0, REG1) 0 = LDO, 1 = DC/DC
NAME = {0: "LDO", 1: "DCDC"}

def cname(c):
    return "REG0_%s+REG1_%s" % (NAME[c[0]], NAME[c[1]])

# ---------------------------------------------------------------- PPK2
class Reader(threading.Thread):
    """Owns the PPK2 port: streams continuously, records chunks while self.rec is a list,
    and logs 1 s means to a file."""
    def __init__(self, p, logf):
        super().__init__(daemon=True)
        self.p, self.logf = p, logf
        self.rec = None
        self.stop_evt = threading.Event()
        self.lock = threading.Lock()
        self.err = None

    def run(self):
        try:
            p = self.p; acc = []; nxt = time.time() + 1
            p.start_measuring()
            while not self.stop_evt.is_set():
                b = p.get_data()
                if b:
                    s = np.asarray(p.get_samples(b)[0], dtype=np.float32)
                    acc.append(s)
                    with self.lock:
                        if self.rec is not None:
                            self.rec.append(s)
                if time.time() >= nxt:
                    a = np.concatenate(acc) if acc else np.zeros(0, np.float32)
                    if len(a):
                        self.logf.write("%s mean %8.3f mA  max %6.1f  n=%d\n" % (
                            time.strftime('%H:%M:%S'), a.mean() / 1000, a.max() / 1000, len(a)))
                    acc = []; nxt += 1
                time.sleep(0.01)
            quiet(p)
        except Exception as e:   # surfaced by the main thread
            self.err = e

    def record(self, seconds):
        with self.lock:
            self.rec = []
        t0 = time.time()
        while time.time() - t0 < seconds:
            if self.err: raise self.err
            time.sleep(0.2)
        with self.lock:
            chunks, self.rec = self.rec, None
        return np.concatenate(chunks) if chunks else np.zeros(0, np.float32), time.time() - t0

def quiet(p):
    """Send stop while draining, until no byte arrives for 0.5 s."""
    p.ser.timeout = 0.05
    for _ in range(10):
        p.stop_measuring()
        t = time.time(); last = time.time()
        while time.time() - t < 3:
            if p.ser.read(65536): last = time.time()
            elif time.time() - last > 0.5:
                p.ser.timeout = 1; return
    raise RuntimeError("PPK2 keeps streaming")

def open_ppk(mv, setmode):
    p = PPK2_API(PORT, timeout=1, write_timeout=1, exclusive=True)
    quiet(p)
    p._write_serial((0x19,)); time.sleep(0.5)                  # GET_META_DATA
    meta = p.ser.read(p.ser.in_waiting).decode('ascii', 'replace')
    if 'END' not in meta:
        raise RuntimeError("no PPK2 metadata: %r" % meta[:80])
    p._parse_metadata(meta)
    if setmode:
        p.use_source_meter(); p.set_source_voltage(mv); time.sleep(0.2)
    else:
        p.mode = 'SOURCE_MODE'; p.current_vdd = mv
    p.toggle_DUT_power("ON"); time.sleep(0.3)
    return p, meta

# ---------------------------------------------------------------- SWD
def jlink(cmds, out_dir):
    f = os.path.join(out_dir, "session.jlink")
    with open(f, "w") as fh:
        fh.write("\n".join(["connect"] + cmds + ["exit"]) + "\n")
    out = subprocess.run(["JLinkExe", "-device", "NRF52840_XXAA", "-if", "SWD", "-speed", "100",
                          "-autoconnect", "1", "-NoGui", "1", "-CommandFile", f],
                         capture_output=True, text=True, timeout=60).stdout
    mem = []
    for line in out.splitlines():
        m = re.match(r"^(?:J-Link>)?\s*([0-9A-Fa-f]{8}) = ((?:[0-9A-Fa-f]{8}\s*)+)$", line)
        if m:
            mem.append((int(m.group(1), 16), [int(w, 16) for w in m.group(2).split()]))
    return mem

def session(want, devid, out_dir, restore_sense=False, keep_sense=False, tries=4):
    """Returns the (REG0, REG1) config read BEFORE the write, after checking the write stuck.
    keep_sense: leave SENSE_PWR (touch IC supply) to the firmware."""
    cmds = ["mem32 0x%08X 2" % DEVID, "mem32 0x%08X 1" % DCDCEN0, "mem32 0x%08X 1" % DCDCEN,
            "w4 0x%08X %d" % (DCDCEN0, want[0]), "w4 0x%08X %d" % (DCDCEN, want[1]),
            "mem32 0x%08X 1" % DCDCEN0, "mem32 0x%08X 1" % DCDCEN]
    if not keep_sense:
        cmds.append("w4 0x%08X %d" % ((P0_OUTSET if restore_sense else P0_OUTCLR), SENSE))
    cmds.append("mem32 0x%08X 1" % P0_OUT)
    last = None
    for _ in range(tries):
        try:
            mem = jlink(cmds, out_dir)
        except subprocess.TimeoutExpired:
            last = "timeout"; continue
        if len(mem) != 6:
            last = "parsed %d of 6 reads" % len(mem); continue
        dev = mem[0][1]
        if (dev[1] << 32 | dev[0]) != devid:
            raise SystemExit("WRONG TARGET: DEVICEID %08X%08X (expected %016X)" % (dev[1], dev[0], devid))
        before = (mem[1][1][0], mem[2][1][0])
        after = (mem[3][1][0], mem[4][1][0])
        if after != tuple(want):
            last = "wrote %s read back %s" % (want, after); continue
        sense_hi = bool(mem[5][1][0] & SENSE)
        if not keep_sense and sense_hi != restore_sense:
            last = "SENSE_PWR is %s" % ("high" if sense_hi else "low"); continue
        return before
    raise SystemExit("SWD session failed: %s" % last)

# ---------------------------------------------------------------- stats
def stats(s_ua, fs):
    s = s_ua.astype(np.float64) / 1000.0                       # mA
    n = len(s)
    # prompt mask: 200 ms moving mean > 4 mA (a voice prompt is ~13 mA for ~1.5 s; radio
    # events are < 1 ms and the fall detector's compute ~16 ms), dilated by +-2 s
    k = max(1, int(0.2 * fs))
    mov = np.convolve(s, np.ones(k) / k, mode='same')
    bad = mov > 4.0
    mask = np.zeros(n, bool)
    if bad.any():
        d = int(2 * fs)
        cs = np.concatenate([[0], np.cumsum(bad)])            # dilate: any bad within +-d
        lo = np.clip(np.arange(n) - d, 0, n); hi = np.clip(np.arange(n) + d + 1, 0, n)
        mask = (cs[hi] - cs[lo]) > 0
    keep = s[~mask]
    blk = int(5 * fs)
    blocks = [s[i:i + blk].mean() for i in range(0, n - blk + 1, blk)]
    return dict(n=n, rate=fs, mean=s.mean(), clean_mean=keep.mean() if len(keep) else float('nan'),
                masked_frac=mask.mean(), median=float(np.median(s)), p10=float(np.percentile(s, 10)),
                p1=float(np.percentile(s, 1)), max=float(s.max()),
                block5_sd=float(np.std(blocks)) if blocks else float('nan'))

# ---------------------------------------------------------------- main
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--devid", required=True, help="DEVICEID of the board on the clip, e.g. 8AC3C6774FB34B27")
    ap.add_argument("--out", required=True)
    ap.add_argument("--mv", type=int, default=4200)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--settle", type=float, default=15)
    ap.add_argument("--window", type=float, default=45)
    ap.add_argument("--setmode", action="store_true", help="send source mode + voltage (cuts the output first)")
    ap.add_argument("--hold-after", metavar="STOPFILE", help="keep the output on after the run until STOPFILE exists")
    ap.add_argument("--note", default="")
    ap.add_argument("--volts", help="comma list of mV for a VBAT sweep, e.g. 4200,4000,3800; odd rounds run it "
                                    "upwards, so drift cancels. Default: --mv only")
    ap.add_argument("--configs", default="00,01,10,11", help="REG0REG1 digits, 1 = DC/DC (default all four)")
    ap.add_argument("--keep-sense", action="store_true", help="leave the touch IC powered (firmware's choice)")
    ap.add_argument("--no-raw", action="store_true", help="don't save per-arm raw samples")
    a = ap.parse_args()
    configs = [(int(x[0]), int(x[1])) for x in a.configs.split(",")]
    volts = [int(v) for v in a.volts.split(",")] if a.volts else [a.mv]
    devid = int(a.devid, 16)
    os.makedirs(os.path.join(a.out, "arms"), exist_ok=True)
    logf = open(os.path.join(a.out, "current_1s.log"), "a", buffering=1)
    runlog = open(os.path.join(a.out, "run.log"), "a", buffering=1)
    def say(msg):
        line = "%s %s" % (time.strftime('%H:%M:%S'), msg); print(line, flush=True); runlog.write(line + "\n")

    p, meta = open_ppk(a.mv, a.setmode)
    rd = Reader(p, logf); rd.start()
    say("PPK2 open, output ON at %d mV" % a.mv)

    order = []
    for r in range(a.rounds):
        for v in (volts if r % 2 == 0 else volts[::-1]):
            order += [(r, v, c) for c in (configs if r % 2 == 0 else configs[::-1])]
    rows, prev, cur_mv = [], None, a.mv
    fields = ["arm", "round", "mv", "config", "reg0", "reg1", "t_start", "n", "rate", "mean_mA", "clean_mean_mA",
              "masked_frac", "median_mA", "p10_mA", "p1_mA", "max_mA", "block5_sd_mA", "prev_config_ok"]
    try:
        for i, (r, v, c) in enumerate(order):
            if v != cur_mv:
                p.set_source_voltage(v); cur_mv = v
                say("VBAT -> %d mV" % v); time.sleep(3)
            before = session(c, devid, a.out, keep_sense=a.keep_sense)
            ok = prev is None or before == prev        # a reset would have reverted the previous config
            say("arm %d round %d %d mV %s (before %s%s)" % (i, r, v, cname(c), before, "" if ok else " MISMATCH"))
            if rd.err: raise rd.err
            time.sleep(a.settle)
            t_start = time.strftime('%H:%M:%S')
            s, dur = rd.record(a.window)
            fs = len(s) / dur
            if not a.no_raw:
                np.save(os.path.join(a.out, "arms", "arm%02d_%dmV_%s.npy" % (i, v, cname(c))), s)
            st = stats(s, fs)
            if rows: rows[-1]["prev_config_ok"] = ok
            rows.append(dict(arm=i, round=r, mv=v, config=cname(c), reg0=NAME[c[0]], reg1=NAME[c[1]], t_start=t_start,
                             n=st["n"], rate=round(st["rate"]), mean_mA=st["mean"], clean_mean_mA=st["clean_mean"],
                             masked_frac=st["masked_frac"], median_mA=st["median"], p10_mA=st["p10"], p1_mA=st["p1"],
                             max_mA=st["max"], block5_sd_mA=st["block5_sd"], prev_config_ok=""))
            say("   mean %.4f clean %.4f (masked %.1f%%) median %.3f p10 %.3f max %.1f mA, %d S/s" % (
                st["mean"], st["clean_mean"], 100 * st["masked_frac"], st["median"], st["p10"], st["max"], st["rate"]))
            prev = tuple(c)
        if cur_mv != a.mv:
            p.set_source_voltage(a.mv); cur_mv = a.mv; say("VBAT -> %d mV" % a.mv)
        before = session((0, 0), devid, a.out, restore_sense=True, keep_sense=a.keep_sense)
        if rows: rows[-1]["prev_config_ok"] = (before == prev)
        say("restored REG0 LDO, REG1 LDO, SENSE_PWR high (before %s)" % (before,))
    finally:
        with open(os.path.join(a.out, "summary.csv"), "w", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=fields); w.writeheader()
            for row in rows:
                w.writerow({k: (("%.5f" % v) if isinstance(v, float) else v) for k, v in row.items()})
        per = {}
        for row in rows:
            if row["prev_config_ok"] is not False:
                key = row["config"] if len(volts) == 1 else "%d mV %s" % (row["mv"], row["config"])
                per.setdefault(key, []).append(row["clean_mean_mA"])
        summary = {k: dict(mean=float(np.mean(v)), sd=float(np.std(v, ddof=1)) if len(v) > 1 else None, n=len(v))
                   for k, v in per.items()}
        json.dump(dict(devid="%016X" % devid, mv=a.mv, volts=volts, configs=[cname(c) for c in configs],
                       keep_sense=a.keep_sense, rounds=a.rounds, settle_s=a.settle, window_s=a.window,
                       note=a.note, started=rows[0]["t_start"] if rows else None, date=time.strftime('%Y-%m-%d'),
                       ppk2_metadata=meta, per_config_clean_mean_mA=summary),
                  open(os.path.join(a.out, "meta.json"), "w"), indent=2)
        for k, v in summary.items():
            say("%-22s %.4f mA (sd %s, n=%d)" % (k, v["mean"], "%.4f" % v["sd"] if v["sd"] is not None else "-", v["n"]))
        if a.hold_after and rd.err is None:
            say("holding output ON until %s exists" % a.hold_after)
            while not os.path.exists(a.hold_after) and rd.err is None:
                time.sleep(0.5)
        if rd.err is not None:
            say("PPK2 reader failed: %r (output is OFF once the port closes)" % (rd.err,))
        rd.stop_evt.set(); rd.join(10)
        p.ser.close()
        say("done")

if __name__ == "__main__":
    main()
