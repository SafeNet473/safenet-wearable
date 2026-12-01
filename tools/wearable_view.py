#!/usr/bin/env python3
"""Live viewer for the SafeNet wearable console (wearable_voice firmware).

Shows what the board prints in one window: status tiles (battery, alarm,
worn, calibration, sensor errors), live charts (gravity x/y/z, angle from the
arm-hanging calibration, barometer drop and height), every fall candidate with
its checks and verdict, the event-log dump, and a filterable console.

Two ways to feed it:

  Follow a picocom log (default). picocom keeps the port and your keys; this
  only reads the file it writes with -g, so both run at the same time:
      picocom -b 115200 -g ~/safenet/logs/raw/fall_pcb91_2026-11-21_session.log \\
          /dev/serial/by-id/usb-Zephyr_Project_CDC_ACM_serial_backend_22645B0C88839BC1-if00
      python3 tools/wearable_view.py ~/safenet/logs/raw/fall_pcb91_2026-11-21_session.log

  Own the port (-p), when picocom is not running. It writes the same kind of
  log (-g) and the page gets key buttons (s, c, g, i, m; r and f ask first):
      python3 tools/wearable_view.py -p /dev/serial/by-id/usb-Zephyr_Project_CDC_ACM_serial_backend_22645B0C88839BC1-if00 \\
          -g ~/safenet/logs/raw/fall_pcb91_2026-11-21_session.log

Old logs work too: the whole file is replayed, then followed. With no file it
picks the newest logs/raw/*.log. Labels typed on the page, and the "Test
moves" buttons, go to <log>.labels.txt as "hh:mm:ss uptime LABEL" (uptime "-"
when the board isn't sending, e.g. on battery). A CONNECT label is added each
time live lines start again. tools/fall_session.py matches labels to the
event-log dump. --lan serves the page to a phone on the same network.

Standard library only (pyserial for -p). The page opens in an app window
(chromium/chrome --app) when one is installed, else the default browser.
"""

import argparse
import errno
import glob
import json
import math
import os
import queue
import re
import shutil
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
TS_RE = re.compile(r"\[(\d\d):(\d\d):(\d\d)\.(\d{3}),(\d{3})\]\s*")
HDR_RE = re.compile(r"^<(inf|wrn|err|dbg)>\s+(\w+):\s?(.*)$")

NUM = r"(-?\d+(?:\.\d+)?)"
P = {
    "grav": re.compile(r"^GRAV x=(-?\d+) y=(-?\d+) z=(-?\d+) mg"),
    "baro": re.compile(r"^BARO h=(-?\d+) cm drop=(n/a|-?\d+) cm T=" + NUM +
                       r" C n=(\d+) err=(\d+) gap=(\d+) ms"),
    "event": re.compile(r"^EVENT (FALL_DETECTED|ADL) score=" + NUM + r" threshold=" + NUM +
                        r" features=\[" + NUM + " " + NUM + " " + NUM + r"\]"),
    "arm": re.compile(r"^fall check: (-?\d+) deg from arm hanging \(min (\d+)\), (-?\d+) before "
                      r"\(max (\d+)\)(.*)$"),
    "still": re.compile(r"^fall check: std=(\d+) mg \(max (\d+)\), baro drop (?:n/a \(min (\d+) cm\)|"
                        r"(-?\d+) cm \(max (-?\d+|n/a), min (\d+)\)) -> (.*)$"),
    "alarm": re.compile(r"^alarm (\S+) -> (\S+)"),
    "status": re.compile(r"^alarm=(\d+) call="),
    "battery": re.compile(r"^battery:? (\d+) mV, (\d+) %, (\S+)"),
    "hang": re.compile(r"^(?:arm hanging: |calibration: arm hanging = )\[(-?\d+) (-?\d+) (-?\d+)\] mg(.*)$"),
    "ident": re.compile(r"^SafeNet wearable (\d+):"),
    "touch_state": re.compile(r"^touch: (touched|not touched)"),
    "touch_ev": re.compile(r"^touch (\S+) held=(\d+) ms"),
    "imu": re.compile(r"^in=(\d+) out=(\d+) triggers=(\d+) falls=(\d+) adl=(\d+) resets=(\d+) "
                      r"bus_err=(-?\d+) ovr=(-?\d+) drops=(-?\d+)"),
    "checks_cfg": re.compile(r"^fall checks: stillness (\d+) ms \(max (\d+) mg\), barometer (\S+) "
                             r"\(min drop (\d+) cm\)"),
    "thr_cfg": re.compile(r"threshold " + NUM + r"\)"),
    "evlog": re.compile(r"^EVLOG #(\d+) boot=(\d+) t=" + NUM + r"s (\S+) score=" + NUM + r" thr=" + NUM +
                        r" f=\[" + NUM + " " + NUM + " " + NUM + r"\] still_mg=(\S+) drop_cm=(\S+) "
                        r"max_drop_cm=(\S+) trig_ago_ms=(\d+)"),
    "evtilt": re.compile(r"^EVTILT boot=(\d+) t=" + NUM + r"s pre=\[(-?\d+) (-?\d+) (-?\d+)\] "
                         r"post=\[(-?\d+) (-?\d+) (-?\d+)\] deg=(-?\d+)"),
    "evbegin": re.compile(r"^EVLOG begin: (\d+) stored .*this is boot (\d+)"),
}
KEYS_ALLOWED = set("scgimknxfr")


def to_num(s):
    if s in (None, "n/a", "-", ""):
        return None
    try:
        return float(s) if "." in s else int(s)
    except ValueError:
        return None


def angle_deg(a, b):
    na = math.sqrt(sum(v * v for v in a))
    nb = math.sqrt(sum(v * v for v in b))
    if na < 1 or nb < 1:
        return None
    c = max(-1.0, min(1.0, sum(x * y for x, y in zip(a, b)) / (na * nb)))
    return round(math.degrees(math.acos(c)), 1)


