#!/usr/bin/env python3
"""Live scrolling pressure graph for the LPS22HB/LPS33 sample.

Reads lines like
    Pressure:97676.0 Pa
from the board's serial port and draws the last N seconds in the terminal:
raw samples (·), 2 s moving average (█), change from the starting baseline
and the height change it implies.

Standard library only. Usage:
    python3 tools/baro_view.py                 # DK found via /dev/serial/by-id
    python3 tools/baro_view.py -w 60           # 60 s window
    python3 tools/baro_view.py -p /dev/ttyACM3
"""

import argparse
import collections
import glob
import os
import re
import shutil
import sys
import termios
import threading
import time

LINE_RE = re.compile(r"Pressure:\s*(?P<pa>-?\d+(?:\.\d+)?)\s*Pa")

RATE_HZ = 10           # firmware sample rate (k_sleep 100 ms)
SMOOTH_N = 20          # moving average length: 2 s at 10 Hz
BASELINE_N = 50        # samples averaged for the baseline: 5 s
MIN_SPAN_PA = 20.0     # never zoom in tighter than this, or noise looks like motion
PA_PER_M = 11.4        # dp/dh near the ground at ~260 m altitude

# ANSI escape codes
ALT_SCREEN_ON, ALT_SCREEN_OFF = "\033[?1049h", "\033[?1049l"
HIDE_CURSOR, SHOW_CURSOR = "\033[?25l", "\033[?25h"
HOME_AND_CLEAR = "\033[H\033[2J"
RESET, DIM, BOLD = "\033[0m", "\033[2m", "\033[1m"
CYAN, YELLOW = "\033[36m", "\033[33m"


def open_serial(path, baud=termios.B115200):
    """Open a tty in raw mode (same as rssi_view.py)."""
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = attrs[5] = baud
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return os.fdopen(fd, "rb", buffering=0)


class State:
    def __init__(self, window_len):
        self.lock = threading.Lock()
        self.raw = collections.deque(maxlen=window_len)
        self.smooth = collections.deque(maxlen=window_len)
        self.recent = collections.deque(maxlen=SMOOTH_N)  # feeds the moving average
        self.first = []                                     # feeds the baseline
        self.baseline = None
        self.count = 0
        self.start = time.monotonic()

    def add(self, pa):
        with self.lock:
            self.count += 1
            self.recent.append(pa)
            self.raw.append(pa)
            self.smooth.append(sum(self.recent) / len(self.recent))
            if self.baseline is None:
                self.first.append(pa)
                if len(self.first) == BASELINE_N:
                    self.baseline = sum(self.first) / BASELINE_N


def reader(port, state):
    buf = b""
    while True:
        chunk = port.read(4096)
        if not chunk:
            continue
        buf += chunk
        *lines, buf = buf.split(b"\n")
        for raw in lines:
            m = LINE_RE.search(raw.decode("ascii", errors="replace"))
            if m:
                state.add(float(m["pa"]))


def draw(state, args):
    with state.lock:
        raw = list(state.raw)
        smooth = list(state.smooth)
        baseline = state.baseline
        count = state.count
        warmup = len(state.first)
    elapsed = max(time.monotonic() - state.start, 1e-6)

    size = shutil.get_terminal_size()
    label_w = 10
    cols = max(size.columns - label_w - 1, 10)
    rows = max(size.lines - 5, 5)

    out = [HOME_AND_CLEAR]
    header = f"{BOLD}Barometer{RESET}  {args.port}  {count / elapsed:.1f} Hz"
    if not raw:
        out.append(header + f"\n\n{DIM}waiting for 'Pressure:' lines…{RESET}")
        sys.stdout.write("".join(out))
        sys.stdout.flush()
        return

    if baseline is None:
        status = f"{DIM}baseline: {warmup}/{BASELINE_N} samples — keep still{RESET}"
    else:
        delta = smooth[-1] - baseline
        dh_cm = -delta / PA_PER_M * 100
        status = (f"Δ {YELLOW}{delta:+6.1f} Pa{RESET}   "
                  f"height {YELLOW}{dh_cm:+5.0f} cm{RESET}   "
                  f"{DIM}baseline {baseline:.1f} Pa{RESET}")
    out.append(f"{header}\nraw {raw[-1]:9.1f} Pa   avg {CYAN}{smooth[-1]:9.1f} Pa{RESET}   {status}\n\n")

    # Only the most recent samples that fit on screen, one column each.
    raw, smooth = raw[-cols:], smooth[-cols:]

    lo, hi = min(raw + smooth), max(raw + smooth)
    if hi - lo < MIN_SPAN_PA:
        mid = (hi + lo) / 2
        lo, hi = mid - MIN_SPAN_PA / 2, mid + MIN_SPAN_PA / 2

    def to_row(v):
        return round((hi - v) / (hi - lo) * (rows - 1))  # high pressure at the top

    grid = [[" "] * len(raw) for _ in range(rows)]
    for x, v in enumerate(raw):
        grid[to_row(v)][x] = f"{DIM}·{RESET}"
    for x, v in enumerate(smooth):  # drawn second so it sits on top
        grid[to_row(v)][x] = f"{CYAN}█{RESET}"

    label_rows = {0: hi, rows // 2: (hi + lo) / 2, rows - 1: lo}
    if baseline is not None and lo <= baseline <= hi:
        label_rows.setdefault(to_row(baseline), baseline)
    for r in range(rows):
        label = f"{label_rows[r]:9.1f}" if r in label_rows else " " * 9
        out.append(f"{DIM}{label}│{RESET}{''.join(grid[r])}\n")
    span_s = len(raw) / RATE_HZ
    out.append(f"{DIM}{' ' * label_w}└ last {span_s:.0f} s   (Ctrl-C to quit){RESET}")

    sys.stdout.write("".join(out))
    sys.stdout.flush()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    dk_ports = sorted(glob.glob("/dev/serial/by-id/usb-SEGGER_J-Link_*-if02"))
    ap.add_argument("-p", "--port", default=dk_ports[0] if dk_ports else "/dev/ttyACM1")
    ap.add_argument("-w", "--window", type=float, default=30.0,
                    help="seconds of history kept (default 30)")
    ap.add_argument("-r", "--refresh", type=float, default=0.15,
                    help="seconds between redraws (default 0.15)")
    args = ap.parse_args()

    try:
        port = open_serial(args.port)
    except OSError as e:
        sys.exit(f"cannot open {args.port}: {e}")

    state = State(window_len=int(args.window * RATE_HZ))
    threading.Thread(target=reader, args=(port, state), daemon=True).start()

    sys.stdout.write(ALT_SCREEN_ON + HIDE_CURSOR)
    try:
        while True:
            draw(state, args)
            time.sleep(args.refresh)
    except KeyboardInterrupt:
        pass
    finally:
        sys.stdout.write(SHOW_CURSOR + ALT_SCREEN_OFF)
        sys.stdout.flush()


if __name__ == "__main__":
    main()
