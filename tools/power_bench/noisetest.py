#!/usr/bin/env python3
"""Read / clear the firmware's sn_noisetest block (CONFIG_SN_NOISETEST, safenet-wearable src/sn_noisetest.h)
over the DK J-Link.  Standard library only.

    python3 -I noisetest.py --addr 0x200004F8 clear
    python3 -I noisetest.py --addr 0x200004F8 read        # prints per-channel stats in physical units
    python3 -I noisetest.py --addr 0x200004F8 window 30   # clear, wait 30 s, read

Address: `arm-zephyr-eabi-nm build/<dir>/app/zephyr/zephyr.elf | grep ' sn_noisetest$'`.
"""
import argparse, math, os, re, struct, subprocess, sys, tempfile, time

MAGIC = 0x5453534E
CH = ["ax", "ay", "az", "press", "temp"]
# raw LSB -> unit, unit name
SCALE = {"ax": (0.488, "mg"), "ay": (0.488, "mg"), "az": (0.488, "mg"),
         "press": (100.0 / 4096, "Pa"), "temp": (0.01, "degC")}

def jlink_ordered(cmds, usb=os.environ.get("JLINK_USB", "001050245007"), tries=4):
    """Run one J-Link session; returns [(addr, word), ...] for every word read, in order."""
    for _ in range(tries):
        with tempfile.NamedTemporaryFile("w", suffix=".jlink", delete=False) as f:
            f.write("\n".join(["connect"] + cmds + ["exit"]) + "\n"); path = f.name
        try:
            out = subprocess.run(["JLinkExe", "-USB", usb, "-device", "nRF52840_xxAA", "-if", "SWD", "-speed", "100",
                                  "-autoconnect", "1", "-NoGui", "1", "-CommandFile", path],
                                 capture_output=True, text=True, timeout=60).stdout
        except subprocess.TimeoutExpired:
            continue
        finally:
            os.unlink(path)
        reads = []
        for line in out.splitlines():
            m = re.match(r"^(?:J-Link>)?\s*([0-9A-Fa-f]{8}) = ((?:[0-9A-Fa-f]{8}\s*)+)$", line)
            if m:
                a = int(m.group(1), 16)
                reads += [(a + 4 * i, int(w, 16)) for i, w in enumerate(m.group(2).split())]
        if reads:
            return reads
    raise SystemExit("J-Link: no reads")

def jlink(cmds, **kw):
    """Last value per word address (for simple reads)."""
    return dict(jlink_ordered(cmds, **kw))

def split(reads, *counts):
    """Cut the ordered word list into the requested per-command word counts."""
    out, i = [], 0
    for n in counts:
        out.append([w for _, w in reads[i:i + n]]); i += n
    if i != len(reads):
        raise SystemExit("J-Link: expected %d words, got %d" % (i, len(reads)))
    return out

def parse_block(words):
    raw = b"".join(struct.pack("<I", w) for w in words)
    magic, req, ack, seq = struct.unpack_from("<4I", raw, 0)
    chs = []
    for i in range(len(CH)):
        s, ss, ds, ref, last, mn, mx, n, _ = struct.unpack_from("<qQQiiiiII", raw, 16 + 48 * i)
        chs.append(dict(sum=s, sumsq=ss, dsumsq=ds, ref=ref, last=last, min=mn, max=mx, n=n))
    return dict(magic=magic, req=req, ack=ack, seq=seq), chs

def read_block(addr, devid=None):
    """Read the block twice in one session; accept only identical copies with an even seq (no update in between)."""
    for _ in range(5):
        r = jlink_ordered((["mem32 0x10000060 0x2"] if devid else []) + ["mem32 0x%08X 0x40" % addr] * 2)
        parts = split(r, *(([2] if devid else []) + [64, 64]))
        if devid is not None and ((parts[0][1] << 32) | parts[0][0]) != devid:
            raise SystemExit("WRONG TARGET")
        b1, b2 = parts[-2], parts[-1]
        hdr, chs = parse_block(b1)
        if hdr["magic"] != MAGIC:
            raise SystemExit("bad magic %08X at 0x%08X: wrong address or firmware without CONFIG_SN_NOISETEST" % (hdr["magic"], addr))
        if b1 == b2 and hdr["seq"] % 2 == 0:
            return hdr, chs
        time.sleep(0.1)
    raise SystemExit("could not get an untorn read")

def clear(addr, timeout=5.0):
    w = jlink(["mem32 0x%08X 2" % (addr + 4)])
    req = (w[addr + 4] + 1) & 0xFFFFFFFF
    jlink(["w4 0x%08X 0x%X" % (addr + 4, req), "mem32 0x%08X 0x1" % (addr + 4)])
    t = time.time()
    while time.time() - t < timeout:
        if jlink(["mem32 0x%08X 0x1" % (addr + 8)])[addr + 8] == req:
            return time.time()
        time.sleep(0.3)
    raise SystemExit("firmware did not ack the clear (acquisition thread not running?)")

def stats(chs):
    out = {}
    for name, c in zip(CH, chs):
        k, unit = SCALE[name]; n = c["n"]
        if n < 2:
            out[name] = dict(n=n); continue
        m = c["sum"] / n
        var = max(c["sumsq"] / n - m * m, 0.0)
        out[name] = dict(n=n, unit=unit, mean=(c["ref"] + m) * k, std=math.sqrt(var) * k,
                         noise=math.sqrt(c["dsumsq"] / (2 * (n - 1))) * k,
                         p2p=(c["max"] - c["min"]) * k)
    return out

def show(st):
    for name, s in st.items():
        if "mean" not in s:
            print("%-6s n=%d" % (name, s["n"])); continue
        print("%-6s n=%-6d mean %12.4f %-4s  std %8.4f  noise(diff) %8.4f  p-p %8.4f" % (
            name, s["n"], s["mean"], s["unit"], s["std"], s["noise"], s["p2p"]))

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", type=lambda x: int(x, 0), required=True)
    ap.add_argument("cmd", choices=["clear", "read", "window"])
    ap.add_argument("seconds", nargs="?", type=float, default=30)
    a = ap.parse_args()
    if a.cmd == "clear":
        clear(a.addr); print("cleared")
    elif a.cmd == "read":
        hdr, chs = read_block(a.addr); print(hdr); show(stats(chs))
    else:
        t0 = clear(a.addr); time.sleep(max(0, a.seconds - (time.time() - t0)))
        hdr, chs = read_block(a.addr); print(hdr, "window %.1f s" % (time.time() - t0)); show(stats(chs))