class Model:
    """Parses console lines into records and keeps them for new page loads."""

    def __init__(self, log_path):
        self.log_path = log_path
        self.lock = threading.Lock()
        self.records = []
        self.clients = []
        self.boot_off = 0.0
        self.last_raw = None
        self.last_t = 0.0
        self.hang = None
        self.cand = None
        self.wall_off = None  # wall time minus continuous board time, from live lines
        self.live = False
        self.labels_path = None
        self.last_live_wall = None  # when the last live line arrived
        # Alarm state as last seen, so lines lost in a USB reconnect can't leave a
        # stale CANDIDATE on the page: ask_status (the s key, -p only) is sent
        # after a gap in live lines and when CANDIDATE outlasts its ~2 s check.
        self.ask_status = None
        self.alarm = None
        self.alarm_wall = 0.0
        self.asked_wall = 0.0
        self.sync_pending = False  # write CONNECT from the next status reply

    def request_status(self):
        if self.ask_status and time.time() - self.asked_wall > 3.0:
            self.asked_wall = time.time()
            self.ask_status()

    def tick(self):
        """Called about every 0.2 s by the port reader."""
        if self.alarm == "CANDIDATE" and time.time() - self.alarm_wall > 5.0:
            self.request_status()

    def add_label(self, text):
        """Appends "hh:mm:ss uptime TEXT" to the labels file. The uptime is the
        board's, and only when a live line came in the last 2 s; on battery it
        is "-" and tools/fall_session.py lines labels up by wall time."""
        now = time.time()
        wall = time.strftime("%H:%M:%S", time.localtime(now))
        fresh = self.last_live_wall is not None and now - self.last_live_wall < 2.0
        up = self.last_raw if fresh else None
        upstr = "-" if up is None else "%02d:%02d:%06.3f" % (up // 3600, up % 3600 // 60, up % 60)
        if self.labels_path:
            with open(self.labels_path, "a") as f:
                f.write("%s %s %s\n" % (wall, upstr, text))
        self.emit({"type": "label", "t": self.last_t, "wall": now, "text": text, "clock": wall})

    # --- output -------------------------------------------------------------
    def emit(self, rec):
        with self.lock:
            self.records.append(rec)
            if len(self.records) > 300000:
                del self.records[:50000]
            for q in list(self.clients):
                try:
                    q.put_nowait(rec)
                except queue.Full:
                    pass

    def subscribe(self):
        q = queue.Queue(maxsize=100000)
        with self.lock:
            hist = list(self.records)
            self.clients.append(q)
        return hist, q

    def unsubscribe(self, q):
        with self.lock:
            if q in self.clients:
                self.clients.remove(q)

    # --- input --------------------------------------------------------------
    def feed_text(self, text, live):
        """One physical line from the console (may hold several log lines)."""
        self.live = live
        text = ANSI_RE.sub("", text).replace("\r", "").rstrip()
        if not text.strip():
            return
        marks = list(TS_RE.finditer(text))
        if not marks:
            self.line(None, text, live)
            return
        if marks[0].start() > 0:
            head = text[:marks[0].start()].strip()
            if head:
                self.line(None, head, live)
        for i, m in enumerate(marks):
            end = marks[i + 1].start() if i + 1 < len(marks) else len(text)
            raw = (int(m.group(1)) * 3600 + int(m.group(2)) * 60 + int(m.group(3)) +
                   int(m.group(4)) / 1e3 + int(m.group(5)) / 1e6)
            self.line(raw, text[m.end():end].rstrip(), live)

    def line(self, raw, body, live):
        now = time.time()
        if raw is not None:
            if self.last_raw is not None and raw < self.last_raw - 1.0:
                self.boot_off = self.last_t + 5.0
                self.cand = None
                self.emit({"type": "reboot", "t": self.boot_off})
            self.last_raw = raw
            t = self.boot_off + raw
            self.last_t = t
            if live:
                self.wall_off = now - t
                gap = self.last_live_wall is None or now - self.last_live_wall > 5.0
                self.last_live_wall = now
                if gap:
                    # Ties this boot's clock to the wall clock after a replug, from
                    # the reply to a status request: the first lines after a
                    # replug are ones the board buffered while unplugged, so
                    # their uptime is old (2026-11-23: 13 min off).
                    self.sync_pending = self.ask_status is not None
                    self.asked_wall = 0.0
                    self.request_status()
        else:
            t = self.last_t
        lvl, mod, msg = "", "", body
        m = HDR_RE.match(body)
        if m:
            lvl, mod, msg = m.group(1), m.group(2), m.group(3)
        wall = (t + self.wall_off) if self.wall_off is not None else None
        rec = {"type": "line", "t": t, "up": raw, "lvl": lvl, "mod": mod, "msg": msg, "wall": wall}
        self.emit(rec)
        self.parse(t, raw, lvl, msg, wall)

    def parse(self, t, up, lvl, msg, wall):
        base = {"t": t, "up": up, "wall": wall}

        def out(rtype, **kw):
            r = dict(base)
            r["type"] = rtype
            r.update(kw)
            self.emit(r)

        m = P["grav"].match(msg)
        if m:
            g = [int(m.group(i)) for i in (1, 2, 3)]
            out("grav", x=g[0], y=g[1], z=g[2], ang=angle_deg(g, self.hang) if self.hang else None)
            return
        m = P["baro"].match(msg)
        if m:
            out("baro", h=int(m.group(1)), drop=to_num(m.group(2)), T=float(m.group(3)),
                n=int(m.group(4)), err=int(m.group(5)), gap=int(m.group(6)))
            return
        m = P["event"].match(msg)
        if m:
            fall = m.group(1) == "FALL_DETECTED"
            ev = {"fall": fall, "score": float(m.group(2)), "thr": float(m.group(3)),
                  "f": [float(m.group(i)) for i in (4, 5, 6)]}
            if fall:
                self.cand = dict(ev, t=t, up=up, wall=wall)
            out("event", **ev)
            return
        m = P["arm"].match(msg)
        if m:
            info = {"deg": int(m.group(1)), "deg_min": int(m.group(2)), "pre": int(m.group(3)),
                    "pre_max": int(m.group(4)), "uncal": "not calibrated" in m.group(5)}
            if self.cand is not None:
                self.cand.update(info)
            out("arm", **info)
            return
        m = P["still"].match(msg)
        if m:
            drop = to_num(m.group(4))
            info = {"std": int(m.group(1)), "std_max": int(m.group(2)), "drop": drop,
                    "max_drop": to_num(m.group(5)), "drop_min": to_num(m.group(3) or m.group(6)),
                    "verdict": m.group(7).strip()}
            c = self.cand or {"t": t, "up": up, "wall": wall, "score": None, "thr": None, "f": None}
            c.update(info)
            c["type"] = "candidate"
            self.emit(c)
            self.cand = None
            return
        m = P["alarm"].match(msg)
        if m:
            self.alarm, self.alarm_wall = m.group(2), time.time()
            out("alarm", frm=m.group(1), to=m.group(2))
            return
        m = P["status"].match(msg)
        if m:
            names = ["IDLE", "CANDIDATE", "GRACE", "LIVE"]
            n = int(m.group(1))
            to = names[n] if n < len(names) else str(n)
            self.alarm, self.alarm_wall = to, time.time()
            out("alarm", frm="status", to=to)
            if self.sync_pending and self.live and self.labels_path:
                self.sync_pending = False
                self.add_label("CONNECT")
            return
        m = P["battery"].match(msg)
        if m:
            out("battery", mv=int(m.group(1)), pct=int(m.group(2)), state=m.group(3))
            return
        m = P["hang"].match(msg)
        if m:
            v = [int(m.group(i)) for i in (1, 2, 3)]
            cal = "NOT calibrated" not in m.group(4)
            if cal:
                self.hang = v
            out("hang", v=v, cal=cal, fresh=msg.startswith("calibration"))
            return
        if msg.startswith("calibration: not held still"):
            out("note", level="wrn", text="Calibration failed: arm not held still")
            return
        m = P["ident"].match(msg)
        if m:
            out("ident", id=int(m.group(1)))
            return
        m = P["touch_state"].match(msg)
        if m:
            out("worn", worn=m.group(1) == "touched")
            return
        m = P["touch_ev"].match(msg)
        if m:
            ev = m.group(1).upper()
            if ev == "PRESS":
                out("worn", worn=True)
            elif ev == "RELEASE":
                out("worn", worn=False)
            return
        if msg.startswith("not worn for"):
            out("worn", worn=False)
            return
        m = P["imu"].match(msg)
        if m:
            out("imu", falls=int(m.group(4)), adl=int(m.group(5)), resets=int(m.group(6)),
                bus_err=int(m.group(7)), ovr=int(m.group(8)), drops=int(m.group(9)))
            return
        m = P["checks_cfg"].match(msg)
        if m:
            out("cfg", still_mg=int(m.group(2)), drop_min=int(m.group(4)))
            return
        if msg.startswith("fall detector running"):
            m = P["thr_cfg"].search(msg)
            if m:
                out("cfg", thr=float(m.group(1)))
            return
        m = P["evbegin"].match(msg)
        if m:
            out("evbegin", stored=int(m.group(1)), boot=int(m.group(2)))
            return
        m = P["evlog"].match(msg)
        if m:
            out("evlog", idx=int(m.group(1)), boot=int(m.group(2)), et=float(m.group(3)),
                kind=m.group(4), score=float(m.group(5)), thr=float(m.group(6)),
                f=[float(m.group(i)) for i in (7, 8, 9)], still=to_num(m.group(10)),
                drop=to_num(m.group(11)), max_drop=to_num(m.group(12)), ago=int(m.group(13)))
            return
        m = P["evtilt"].match(msg)
        if m:
            out("evtilt", boot=int(m.group(1)), et=float(m.group(2)),
                pre=[int(m.group(i)) for i in (3, 4, 5)],
                post=[int(m.group(i)) for i in (6, 7, 8)], deg=int(m.group(9)))
            return
        if msg.startswith("RED pressed") or msg.startswith("red button"):
            out("button", which="red", text=msg)
            return
        if msg.startswith("GREEN pressed") or msg.startswith("green button"):
            out("button", which="green", text=msg)
            return
        if msg.startswith("FALL confirmed") or msg == "test fall":
            out("note", level="err", text=msg)
            return
        if msg.startswith("cancelled") or msg.startswith("call ") or msg.startswith("going live"):
            out("note", level="wrn", text=msg)
            return
        if lvl == "err":
            out("note", level="err", text=msg)


# --- sources -------------------------------------------------------------------
def follow_file(model, path, stop):
    while not os.path.exists(path) and not stop.is_set():
        model.emit({"type": "status", "text": "waiting for " + path})
        time.sleep(1.0)
    f = open(path, "rb")
    buf = b""
    # Backlog first (not live), then follow.
    data = f.read()
    for ln in data.split(b"\n")[:-1] if data else []:
        model.feed_text(ln.decode("utf-8", "replace"), live=False)
    if data and not data.endswith(b"\n"):
        buf = data.rsplit(b"\n", 1)[-1]
    model.emit({"type": "status", "text": "following " + os.path.basename(path), "ok": True})
    ino = os.fstat(f.fileno()).st_ino
    last_data = time.time()
    while not stop.is_set():
        chunk = f.read()
        if chunk:
            last_data = time.time()
            buf += chunk
            *lines, buf = buf.split(b"\n")
            for ln in lines:
                model.feed_text(ln.decode("utf-8", "replace"), live=True)
            continue
        # A partial line with no newline for a while: show it anyway.
        if buf and time.time() - last_data > 0.5:
            model.feed_text(buf.decode("utf-8", "replace"), live=True)
            buf = b""
        try:
            st = os.stat(path)
            if st.st_ino != ino or st.st_size < f.tell():
                f.close()
                f = open(path, "rb")
                ino = os.fstat(f.fileno()).st_ino
        except FileNotFoundError:
            pass
        time.sleep(0.1)


class PortSource:
    def __init__(self, model, port, log_path):
        import serial  # noqa: only needed for -p
        self.serial_mod = serial
        self.model = model
        self.port = port
        self.log = open(log_path, "ab") if log_path else None
        self.ser = None
        self.lock = threading.Lock()

    def send(self, key):
        with self.lock:
            if self.ser is None:
                return False
            self.ser.write(key.encode())
            return True

    def run(self, stop):
        buf = b""
        while not stop.is_set():
            try:
                with self.lock:
                    self.ser = self.serial_mod.Serial(self.port, 115200, timeout=0.2)
                # The board prints its event log when DTR goes high; after a
                # replug on battery it can miss that, so drop DTR for longer than
                # its 250 ms poll and raise it again.
                self.ser.dtr = False
                time.sleep(0.6)
                self.ser.dtr = True
                self.model.emit({"type": "status", "text": "connected " + os.path.basename(self.port),
                                 "ok": True})
                while not stop.is_set():
                    self.model.tick()
                    chunk = self.ser.read(4096)
                    if not chunk:
                        if buf:
                            self.model.feed_text(buf.decode("utf-8", "replace"), live=True)
                            buf = b""
                        continue
                    if self.log:
                        self.log.write(chunk)
                        self.log.flush()
                    buf += chunk
                    *lines, buf = buf.split(b"\n")
                    for ln in lines:
                        self.model.feed_text(ln.decode("utf-8", "replace"), live=True)
            except (OSError, self.serial_mod.SerialException) as e:
                with self.lock:
                    self.ser = None
                self.model.emit({"type": "status", "text": "port gone (%s), retrying" % e.__class__.__name__})
                time.sleep(1.0)


# --- web -------------------------------------------------------------------------
def make_handler(model, port_src, labels_path, plan=None):
    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def send_body(self, code, ctype, body):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path == "/" or self.path.startswith("/?"):
                self.send_body(200, "text/html; charset=utf-8", PAGE.encode())
            elif self.path == "/info":
                info = {"log": model.log_path, "keys": port_src is not None, "labels": labels_path,
                        "plan": plan}
                self.send_body(200, "application/json", json.dumps(info).encode())
            elif self.path == "/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                hist, q = model.subscribe()
                try:
                    for i in range(0, len(hist), 2000):
                        payload = json.dumps(hist[i:i + 2000])
                        self.wfile.write(("event: batch\ndata: %s\n\n" % payload).encode())
                    self.wfile.write(b"event: ready\ndata: {}\n\n")
                    self.wfile.flush()
                    while True:
                        items = []
                        try:
                            items.append(q.get(timeout=10))
                            while len(items) < 500:
                                items.append(q.get_nowait())
                        except queue.Empty:
                            pass
                        if items:
                            self.wfile.write(("event: batch\ndata: %s\n\n" % json.dumps(items)).encode())
                        else:
                            self.wfile.write(b": ping\n\n")
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    model.unsubscribe(q)
            else:
                self.send_body(404, "text/plain", b"not found")

        def do_POST(self):
            n = int(self.headers.get("Content-Length") or 0)
            try:
                data = json.loads(self.rfile.read(n) or b"{}")
            except ValueError:
                data = {}
            if self.path == "/label":
                text = str(data.get("text", "")).strip().replace("\n", " ")[:200]
                if not text:
                    return self.send_body(400, "text/plain", b"empty")
                model.add_label(text)
                return self.send_body(200, "application/json", b"{}")
            if self.path == "/quit":
                # A newer viewer is taking over the port (take_over_port).
                self.send_body(200, "application/json", b"{}")
                threading.Timer(0.2, os._exit, args=(0,)).start()
                return
            if self.path == "/key":
                k = str(data.get("key", ""))
                if port_src is None or len(k) != 1 or k not in KEYS_ALLOWED:
                    return self.send_body(400, "text/plain", b"no")
                ok = port_src.send(k)
                return self.send_body(200 if ok else 503, "application/json", b"{}")
            self.send_body(404, "text/plain", b"not found")

    return H


def take_over_port(port):
    """Stops an older viewer on this web port, so rerunning the command restarts
    the viewer instead of failing with "Address already in use". Asks it to quit
    (/quit); a viewer too old for that is sent SIGTERM, but only if its command
    line is wearable_view.py."""
    import signal
    import urllib.request
    try:
        urllib.request.urlopen(urllib.request.Request(
            "http://127.0.0.1:%d/quit" % port, data=b"{}", method="POST"), timeout=2).read()
        print("wearable_view: asked the running viewer to quit")
        return
    except Exception:
        pass
    try:
        out = subprocess.run(["ss", "-ltnpH", "sport = :%d" % port], capture_output=True,
                             text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        return
    for pid in set(re.findall(r"pid=(\d+)", out)):
        try:
            cmd = open("/proc/%s/cmdline" % pid, "rb").read().replace(b"\0", b" ").decode()
        except OSError:
            continue
        if "wearable_view.py" in cmd and int(pid) != os.getpid():
            print("wearable_view: stopping the older viewer (pid %s)" % pid)
            os.kill(int(pid), signal.SIGTERM)


def bind_server(addr, handler):
    for attempt in range(25):
        try:
            return ThreadingHTTPServer(addr, handler)
        except OSError as e:
            if e.errno != errno.EADDRINUSE:
                raise
            if attempt == 0:
                take_over_port(addr[1])
            time.sleep(0.2)
    sys.exit("wearable_view: port %d still in use by something else; try --http 8766" % addr[1])


def open_window(url):
    for b in ("chromium", "google-chrome-stable", "google-chrome", "brave", "chromium-browser"):
        exe = shutil.which(b)
        if exe:
            subprocess.Popen([exe, "--app=" + url, "--new-window"], stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, start_new_session=True)
            return
    import webbrowser
    webbrowser.open(url)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("log", nargs="?", help="picocom -g log to follow (default: newest logs/raw/*.log)")
    ap.add_argument("-p", "--port", help="open this serial port instead of following a file")
    ap.add_argument("-g", "--write-log", help="with -p: append the raw console to this file")
    ap.add_argument("--http", type=int, default=8765, help="local web port (default 8765)")
    ap.add_argument("--no-open", action="store_true", help="don't open a window")
    ap.add_argument("--lan", action="store_true",
                    help="also serve on the local network, so a phone can tap the move buttons")
    ap.add_argument("--plan", help="JSON trial plan for this wearer and session: shows the "
                    "next planned trial at the top, labelled with one tap (held-out test)")
    a = ap.parse_args()
    plan = None
    if a.plan:
        with open(a.plan, encoding="utf-8") as f:
            plan = json.load(f)

    port_src = None
    if a.port:
        log_path = a.write_log or os.path.join(REPO, "logs", "raw",
                                               time.strftime("wearable_%Y-%m-%d_%H%M%S.log"))
    else:
        log_path = a.log
        if not log_path:
            logs = sorted(glob.glob(os.path.join(REPO, "logs", "raw", "*.log")), key=os.path.getmtime)
            if not logs:
                sys.exit("no log given and none in logs/raw")
            log_path = logs[-1]
    log_path = os.path.abspath(os.path.expanduser(log_path))
    labels_path = os.path.splitext(log_path)[0] + ".labels.txt"

    model = Model(log_path)
    model.labels_path = labels_path
    stop = threading.Event()
    handler_ref = {}

    # Web port first: taking it over also stops the old viewer, which frees the
    # serial port before we open it.
    srv = bind_server(("0.0.0.0" if a.lan else "127.0.0.1", a.http),
                      lambda *args, **kw: handler_ref["h"](*args, **kw))
    if a.port:
        port_src = PortSource(model, a.port, log_path)
        model.ask_status = lambda: port_src.send("s")
        threading.Thread(target=port_src.run, args=(stop,), daemon=True).start()
    else:
        threading.Thread(target=follow_file, args=(model, log_path, stop), daemon=True).start()

    handler_ref["h"] = make_handler(model, port_src, labels_path, plan)
    srv.daemon_threads = True
    url = "http://127.0.0.1:%d/" % a.http
    print("wearable_view: %s %s" % ("port " + a.port if a.port else "following", log_path))
    print("wearable_view: labels -> %s" % labels_path)
    if a.lan:
        import socket
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.connect(("10.255.255.255", 1))
            print("wearable_view: on a phone, open http://%s:%d/" % (s.getsockname()[0], a.http))
            s.close()
        except OSError:
            pass
    print("wearable_view: open %s  (Ctrl-C to quit)" % url)
    if not a.no_open:
        open_window(url)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    stop.set()


PAGE = r"""<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Wearable Console View</title>
<style>
:root {
  color-scheme: light;
  --page: #f9f9f7; --surface: #fcfcfb; --raise: #ffffff;
  --ink: #0b0b0b; --ink2: #52514e; --muted: #898781;
  --grid: #e1e0d9; --axis: #c3c2b7; --border: #e1e0d9;
  --s1: #2a78d6; --s2: #eb6834; --s3: #1baf7a;
  --good: #0ca30c; --warn: #fab219; --serious: #ec835a; --crit: #d03b3b;
  --good-ink: #006300; --crit-ink: #b02a2a; --warn-ink: #8a5a00;
  --hover: rgba(11,11,11,.05);
}
@media (prefers-color-scheme: dark) {
  :root:not([data-theme="light"]) {
    color-scheme: dark;
    --page: #0d0d0d; --surface: #1a1a19; --raise: #222220;
    --ink: #f0efec; --ink2: #c3c2b7; --muted: #898781;
    --grid: #2c2c2a; --axis: #383835; --border: #2c2c2a;
    --s1: #3987e5; --s2: #d95926; --s3: #199e70;
    --good-ink: #0ca30c; --crit-ink: #e66767; --warn-ink: #fab219;
    --hover: rgba(240,239,236,.06);
  }
}
:root[data-theme="dark"] {
  color-scheme: dark;
  --page: #0d0d0d; --surface: #1a1a19; --raise: #222220;
  --ink: #f0efec; --ink2: #c3c2b7; --muted: #898781;
  --grid: #2c2c2a; --axis: #383835; --border: #2c2c2a;
  --s1: #3987e5; --s2: #d95926; --s3: #199e70;
  --good-ink: #0ca30c; --crit-ink: #e66767; --warn-ink: #fab219;
  --hover: rgba(240,239,236,.06);
}
* { box-sizing: border-box; }
html, body { margin: 0; height: 100%; }
body { background: var(--page); color: var(--ink); font: 13px/1.4 system-ui, -apple-system, "Segoe UI", sans-serif; }
.num, .mono { font-variant-numeric: tabular-nums; }
.mono { font-family: ui-monospace, "JetBrains Mono", Menlo, monospace; font-size: 12px; }
header { display: flex; align-items: center; gap: 12px; padding: 8px 16px; border-bottom: 1px solid var(--border); background: var(--surface); position: sticky; top: 0; z-index: 5; }
header h1 { font-size: 14px; margin: 0; font-weight: 600; }
header .src { color: var(--muted); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; flex: 1; min-width: 0; }
.dot { width: 8px; height: 8px; border-radius: 50%; background: var(--muted); display: inline-block; flex: none; }
.dot.ok { background: var(--good); } .dot.stale { background: var(--warn); }
button, select, input { font: inherit; color: var(--ink); background: var(--raise); border: 1px solid var(--border); border-radius: 6px; padding: 4px 10px; }
button { cursor: pointer; } button:hover { background: var(--hover); }
button:disabled { opacity: .45; cursor: default; }
button.danger { color: var(--crit-ink); }
main { padding: 12px 16px 24px; display: grid; gap: 12px; }
.tiles { display: grid; grid-template-columns: repeat(auto-fit, minmax(150px, 1fr)); gap: 8px; }
.tile { background: var(--surface); border: 1px solid var(--border); border-radius: 8px; padding: 8px 10px; min-width: 0; }
.tile .k { color: var(--muted); font-size: 11px; text-transform: uppercase; letter-spacing: .04em; }
.tile .v { font-size: 20px; font-weight: 600; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.tile .s { color: var(--ink2); font-size: 12px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
.badge { display: inline-flex; align-items: center; gap: 4px; }
.badge::before { content: ""; width: 8px; height: 8px; border-radius: 50%; background: var(--muted); }
.badge.good::before { background: var(--good); } .badge.warn::before { background: var(--warn); }
.badge.crit::before { background: var(--crit); } .badge.serious::before { background: var(--serious); }
.cols { display: grid; grid-template-columns: minmax(0, 3fr) minmax(0, 2fr); gap: 12px; align-items: start; }
@media (max-width: 1000px) { .cols { grid-template-columns: 1fr; } }
.card { background: var(--surface); border: 1px solid var(--border); border-radius: 8px; padding: 10px 12px; min-width: 0; }
.card h2 { font-size: 13px; margin: 0 0 6px; font-weight: 600; display: flex; align-items: center; gap: 8px; }
.card h2 .sub { color: var(--muted); font-weight: 400; }
.card h2 .sp { flex: 1; }
.chart { position: relative; height: 150px; }
.chart canvas { width: 100%; height: 100%; display: block; }
.legend { display: flex; gap: 12px; color: var(--ink2); font-size: 12px; font-weight: 400; }
.legend i { display: inline-block; width: 12px; height: 2px; vertical-align: middle; margin-right: 4px; border-radius: 1px; }
.tip { position: absolute; pointer-events: none; background: var(--raise); border: 1px solid var(--border); border-radius: 6px; padding: 4px 8px; font-size: 12px; box-shadow: 0 2px 8px rgba(0,0,0,.12); white-space: nowrap; z-index: 3; display: none; }
.tip b { font-weight: 600; }
.charts { display: grid; gap: 12px; }
table { width: 100%; border-collapse: collapse; }
th, td { text-align: left; padding: 3px 6px; border-bottom: 1px solid var(--border); white-space: nowrap; }
th { color: var(--muted); font-weight: 500; font-size: 11px; text-transform: uppercase; letter-spacing: .03em; position: sticky; top: 0; background: var(--surface); }
td.r, th.r { text-align: right; }
.scroll { max-height: 320px; overflow: auto; }
.v-alert { color: var(--crit-ink); font-weight: 600; }
.v-rej { color: var(--ink2); }
.why { color: var(--muted); }
.hit { background: color-mix(in srgb, var(--crit) 12%, transparent); }
.console { height: 340px; overflow: auto; background: var(--surface); border: 1px solid var(--border); border-radius: 6px; padding: 6px 8px; white-space: pre-wrap; word-break: break-all; }
.console .wrn { color: var(--warn-ink); } .console .err { color: var(--crit-ink); font-weight: 600; }
.console .t { color: var(--muted); } .console .m { color: var(--ink2); }
.console .lab { color: var(--s1); font-weight: 600; }
.row { display: flex; gap: 8px; align-items: center; flex-wrap: wrap; }
.row input[type=text] { flex: 1; min-width: 120px; }
label.chk { display: inline-flex; gap: 4px; align-items: center; color: var(--ink2); }
.angbar { position: relative; height: 10px; background: var(--grid); border-radius: 5px; margin-top: 6px; overflow: hidden; }
.angbar .fill { position: absolute; left: 0; top: 0; bottom: 0; background: var(--s1); border-radius: 5px; }
.angbar .mk { position: absolute; top: -2px; bottom: -2px; width: 2px; background: var(--ink2); }
.empty { color: var(--muted); padding: 8px 0; }
.keys button { min-width: 34px; }
#moves .grp { margin: 4px 0 2px; color: var(--muted); font-size: 12px; }
#moves .btns { display: flex; flex-wrap: wrap; gap: 6px; }
#moves button { padding: 10px 12px; min-height: 44px; }
#moves button .n { color: var(--muted); margin-left: 6px; font-variant-numeric: tabular-nums; }
#moves button.flash { background: var(--hover); border-color: var(--ink2); }
#plan { border-color: var(--s1); }
#plan .next { display: flex; align-items: baseline; gap: 10px; flex-wrap: wrap; margin: 4px 0 8px; }
#plan .code { font-size: 34px; font-weight: 700; font-variant-numeric: tabular-nums; }
#plan .act { font-size: 16px; color: var(--ink2); min-width: 0; }
#plan .meta { color: var(--muted); font-size: 12px; width: 100%; }
#plan .go { font-size: 18px; font-weight: 600; padding: 14px 18px; min-height: 56px; background: var(--s1); color: #fff; border-color: var(--s1); }
#plan .go:disabled { background: var(--raise); color: var(--muted); border-color: var(--border); }
#plan .wait { font-size: 15px; font-weight: 600; padding: 8px 10px; border-radius: 6px; margin-top: 8px; }
#plan .wait.on { background: color-mix(in srgb, var(--warn) 22%, transparent); color: var(--warn-ink); }
#plan .wait.ok { background: color-mix(in srgb, var(--good) 14%, transparent); color: var(--good-ink); }
#plan .list { display: flex; flex-wrap: wrap; gap: 6px; margin-top: 8px; }
#plan .list button { padding: 8px 10px; min-height: 40px; font-variant-numeric: tabular-nums; }
#plan .list button.done { opacity: .45; text-decoration: line-through; }
#plan .list button.nx { border-color: var(--s1); border-width: 2px; }
</style>
</head>
<body>
<header>
  <span class="dot" id="live"></span>
  <h1>Wearable <span id="hid">?</span></h1>
  <span class="src mono" id="src"></span>
  <select id="win" title="Chart window">
    <option value="30">30 s</option><option value="120" selected>2 min</option>
    <option value="600">10 min</option><option value="1800">30 min</option><option value="0">all</option>
  </select>
  <button id="theme" title="Toggle light/dark">Theme</button>
</header>
<main>
  <section class="card" id="plan" hidden>
    <h2>Trial plan <span class="sub" id="pl-who"></span><span class="sp"></span><span class="num" id="pl-prog"></span></h2>
    <div class="next"><span class="code" id="pl-code">-</span><span class="act" id="pl-act"></span><span class="meta" id="pl-meta"></span></div>
    <div class="row">
      <button class="go" id="pl-go" title="labels this trial now: tap just before the move">Label &amp; do it</button>
      <button id="pl-undo" title="adds an UNDO label: the analysis drops the label before it">undo last</button>
      <button id="pl-pc" title="the board reset on battery">power cycled</button>
    </div>
    <div class="wait" id="pl-wait" hidden></div>
    <div class="why" id="pl-last" style="margin-top:6px"></div>
    <div class="list" id="pl-list"></div>
  </section>
  <section class="tiles">
    <div class="tile"><div class="k">Board uptime</div><div class="v num" id="t-up">-</div><div class="s" id="t-up2">no data yet</div></div>
    <div class="tile"><div class="k">Alarm</div><div class="v"><span class="badge" id="t-alarm">-</span></div><div class="s" id="t-alarm2"></div></div>
    <div class="tile"><div class="k">Battery</div><div class="v num" id="t-bat">-</div><div class="s" id="t-bat2"></div></div>
    <div class="tile"><div class="k">Worn</div><div class="v"><span class="badge" id="t-worn">-</span></div><div class="s" id="t-worn2"></div></div>
    <div class="tile"><div class="k">Angle from hanging</div><div class="v num" id="t-ang">-</div>
      <div class="angbar" title="0-180 deg; marks at the arm-down and arm-raised-before limits"><div class="fill" id="t-angfill"></div><div class="mk" id="t-mk1"></div><div class="mk" id="t-mk2"></div></div></div>
    <div class="tile"><div class="k">Barometer</div><div class="v num" id="t-baro">-</div><div class="s" id="t-baro2"></div></div>
    <div class="tile"><div class="k">Calibration</div><div class="v"><span class="badge" id="t-cal">-</span></div><div class="s mono" id="t-cal2"></div></div>
    <div class="tile"><div class="k">Sensor health</div><div class="v"><span class="badge" id="t-hl">-</span></div><div class="s" id="t-hl2"></div></div>
  </section>

  <div class="cols">
    <div class="charts">
      <div class="card"><h2>Gravity <span class="sub">mg, 1 s means</span><span class="sp"></span>
        <span class="legend"><span><i style="background:var(--s1)"></i>x</span><span><i style="background:var(--s2)"></i>y</span><span><i style="background:var(--s3)"></i>z</span></span></h2>
        <div class="chart" id="c-grav"></div></div>
      <div class="card"><h2>Angle from arm hanging <span class="sub">deg, dashed = check limits</span></h2>
        <div class="chart" id="c-ang"></div></div>
      <div class="card"><h2>Barometer drop <span class="sub">cm, positive = down, dashed = alarm minimum</span></h2>
        <div class="chart" id="c-drop"></div></div>
      <div class="card"><h2>Barometer height <span class="sub">cm, from the boot reference</span></h2>
        <div class="chart" id="c-h"></div></div>
    </div>
    <div class="charts">
      <div class="card"><h2>Fall candidates <span class="sub" id="cand-n"></span></h2>
        <div class="scroll"><table><thead><tr><th>Time</th><th class="r">Score</th><th class="r">End°</th><th class="r">Pre°</th><th class="r">Std</th><th class="r">Drop</th><th class="r">Max</th><th>Verdict</th></tr></thead>
        <tbody id="cands"></tbody></table><div class="empty" id="cands-empty">None yet. Each classifier FALL shows here with its checks.</div></div></div>
      <div class="card"><h2>Test moves <span class="sub">tap just before each move</span><span class="sp"></span><button id="mv-undo" title="adds an UNDO label: the analysis drops the label before it">undo last</button></h2>
        <div id="moves"></div><div class="why" id="mv-last" style="margin-top:6px"></div></div>
      <div class="card"><h2>Label <span class="sub">saved with wall clock and uptime</span></h2>
        <div class="row"><input type="text" id="lab" placeholder="e.g. fall forward 1 (Enter)"><button id="labbtn">Add</button></div>
        <div class="row keys" id="keys" style="margin-top:8px"></div></div>
      <div class="card"><h2>Event log dump <span class="sub" id="ev-n"></span></h2>
        <div class="scroll"><table><thead><tr><th>Boot</th><th class="r">t (s)</th><th>Kind</th><th class="r">Score</th><th class="r">Still</th><th class="r">Drop</th><th class="r">Max</th><th class="r">Tilt°</th></tr></thead>
        <tbody id="evs"></tbody></table><div class="empty" id="evs-empty">Shows when the board dumps its event log (at boot over USB).</div></div></div>
    </div>
  </div>

  <div class="card">
    <h2>Console<span class="sp"></span>
      <label class="chk"><input type="checkbox" id="hideper" checked> hide GRAV/BARO</label>
      <label class="chk"><input type="checkbox" id="follow" checked> follow</label></h2>
    <div class="row" style="margin-bottom:6px"><input type="text" id="filt" placeholder="filter (text or /regex/)"></div>
    <div class="console mono" id="con"></div>
  </div>
</main>
<script>
"use strict";
const $ = id => document.getElementById(id);
const S = { grav: [], baro: [], cands: [], marks: [], evlog: [], tilts: {}, lines: [],
  lastT: 0, lastRecv: 0, ready: false, thr: { hang: 16, pre: 60, drop: 20, still: 600, score: null },
  wallOff: null, hang: null, boots: [] };

// ---------- theme ----------
(() => {
  let saved = null; try { saved = localStorage.getItem("wv-theme"); } catch (e) {}
  if (saved) document.documentElement.dataset.theme = saved;
  $("theme").onclick = () => {
    const cur = document.documentElement.dataset.theme ||
      (matchMedia("(prefers-color-scheme: dark)").matches ? "dark" : "light");
    const nx = cur === "dark" ? "light" : "dark";
    document.documentElement.dataset.theme = nx;
    try { localStorage.setItem("wv-theme", nx); } catch (e) {}
    redrawAll();
  };
  matchMedia("(prefers-color-scheme: dark)").addEventListener("change", redrawAll);
})();
const css = n => getComputedStyle(document.documentElement).getPropertyValue(n).trim();

// ---------- formatting ----------
function fmtUp(u) {
  if (u == null) return "-";
  const h = Math.floor(u / 3600), m = Math.floor(u % 3600 / 60), s = u % 60;
  return String(h).padStart(2, "0") + ":" + String(m).padStart(2, "0") + ":" + s.toFixed(0).padStart(2, "0");
}
function fmtWall(w) {
  if (w == null) return null;
  const d = new Date(w * 1000);
  return d.toTimeString().slice(0, 8);
}
const esc = s => String(s).replace(/[&<>]/g, c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;" }[c]));
const nz = (v, d = "-") => v == null ? d : v;

// ---------- charts ----------
class Chart {
  constructor(el, series, opt) {
    this.el = el; this.series = series; this.opt = opt;
    this.cv = document.createElement("canvas"); el.appendChild(this.cv);
    this.tip = document.createElement("div"); this.tip.className = "tip"; el.appendChild(this.tip);
    new ResizeObserver(() => this.draw()).observe(el);
    el.addEventListener("mousemove", e => { const r = this.cv.getBoundingClientRect(); setHover(this.xToT(e.clientX - r.left)); });
    el.addEventListener("mouseleave", () => setHover(null));
  }
  range() {
    const w = +$("win").value, t1 = S.lastT;
    let t0 = w ? t1 - w : Infinity;
    if (!w) for (const s of this.series) { const d = s.data(); if (d.length) t0 = Math.min(t0, d[0].t); }
    if (!isFinite(t0)) t0 = t1 - 60;
    if (t1 - t0 < 1) t0 = t1 - 1;
    return [t0, t1];
  }
  xToT(x) { const [t0, t1] = this.range(); const L = 44, R = this.W - 8; return t0 + (x - L) / (R - L) * (t1 - t0); }
  draw() {
    const dpr = devicePixelRatio || 1, W = this.el.clientWidth, H = this.el.clientHeight;
    if (!W || !H) return;
    this.W = W;
    if (this.cv.width !== Math.round(W * dpr)) { this.cv.width = Math.round(W * dpr); this.cv.height = Math.round(H * dpr); }
    const g = this.cv.getContext("2d"); g.setTransform(dpr, 0, 0, dpr, 0, 0); g.clearRect(0, 0, W, H);
    const L = 44, R = W - 8, T = 6, B = H - 18;
    const [t0, t1] = this.range();
    // y range from visible data + thresholds
    let lo = Infinity, hi = -Infinity;
    for (const s of this.series) for (const p of s.data()) { if (p.t < t0 || p.v == null) continue; lo = Math.min(lo, p.v); hi = Math.max(hi, p.v); }
    for (const th of (this.opt.thresholds ? this.opt.thresholds() : [])) if (th.v != null) { lo = Math.min(lo, th.v); hi = Math.max(hi, th.v); }
    if (this.opt.yMin != null) lo = Math.min(lo, this.opt.yMin);
    if (this.opt.yMax != null) hi = Math.max(hi, this.opt.yMax);
    if (!isFinite(lo)) { lo = 0; hi = 1; }
    if (hi - lo < (this.opt.minSpan || 1)) { const c = (hi + lo) / 2, h = (this.opt.minSpan || 1) / 2; lo = c - h; hi = c + h; }
    const pad = (hi - lo) * 0.08; lo -= pad; hi += pad;
    const step = niceStep((hi - lo) / 4);
    const X = t => L + (t - t0) / (t1 - t0) * (R - L), Y = v => B - (v - lo) / (hi - lo) * (B - T);
    this.X = X; this.Y = Y; this.t0 = t0; this.t1 = t1;
    // grid
    g.font = "11px system-ui, sans-serif"; g.textBaseline = "middle"; g.textAlign = "right";
    g.strokeStyle = css("--grid"); g.fillStyle = css("--muted"); g.lineWidth = 1;
    for (let v = Math.ceil(lo / step) * step; v <= hi; v += step) {
      const y = Math.round(Y(v)) + .5; g.beginPath(); g.moveTo(L, y); g.lineTo(R, y); g.stroke();
      g.fillText(+v.toFixed(6), L - 6, y);
    }
    // time ticks
    g.textAlign = "center"; g.textBaseline = "top";
    const ts = niceStep((t1 - t0) / Math.max(2, Math.floor((R - L) / 90)), true);
    for (let t = Math.ceil(t0 / ts) * ts; t <= t1; t += ts) {
      const x = X(t); g.fillText(tickLabel(t), x, B + 4);
    }
    g.strokeStyle = css("--axis"); g.beginPath(); g.moveTo(L, B + .5); g.lineTo(R, B + .5); g.stroke();
    // reboots
    for (const b of S.boots) if (b >= t0 && b <= t1) {
      const x = Math.round(X(b)) + .5; g.strokeStyle = css("--muted"); g.setLineDash([2, 3]);
      g.beginPath(); g.moveTo(x, T); g.lineTo(x, B); g.stroke(); g.setLineDash([]);
      g.fillStyle = css("--muted"); g.textAlign = "left"; g.textBaseline = "top"; g.fillText("reboot", x + 3, T);
    }
    // event markers
    for (const m of S.marks) if (m.t >= t0 && m.t <= t1) {
      const x = Math.round(X(m.t)) + .5;
      g.strokeStyle = m.kind === "alert" ? css("--crit") : m.kind === "label" ? css("--s1") : css("--serious");
      g.lineWidth = m.kind === "alert" ? 2 : 1;
      g.beginPath(); g.moveTo(x, T); g.lineTo(x, B); g.stroke(); g.lineWidth = 1;
    }
    // thresholds
    for (const th of (this.opt.thresholds ? this.opt.thresholds() : [])) {
      if (th.v == null || th.v < lo || th.v > hi) continue;
      const y = Math.round(Y(th.v)) + .5; g.strokeStyle = css("--ink2"); g.setLineDash([4, 4]);
      g.beginPath(); g.moveTo(L, y); g.lineTo(R, y); g.stroke(); g.setLineDash([]);
      g.fillStyle = css("--ink2"); g.textAlign = "right"; g.textBaseline = "bottom"; g.fillText(th.label, R - 2, y - 2);
    }
    // series
    g.lineWidth = 2; g.lineJoin = "round"; g.lineCap = "round";
    for (const s of this.series) {
      const d = s.data(); g.strokeStyle = css(s.color); g.beginPath();
      let pen = false, prevT = null;
      for (const p of d) {
        if (p.t < t0 - 2) { prevT = p.t; continue; }
        if (p.v == null || (prevT != null && p.t - prevT > 4)) { pen = false; }
        prevT = p.t;
        if (p.v == null) continue;
        const x = X(p.t), y = Y(p.v);
        if (!pen) { g.moveTo(x, y); pen = true; } else g.lineTo(x, y);
      }
      g.stroke();
    }
    this.drawHover(g, T, B, L, R);
  }
  drawHover(g, T, B, L, R) {
    const h = S.hover;
    if (h == null || h < this.t0 || h > this.t1) { this.tip.style.display = "none"; return; }
    const x = Math.round(this.X(h)) + .5;
    g.strokeStyle = css("--axis"); g.lineWidth = 1; g.beginPath(); g.moveTo(x, T); g.lineTo(x, B); g.stroke();
    const rows = [];
    for (const s of this.series) {
      const p = nearest(s.data(), h);
      if (!p || Math.abs(p.t - h) > 3 || p.v == null) continue;
      g.fillStyle = css("--surface"); g.beginPath(); g.arc(this.X(p.t), this.Y(p.v), 5, 0, 7); g.fill();
      g.fillStyle = css(s.color); g.beginPath(); g.arc(this.X(p.t), this.Y(p.v), 3.5, 0, 7); g.fill();
      rows.push(`<span style="display:inline-block;width:8px;height:8px;border-radius:50%;background:var(${s.color})"></span> ${s.label} <b class="num">${fmtNum(p.v)}</b>`);
    }
    const wall = S.wallOff != null ? fmtWall(h + S.wallOff) : null;
    const mk = S.marks.filter(m => Math.abs(m.t - h) < 1.5).map(m => `<div>${esc(m.text)}</div>`).join("");
    this.tip.innerHTML = `<div class="num" style="color:var(--muted)">${wall ? wall + " · " : ""}up ${fmtUp(h - bootStart(h))}</div>${rows.join("<br>")}${mk}`;
    this.tip.style.display = "block";
    const tw = this.tip.offsetWidth; let left = x + 12; if (left + tw > R) left = x - tw - 12;
    this.tip.style.left = Math.max(0, left) + "px"; this.tip.style.top = "4px";
  }
}
function fmtNum(v) { return Math.abs(v) >= 100 ? Math.round(v) : +v.toFixed(1); }
function niceStep(raw, time) {
  if (time) { for (const s of [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600]) if (s >= raw) return s; return 3600; }
  const p = Math.pow(10, Math.floor(Math.log10(raw || 1))), f = raw / p;
  return (f <= 1 ? 1 : f <= 2 ? 2 : f <= 5 ? 5 : 10) * p;
}
function bootStart(t) { let b0 = 0; for (const b of S.boots) if (b <= t) b0 = b; return b0; }
function tickLabel(t) {
  if (S.wallOff != null) return fmtWall(t + S.wallOff);
  return fmtUp(t - bootStart(t));
}
function nearest(arr, t) {
  let lo = 0, hi = arr.length - 1; if (hi < 0) return null;
  while (lo < hi) { const m = (lo + hi) >> 1; if (arr[m].t < t) lo = m + 1; else hi = m; }
  const a = arr[lo], b = arr[lo - 1];
  return b && Math.abs(b.t - t) < Math.abs(a.t - t) ? b : a;
}
const charts = [];
const D = { gx: [], gy: [], gz: [], ang: [], drop: [], h: [] };
const sr = (k, label, color) => ({ label, color, data: () => D[k] });
charts.push(new Chart($("c-grav"), [sr("gx", "x", "--s1"), sr("gy", "y", "--s2"), sr("gz", "z", "--s3")], { minSpan: 200 }));
charts.push(new Chart($("c-ang"), [sr("ang", "angle", "--s1")], { yMin: 0, minSpan: 30,
  thresholds: () => [{ v: S.thr.hang, label: "arm down ≤ " + S.thr.hang + "°" }, { v: S.thr.pre, label: "raised before ≤ " + S.thr.pre + "°" }] }));
charts.push(new Chart($("c-drop"), [sr("drop", "drop", "--s1")], { minSpan: 30,
  thresholds: () => [{ v: S.thr.drop, label: "min " + S.thr.drop + " cm" }, { v: 0, label: "" }] }));
charts.push(new Chart($("c-h"), [sr("h", "height", "--s1")], { minSpan: 20 }));
let dirty = false;
function redrawAll() { dirty = true; }
function setHover(t) { S.hover = t; redrawAll(); }
$("win").onchange = redrawAll;
(function loop() { if (dirty) { dirty = false; for (const c of charts) c.draw(); } requestAnimationFrame(loop); })();

// ---------- tiles ----------
function setBadge(id, text, cls) { const e = $(id); e.textContent = text; e.className = "badge " + (cls || ""); }
const tiles = { bat: null, alarm: null, worn: null, baro: null, imu: null, baroErr: 0 };
function updAngleTile(a) {
  $("t-ang").textContent = a == null ? (S.hang ? "-" : "not calibrated") : a.toFixed(0) + "°";
  $("t-angfill").style.width = a == null ? "0" : Math.min(100, a / 180 * 100) + "%";
  $("t-mk1").style.left = (S.thr.hang / 180 * 100) + "%"; $("t-mk2").style.left = (S.thr.pre / 180 * 100) + "%";
}
function updHealth() {
  const i = tiles.imu, b = tiles.baro;
  const bad = (i && (i.bus_err > 0 || i.ovr > 0 || i.drops > 0)) || (b && b.err > 0);
  setBadge("t-hl", bad ? "errors" : (i || b) ? "OK" : "-", bad ? "warn" : (i || b) ? "good" : "");
  const parts = [];
  if (i) parts.push(`IMU bus ${i.bus_err} ovr ${i.ovr} drop ${i.drops}`);
  if (b) parts.push(`baro err ${b.err} gap ${b.gap} ms`);
  $("t-hl2").textContent = parts.join(" · ");
}

// ---------- tables ----------
function verdictCell(v) {
  if (!v) return "";
  if (v === "ALERT") return `<span class="v-alert">ALERT</span>`;
  return `<span class="v-rej">${esc(v.replace(", rejected", ""))}</span> <span class="why">rejected</span>`;
}
function addCand(c) {
  S.cands.push(c);
  S.marks.push({ t: c.t, kind: c.verdict === "ALERT" ? "alert" : "cand", text: (c.verdict === "ALERT" ? "ALERT" : "rejected: " + c.verdict) + (c.score != null ? " · score " + c.score.toFixed(2) : "") });
  const tr = document.createElement("tr");
  if (c.verdict === "ALERT") tr.className = "hit";
  const when = c.wall != null ? fmtWall(c.wall) : fmtUp(c.up);
  const cell = (v, bad) => `<td class="r num"${bad ? ' style="color:var(--crit-ink);font-weight:600"' : ""}>${nz(v)}</td>`;
  tr.innerHTML = `<td class="num" title="uptime ${fmtUp(c.up)}">${when}</td>` +
    `<td class="r num">${c.score != null ? c.score.toFixed(2) : "-"}</td>` +
    cell(c.deg, c.deg != null && c.deg <= c.deg_min) + cell(c.pre, c.pre != null && c.pre > c.pre_max) +
    cell(c.std, c.std != null && c.std > c.std_max) + cell(c.drop, c.drop != null && c.drop_min != null && c.drop < c.drop_min) +
    cell(c.max_drop) + `<td>${verdictCell(c.verdict)}</td>`;
  tr.style.cursor = "pointer"; tr.title = "click to show it on the charts"; tr.onclick = () => setHover(c.t);
  const tb = $("cands"); tb.insertBefore(tr, tb.firstChild);
  $("cands-empty").style.display = "none";
  const al = S.cands.filter(x => x.verdict === "ALERT").length;
  $("cand-n").textContent = `${S.cands.length} candidates · ${al} alerts`;
}
function addEv(e) {
  const key = e.boot + ":" + e.et;
  const tr = document.createElement("tr"); tr.dataset.key = key;
  const k = e.kind;
  const kc = k === "FALL" ? "v-alert" : k.startsWith("FALL_") ? "v-rej" : "why";
  tr.innerHTML = `<td class="num">${e.boot}</td><td class="r num">${e.et.toFixed(1)}</td><td class="${kc}">${esc(k)}</td>` +
    `<td class="r num">${e.score.toFixed(2)}</td><td class="r num">${nz(e.still)}</td><td class="r num">${nz(e.drop)}</td><td class="r num">${nz(e.max_drop)}</td><td class="r num tilt">-</td>`;
  $("evs").appendChild(tr); $("evs-empty").style.display = "none";
  S.evlog.push(e); $("ev-n").textContent = S.evlog.length + " entries";
}
function addTilt(t) {
  const tr = $("evs").querySelector(`tr[data-key="${t.boot}:${t.et}"]`);
  if (tr) tr.querySelector(".tilt").textContent = t.deg;
}

// ---------- console ----------
const PER = /^(GRAV|BARO h=|in=\d)/;
let filt = null;
function filterFn() {
  const v = $("filt").value.trim();
  if (!v) return null;
  if (v.length > 2 && v.startsWith("/") && v.endsWith("/")) { try { const r = new RegExp(v.slice(1, -1), "i"); return s => r.test(s); } catch (e) { return null; } }
  const lv = v.toLowerCase(); return s => s.toLowerCase().includes(lv);
}
function lineHtml(l) {
  if (l.label) return `<div class="lab">${esc(l.clock)} ── ${esc(l.text)}</div>`;
  const ts = l.up != null ? fmtUp(l.up) + "." + String(Math.floor((l.up % 1) * 1000)).padStart(3, "0") : "";
  const w = l.wall != null ? fmtWall(l.wall) + " " : "";
  return `<div class="${l.lvl}"><span class="t">${w}${ts}</span> ${l.mod ? `<span class="m">${esc(l.mod)}:</span> ` : ""}${esc(l.msg)}</div>`;
}
function showLine(l) {
  if (!l.label && $("hideper").checked && PER.test(l.msg)) return false;
  if (filt && !filt(l.label ? l.text : (l.mod + " " + l.msg))) return false;
  return true;
}
function rebuildConsole() {
  filt = filterFn();
  const out = []; for (let i = S.lines.length - 1; i >= 0 && out.length < 3000; i--) if (showLine(S.lines[i])) out.push(lineHtml(S.lines[i]));
  $("con").innerHTML = out.reverse().join(""); if ($("follow").checked) $("con").scrollTop = 1e9;
}
let pend = [];
function queueLine(l) { S.lines.push(l); if (S.lines.length > 60000) S.lines.splice(0, 10000); if (S.ready && showLine(l)) pend.push(lineHtml(l)); }
setInterval(() => {
  if (!pend.length) return;
  const c = $("con"); c.insertAdjacentHTML("beforeend", pend.join("")); pend = [];
  while (c.childElementCount > 3000) c.removeChild(c.firstChild);
  if ($("follow").checked) c.scrollTop = 1e9;
}, 200);
$("filt").oninput = rebuildConsole; $("hideper").onchange = rebuildConsole;
$("con").addEventListener("wheel", e => { if (e.deltaY < 0) $("follow").checked = false; });

// ---------- records ----------
function handle(r) {
  if (r.t != null && r.t > S.lastT) S.lastT = r.t;
  if (r.wall != null && r.t != null && r.type === "line") S.wallOff = r.wall - r.t;
  switch (r.type) {
    case "line": queueLine(r); if (r.up != null) { $("t-up").textContent = fmtUp(r.up); if (r.wall != null) S.lastRecv = Date.now(); } break;
    case "label": queueLine({ label: true, text: r.text, clock: r.clock, t: r.t }); S.marks.push({ t: r.t, kind: "label", text: "label: " + r.text }); moveSeen(r.text, r.clock); planSeen(r.text, r.clock, S.ready); break;
    case "reboot": S.boots.push(r.t); D.ang.push({ t: r.t, v: null }); queueLine({ label: true, text: "board reset", clock: "", t: r.t }); break;
    case "grav": D.gx.push({ t: r.t, v: r.x }); D.gy.push({ t: r.t, v: r.y }); D.gz.push({ t: r.t, v: r.z });
      D.ang.push({ t: r.t, v: r.ang }); updAngleTile(r.ang); break;
    case "baro": D.h.push({ t: r.t, v: r.h }); D.drop.push({ t: r.t, v: r.drop });
      $("t-baro").textContent = (r.drop == null ? "n/a" : r.drop + " cm");
      $("t-baro2").textContent = `drop now · height ${r.h} cm · ${r.T.toFixed(1)} °C`; tiles.baro = r; updHealth(); break;
    case "candidate": addCand(r); break;
    case "alarm": setBadge("t-alarm", r.to, r.to === "IDLE" ? "good" : r.to === "LIVE" ? "crit" : "serious");
      $("t-alarm2").textContent = (r.frm === "status" ? "board status" : "from " + r.frm) + (r.wall ? " at " + fmtWall(r.wall) : ""); break;
    case "battery": $("t-bat").textContent = r.pct + " %"; $("t-bat2").textContent = r.mv + " mV · " + r.state; break;
    case "worn": setBadge("t-worn", r.worn ? "worn" : "not worn", r.worn ? "good" : "warn"); $("t-worn2").textContent = r.wall ? "since " + fmtWall(r.wall) : ""; break;
    case "hang": if (r.cal) S.hang = r.v; setBadge("t-cal", r.cal ? "calibrated" : "not calibrated", r.cal ? "good" : "warn");
      $("t-cal2").textContent = "[" + r.v.join(" ") + "] mg" + (r.fresh ? " (new)" : ""); if (r.fresh) S.marks.push({ t: r.t, kind: "label", text: "calibrated [" + r.v.join(" ") + "]" }); break;
    case "ident": $("hid").textContent = r.id; document.title = "Wearable " + r.id + " view"; break;
    case "imu": tiles.imu = r; updHealth(); break;
    case "cfg": if (r.drop_min != null) S.thr.drop = r.drop_min; if (r.still_mg != null) S.thr.still = r.still_mg; if (r.thr != null) S.thr.score = r.thr; break;
    case "arm": S.thr.hang = r.deg_min; S.thr.pre = r.pre_max; break;
    case "evbegin": $("evs").innerHTML = ""; S.evlog = []; $("ev-n").textContent = "boot " + r.boot; break;
    case "evlog": addEv(r); break;
    case "evtilt": addTilt(r); break;
    case "button": S.marks.push({ t: r.t, kind: "label", text: r.text }); break;
    case "note": queueLine({ label: true, text: r.text, clock: r.wall ? fmtWall(r.wall) : "", t: r.t }); break;
    case "status": $("src").textContent = r.text; if (r.ok) S.srcOk = true; break;
  }
}
function connect() {
  const es = new EventSource("/events");
  es.addEventListener("batch", e => { for (const r of JSON.parse(e.data)) handle(r); redrawAll(); });
  es.addEventListener("ready", () => { S.ready = true; rebuildConsole(); redrawAll(); });
  es.onerror = () => { $("live").className = "dot"; };
}
setInterval(() => {
  const age = (Date.now() - S.lastRecv) / 1000;
  $("live").className = "dot " + (!S.lastRecv ? "" : age < 3 ? "ok" : "stale");
  const hint = S.keys ? "is the board plugged in?" : "is picocom running with -g on this file?";
  $("t-up2").textContent = !S.lastRecv ? "no new lines yet: " + hint : age < 3 ? "live" : "no new lines for " + age.toFixed(0) + " s: " + hint;
  $("t-up2").title = S.logPath ? "following " + S.logPath : "";
}, 1000);

// ---------- test moves ----------
const MOVES = [
  ["Falls", ["FALL fwd", "FALL back", "FALL side wearable-arm", "FALL side other-arm"]],
  ["Not falls", ["sit normal", "sit fast", "armdrop front", "armdrop side", "armdrop back", "stretch",
                 "high five", "lie down", "walk", "drawing", "gaming"]],
  ["Session", ["SYNC green-tap", "POWER CYCLED", "alarm missed: green late"]],
];
const moveCount = {}, moveBtn = {};
let moveHist = [];
function moveTap(name) {
  fetch("/label", { method: "POST", body: JSON.stringify({ text: name }) });
}
function moveSeen(text, clock) {
  if (text === "UNDO") { const last = moveHist.pop(); if (last && moveCount[last] > 0) moveCount[last]--; }
  else if (text in moveBtn) { moveCount[text] = (moveCount[text] || 0) + 1; moveHist.push(text); }
  else return;
  for (const k in moveBtn) moveBtn[k].querySelector(".n").textContent = moveCount[k] || "";
  const last = moveHist[moveHist.length - 1];
  $("mv-last").textContent = last ? "last: " + clock + " " + last : "";
  if (text in moveBtn) { const b = moveBtn[text]; b.classList.add("flash"); setTimeout(() => b.classList.remove("flash"), 400); }
}
(function () {
  const box = $("moves");
  for (const [grp, names] of MOVES) {
    const h = document.createElement("div"); h.className = "grp"; h.textContent = grp; box.appendChild(h);
    const row = document.createElement("div"); row.className = "btns"; box.appendChild(row);
    for (const name of names) {
      const b = document.createElement("button"); b.innerHTML = esc(name) + '<span class="n"></span>';
      b.onclick = () => moveTap(name); row.appendChild(b); moveBtn[name] = b;
    }
  }
  $("mv-undo").onclick = () => moveTap("UNDO");
})();

// ---------- trial plan (--plan) ----------
// Codes are labelled bare ("F06"); tools fill_results.py matches them to the
// plan in order. After a fall the alarm (13 s grace + up to 60 s waiting for an
// anchor) pauses the detector, so the next move waits ALARM_WAIT_S.
const ALARM_WAIT_S = 75;
const P = { plan: null, hist: [], waitUntil: 0, lastTap: 0 };
function planSeen(text, clock, live) {
  if (text === "UNDO") { P.hist.pop(); renderPlan(); return; }
  const m = /^([FDX]\d\d)\b/i.exec(text);
  if (!m) return;
  const code = m[1].toUpperCase();
  P.hist.push({ code, clock });
  if (live && code[0] === "F") P.waitUntil = Date.now() + ALARM_WAIT_S * 1000;
  renderPlan();
}
function planState() {
  const left = {};
  for (const h of P.hist) left[h.code] = (left[h.code] || 0) + 1;
  const done = P.plan.items.map(p => (left[p.code] > 0 ? (left[p.code]--, true) : false));
  return { done, next: done.indexOf(false) };
}
function renderPlan() {
  if (!P.plan) return;
  const items = P.plan.items, { done, next } = planState();
  const n = done.filter(Boolean).length;
  $("pl-prog").textContent = n + " / " + items.length;
  const it = items[next];
  $("pl-code").textContent = it ? it.code : "done";
  $("pl-act").textContent = it ? it.activity : "All planned trials are labelled.";
  $("pl-meta").textContent = it ? `#${it.order} · ${it.block} · ${it.station}` : "";
  $("pl-go").disabled = !it;
  const last = P.hist[P.hist.length - 1];
  $("pl-last").textContent = last ? "last label: " + last.clock + " " + last.code : "";
  const box = $("pl-list"); box.innerHTML = "";
  items.forEach((p, i) => {
    const b = document.createElement("button");
    b.textContent = p.order + ". " + p.code; b.title = p.activity + " (" + p.station + ")";
    if (done[i]) b.className = "done"; else if (i === next) b.className = "nx";
    b.onclick = () => { if (confirm("Label " + p.code + " now (" + p.activity + ")?")) planTap(p.code); };
    box.appendChild(b);
  });
}
function planTap(code) {
  if (Date.now() - P.lastTap < 2000) return;  // a double tap would label twice
  P.lastTap = Date.now();
  moveTap(code);
}
function initPlan(plan) {
  P.plan = plan; $("plan").hidden = false;
  $("pl-who").textContent = [plan.session, plan.person, plan.wearable].filter(Boolean).join(" · ");
  const mv = $("moves").closest(".card"); if (mv) mv.hidden = true;
  $("pl-go").onclick = () => { const { next } = planState(); const it = P.plan.items[next]; if (it) planTap(it.code); };
  $("pl-undo").onclick = () => moveTap("UNDO");
  $("pl-pc").onclick = () => { if (confirm("Label POWER CYCLED (the board reset)?")) moveTap("POWER CYCLED"); };
  renderPlan();
}
setInterval(() => {
  if (!P.plan) return;
  const w = $("pl-wait"), s = Math.ceil((P.waitUntil - Date.now()) / 1000);
  if (!P.waitUntil) { w.hidden = true; return; }
  w.hidden = false;
  if (s > 0) { w.className = "wait on"; w.textContent = `Wait ${s} s before the next move: if that fall alarmed, the detector is paused.`; }
  else { w.className = "wait ok"; w.textContent = "Ready for the next move."; }
}, 500);

// ---------- labels & keys ----------
async function addLabel() {
  const v = $("lab").value.trim(); if (!v) return;
  const r = await fetch("/label", { method: "POST", body: JSON.stringify({ text: v }) });
  if (r.ok) $("lab").value = "";
}
$("labbtn").onclick = addLabel; $("lab").onkeydown = e => { if (e.key === "Enter") addLabel(); };
fetch("/info").then(r => r.json()).then(info => {
  $("src").title = info.log + "\nlabels: " + info.labels; S.keys = info.keys; S.logPath = info.log;
  if (info.plan && info.plan.items && info.plan.items.length) initPlan(info.plan);
  const k = $("keys");
  if (!info.keys) { k.innerHTML = `<span class="why">Keys go through picocom (start with -p to get buttons here).</span>`; return; }
  const defs = [["s", "status"], ["c", "calibrate"], ["g", "green"], ["i", "i2c scan"], ["m", "IMU regs"], ["f", "test fall", 1], ["r", "RED (SOS)", 1]];
  for (const [key, name, danger] of defs) {
    const b = document.createElement("button"); b.textContent = name; b.title = "sends '" + key + "'";
    if (danger) b.className = "danger";
    b.onclick = () => { if (danger && !confirm("Send '" + key + "' (" + name + ")? This starts an alarm.")) return; fetch("/key", { method: "POST", body: JSON.stringify({ key }) }); };
    k.appendChild(b);
  }
});
updAngleTile(null);
connect();
</script>
</body>
</html>
"""

if __name__ == "__main__":
    main()
