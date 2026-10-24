#!/usr/bin/env python3
"""Live view of the AT42QT1010 touch sensor (touch_test firmware).

Reads lines like
    EV t=12345 ev=RELEASE held=830 recal=0                (sn_touch events)
    S t=12345 out=1 touched=1 edges=4 glitches=0          (20 Hz samples)
from the board's USB console and shows the current state, a scrolling
trace of OUT, and the recent touches with how long each one lasted.

The QT1010 measures the capacitance internally and only reports
touched / not touched, so OUT is all the firmware can see.

Standard library only. Usage:
    python3 tools/touch_view.py                  # first Zephyr CDC port
    python3 tools/touch_view.py -w 60            # 60 s trace
    python3 tools/touch_view.py -p /dev/ttyACM0  # e.g. the 5340 DK's J-Link port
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

EV_RE = re.compile(r"EV t=(?P<ms>\d+) ev=(?P<ev>PRESS|HOLD|RELEASE) "
                   r"held=(?P<held>\d+) recal=(?P<recal>[01])")
SAMPLE_RE = re.compile(r"S t=(?P<ms>\d+) out=(?P<out>-?\d+) touched=(?P<touched>[01]) "
                       r"edges=(?P<edges>\d+) glitches=(?P<glitches>\d+)")

RATE_HZ = 20            # firmware sample rate (SAMPLE_MS 50)
SHORT_MS = 50           # touches shorter than this are flagged "short"
RECAL_S = 60            # QT1010 max on-duration: it recalibrates after ~60 s
HISTORY = 12            # touches listed under the trace

# ANSI escape codes
ALT_SCREEN_ON, ALT_SCREEN_OFF = "\033[?1049h", "\033[?1049l"
HIDE_CURSOR, SHOW_CURSOR = "\033[?25l", "\033[?25h"
HOME_AND_CLEAR = "\033[H\033[2J"
RESET, DIM, BOLD = "\033[0m", "\033[2m", "\033[1m"
CYAN, YELLOW, RED, GREEN = "\033[36m", "\033[33m", "\033[31m", "\033[32m"


def open_serial(path, baud=termios.B115200):
    """Open a tty in raw mode (same as baro_view.py)."""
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
        self.trace = collections.deque(maxlen=window_len)   # OUT samples
        self.touches = collections.deque(maxlen=HISTORY)    # (start_ms, held_ms, hold, recal)
        self.out = None
        self.touched = None
        self.press_ms = None      # board time of the open PRESS
        self.press_hold = False   # the open press already reached HOLD
        self.board_ms = 0
        self.edges = 0
        self.glitches = 0
        self.n_touches = 0
        self.n_holds = 0
        self.n_recals = 0

    def event(self, ms, ev, held, recal):
        with self.lock:
            if ev == "PRESS":
                self.press_ms, self.press_hold = ms, False
            elif ev == "HOLD":
                self.press_hold = True
                self.n_holds += 1
            else:
                self.touches.appendleft((ms - held, held, self.press_hold, recal))
                self.n_touches += 1
                self.n_recals += recal
                self.press_ms = None

    def sample(self, ms, out, touched, edges, glitches):
        with self.lock:
            self.board_ms = ms
            self.out = out
            self.touched = touched
            self.edges = edges
            self.glitches = glitches
            self.trace.append(touched)


def reader(port, state):
    buf = b""
    while True:
        chunk = port.read(4096)
        if not chunk:
            continue
        buf += chunk
        *lines, buf = buf.split(b"\n")
        for raw in lines:
            line = raw.decode("ascii", errors="replace")
            m = EV_RE.search(line)
            if m:
                state.event(int(m["ms"]), m["ev"], int(m["held"]), m["recal"] == "1")
                continue
            m = SAMPLE_RE.search(line)
            if m:
                state.sample(int(m["ms"]), int(m["out"]), int(m["touched"]),
                             int(m["edges"]), int(m["glitches"]))


def draw(state, args):
    with state.lock:
        trace = list(state.trace)
        touches = list(state.touches)
        out, touched, board_ms = state.out, state.touched, state.board_ms
        edges, glitches = state.edges, state.glitches
        n_touches, n_holds, n_recals = state.n_touches, state.n_holds, state.n_recals
        press_ms, press_hold = state.press_ms, state.press_hold

    size = shutil.get_terminal_size()
    cols = max(size.columns - 8, 10)

    o = [HOME_AND_CLEAR, f"{BOLD}AT42QT1010{RESET}  {args.port}  "
         f"{DIM}board up {board_ms / 1000:.0f} s{RESET}\n\n"]
    if out is None:
        o.append(f"{DIM}waiting for 'S t=…' lines… (is touch_test flashed?){RESET}")
        sys.stdout.write("".join(o))
        sys.stdout.flush()
        return

    if touched:
        held = ""
        if press_ms is not None:
            held_s = (board_ms - press_ms) / 1000
            colour = RED if held_s > RECAL_S * 0.8 else YELLOW
            tag = f"  {BOLD}HOLD{RESET}" if press_hold else ""
            held = (f"   held {colour}{held_s:5.1f} s{RESET}{tag}"
                    f"{DIM} (recalibrates at ~{RECAL_S} s){RESET}")
        o.append(f"  {GREEN}{BOLD}██ TOUCHED ██{RESET}{held}\n\n")
    else:
        o.append(f"  {DIM}── released ──{RESET}\n\n")

    o.append(f"touches {n_touches}   holds {n_holds}   raw edges {edges}   "
             f"glitches {YELLOW if glitches else DIM}{glitches}{RESET}   "
             f"recal releases {RED if n_recals else DIM}{n_recals}{RESET}   "
             f"{DIM}OUT now {out}{RESET}\n\n")

    # Two-row trace of OUT, newest on the right.
    trace = trace[-cols:]
    hi = "".join(f"{CYAN}█{RESET}" if v else " " for v in trace)
    lo = "".join(" " if v else f"{DIM}▁{RESET}" for v in trace)
    o.append(f"{DIM}  OUT=1│{RESET}{hi}\n{DIM}  OUT=0│{RESET}{lo}\n")
    o.append(f"{DIM}       └ last {len(trace) / RATE_HZ:.0f} s{RESET}\n\n")

    o.append(f"{BOLD}recent touches{RESET}  {DIM}(board time, duration){RESET}\n")
    for start_ms, held_ms, hold, recal in touches:
        flag = ""
        if recal:
            flag += f"  {RED}recal (chip timeout, not a real release){RESET}"
        if hold:
            flag += f"  {BOLD}HOLD{RESET}"
        if held_ms < SHORT_MS:
            flag += f"  {YELLOW}short{RESET}"
        o.append(f"  {start_ms / 1000:9.3f} s   {held_ms:7d} ms{flag}\n")
    o.append(f"\n{DIM}Ctrl-C to quit{RESET}")

    sys.stdout.write("".join(o))
    sys.stdout.flush()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ports = sorted(glob.glob("/dev/serial/by-id/usb-Zephyr_Project_*"))
    # nice!nano: Zephyr CDC ACM. On the 5340 DK pass the J-Link port with -p.
    ap.add_argument("-p", "--port", default=ports[0] if ports else "/dev/ttyACM0")
    ap.add_argument("-w", "--window", type=float, default=30.0,
                    help="seconds of trace kept (default 30)")
    ap.add_argument("-r", "--refresh", type=float, default=0.1,
                    help="seconds between redraws (default 0.1)")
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
