#!/usr/bin/env python3
"""Update a PCB wearable over USB: no SWD, no clip.

The board must already run MCUboot (app/sysbuild.conf; flashed once over SWD,
see .claude/skills/flash-wearable-pcb). This script:
  1. finds the wearable's USB console, asks "SN?" (its ID and chip uid),
  2. sends "SN BOOT": the app sets MCUboot's boot mode and reboots,
  3. waits for MCUboot's own USB port (product "SafeNet bootloader", same uid),
  4. uploads <build dir>/app/zephyr/zephyr.signed.bin with mcumgr (SMP over
     serial, image upload) and resets the board,
  5. waits for the app again and asks "SN?".
Settings (IDs, voice key, event log) live at 0xF8000, outside the image: kept.

  tools/usb_update.py build/pcb94_dfu              # the only wearable on USB
  tools/usb_update.py build/pcb94_dfu --uid ACAB733A20ECBAB7
  tools/usb_update.py path/to/zephyr.signed.bin --uid ...

If an upload is interrupted, slot 0 holds no valid image and MCUboot stays in
recovery by itself: run the script again (it finds the bootloader port).

Standard library only (Linux: /dev/serial/by-id, termios).
"""
import argparse
import base64
import os
import re
import select
import struct
import sys
import termios
import time
import tty
from pathlib import Path

BY_ID = Path("/dev/serial/by-id")
APP_PAT = "Zephyr_Project_CDC_ACM_serial_backend_"
BOOT_PAT = "SafeNet_bootloader_"
IMAGE_MAGIC = 0x96F3B83D
CHUNK = 512          # image bytes per upload packet (MCUboot decodes <= 1024 per frame)
LINE_B64 = 124       # base64 chars per line: 2 marker + 124 + "\n" < 128, a multiple of 4


def say(msg):
    print(msg, flush=True)


# ---- serial port -------------------------------------------------------------

class Port:
    def __init__(self, path):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        attrs = termios.tcgetattr(self.fd)
        attrs[2] |= termios.CLOCAL | termios.CREAD
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        self.buf = b""

    def close(self):
        try:
            os.close(self.fd)
        except OSError:
            pass

    def write(self, data):
        while data:
            n = os.write(self.fd, data)
            data = data[n:]

    def read(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return b""
        try:
            return os.read(self.fd, 4096)
        except OSError:
            return b""

    def line(self, deadline):
        """One line (without the newline), or None at the deadline."""
        while True:
            i = self.buf.find(b"\n")
            if i >= 0:
                ln, self.buf = self.buf[:i], self.buf[i + 1:]
                return ln.rstrip(b"\r")
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            self.buf += self.read(min(left, 0.2))


def ports(pattern, uid=None):
    if not BY_ID.is_dir():
        return []
    out = []
    for p in sorted(BY_ID.iterdir()):
        if pattern in p.name and (uid is None or uid.upper() in p.name.upper()):
            out.append(p)
    return out


def wait_port(pattern, uid, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        found = ports(pattern, uid)
        if found:
            time.sleep(0.3)  # let udev finish the node's permissions
            return found[0]
        time.sleep(0.2)
    return None


# ---- the app's provisioning console (common/nrf/sn_prov.c) -------------------

ANSI = re.compile(rb"\x1b\[[0-9;]*m")


def app_command(port, cmd, want, timeout):
    """Sends an "SN ..." line; returns the first reply line starting with one of
    want (log lines interleave), or None."""
    port.write(cmd.encode() + b"\n")
    deadline = time.monotonic() + timeout
    while True:
        ln = port.line(deadline)
        if ln is None:
            return None
        ln = ANSI.sub(b"", ln).decode(errors="replace").strip()
        for w in want:
            if w in ln:
                return ln[ln.index(w):]


def ask_prov(port, timeout):
    """"SN?" until it answers: a board that just booted drops input until its
    console is up, and the event-log dump can hold the reply back."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = app_command(port, "SN?", ["SN-PROV"], min(4.0, max(0.1, deadline - time.monotonic())))
        # Log output can cut into the reply while the board boots: only a
        # complete line counts.
        if line and " id=" in line and " uid=" in line:
            return line
    return None


def parse_prov(line):
    return dict(kv.split("=", 1) for kv in line.split()[1:] if "=" in kv)


# ---- mcumgr (SMP) over serial ------------------------------------------------

def crc16_xmodem(data):
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def cbor_head(major, n):
    if n < 24:
        return bytes([major << 5 | n])
    if n < 0x100:
        return bytes([major << 5 | 24, n])
    if n < 0x10000:
        return bytes([major << 5 | 25]) + struct.pack(">H", n)
    return bytes([major << 5 | 26]) + struct.pack(">I", n)


def cbor_enc(v):
    if isinstance(v, bool):
        return b"\xf5" if v else b"\xf4"
    if isinstance(v, int):
        return cbor_head(0, v) if v >= 0 else cbor_head(1, -1 - v)
    if isinstance(v, bytes):
        return cbor_head(2, len(v)) + v
    if isinstance(v, str):
        b = v.encode()
        return cbor_head(3, len(b)) + b
    if isinstance(v, dict):
        return cbor_head(5, len(v)) + b"".join(cbor_enc(k) + cbor_enc(x) for k, x in v.items())
    raise TypeError(type(v))


def cbor_dec(b, i=0):
    ib = b[i]
    major, ai = ib >> 5, ib & 31
    i += 1
    if ai < 24:
        n = ai
    elif ai == 24:
        n, i = b[i], i + 1
    elif ai == 25:
        n, i = struct.unpack_from(">H", b, i)[0], i + 2
    elif ai == 26:
        n, i = struct.unpack_from(">I", b, i)[0], i + 4
    elif ai == 27:
        n, i = struct.unpack_from(">Q", b, i)[0], i + 8
    elif ai == 31:
        n = None  # indefinite length
    else:
        raise ValueError("bad CBOR")
    if major == 0:
        return n, i
    if major == 1:
        return -1 - n, i
    if major in (2, 3):
        v = b[i:i + n]
        return (v if major == 2 else v.decode(errors="replace")), i + n
    if major in (4, 5):
        out = [] if major == 4 else {}
        count = 0
        while (n is None and b[i] != 0xFF) or (n is not None and count < n):
            if major == 4:
                v, i = cbor_dec(b, i)
                out.append(v)
            else:
                k, i = cbor_dec(b, i)
                v, i = cbor_dec(b, i)
                out[k] = v
            count += 1
        return out, (i + 1 if n is None else i)
    if major == 7:
        return {20: False, 21: True, 22: None}.get(ai), i
    raise ValueError("bad CBOR")


class Smp:
    def __init__(self, port):
        self.port = port
        self.seq = 0

    def request(self, op, group, cmd, body, timeout=5.0):
        payload = cbor_enc(body)
        self.seq = (self.seq + 1) & 0xFF
        pkt = struct.pack(">BBHHBB", op, 0, len(payload), group, self.seq, cmd) + payload
        frame = struct.pack(">H", len(pkt) + 2) + pkt + struct.pack(">H", crc16_xmodem(pkt))
        text = base64.b64encode(frame)
        out = b""
        for k in range(0, len(text), LINE_B64):
            out += (b"\x06\x09" if k == 0 else b"\x04\x14") + text[k:k + LINE_B64] + b"\n"
        self.port.write(out)
        return self.response(timeout)

    def response(self, timeout):
        deadline = time.monotonic() + timeout
        raw = b""
        while True:
            ln = self.port.line(deadline)
            if ln is None:
                raise TimeoutError("no answer from the bootloader")
            if ln[:2] == b"\x06\x09":
                raw = base64.b64decode(ln[2:])
            elif ln[:2] == b"\x04\x14":
                raw += base64.b64decode(ln[2:])
            else:
                continue
            if len(raw) < 2 or struct.unpack(">H", raw[:2])[0] != len(raw) - 2:
                continue
            body = raw[2:]
            if crc16_xmodem(body) != 0:
                raise IOError("bad CRC from the bootloader")
            pkt = body[:-2]
            _op, _fl, ln_, _grp, _seq, _id = struct.unpack(">BBHHBB", pkt[:8])
            return cbor_dec(pkt[8:8 + ln_])[0]


def image_info(data):
    if len(data) < 32 or struct.unpack_from("<I", data, 0)[0] != IMAGE_MAGIC:
        raise SystemExit("not an MCUboot image (use app/zephyr/zephyr.signed.bin)")
    hdr_size, = struct.unpack_from("<H", data, 8)
    img_size, = struct.unpack_from("<I", data, 12)
    major, minor, rev, build = struct.unpack_from("<BBHI", data, 20)
    return hdr_size, img_size, f"{major}.{minor}.{rev}+{build}"


def upload(port_path, data):
    port = Port(str(port_path))
    try:
        smp = Smp(port)
        # Anything left in the bootloader's line buffers from the reboot: a newline flushes it.
        port.write(b"\n")
        time.sleep(0.2)
        port.read(0.1)
        off, total, t0, last = 0, len(data), time.monotonic(), -1
        while off < total:
            body = {"off": off, "data": data[off:off + CHUNK]}
            if off == 0:
                body = {"image": 0, "len": total, "off": 0, "data": data[:CHUNK]}
            for attempt in range(4):
                try:
                    rsp = smp.request(2, 1, 1, body, timeout=10.0 if off == 0 else 5.0)
                    break
                except (TimeoutError, IOError) as e:
                    if attempt == 3:
                        raise SystemExit(f"upload failed at {off}/{total}: {e}")
                    say(f"  retrying at {off}: {e}")
            if rsp.get("rc", 0) != 0:
                raise SystemExit(f"bootloader refused the image at {off}: rc={rsp.get('rc')}")
            off = rsp.get("off", off)
            pct = off * 100 // total
            if pct // 10 != last:
                last = pct // 10
                say(f"  {pct:3d}%  {off}/{total} bytes")
        say(f"  uploaded in {time.monotonic() - t0:.0f} s; resetting")
        try:
            smp.request(2, 0, 5, {}, timeout=3.0)
        except (TimeoutError, IOError):
            pass  # it may reset before answering
    finally:
        port.close()


# ---- main --------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("image", help="build dir (uses app/zephyr/zephyr.signed.bin) or a signed .bin")
    ap.add_argument("--uid", help="chip DEVICEID as in /dev/serial/by-id (when several are plugged in)")
    ap.add_argument("--force", action="store_true", help="flash even if the build's ID differs")
    a = ap.parse_args()

    src = Path(a.image)
    cfg = None
    if src.is_dir():
        cfg = src / "app" / "zephyr" / ".config"
        src = src / "app" / "zephyr" / "zephyr.signed.bin"
    if not src.is_file():
        raise SystemExit(f"no image {src} (build with MCUboot: app/sysbuild.conf)")
    data = src.read_bytes()
    _, img_size, ver = image_info(data)
    build_id = None
    if cfg and cfg.is_file():
        m = re.search(r"^CONFIG_SN_WEARABLE_ID=(\d+)", cfg.read_text(), re.M)
        build_id = m and m.group(1)
    say(f"image {src}: {len(data)} bytes, version {ver}" + (f", built for ID {build_id}" if build_id else ""))

    uid = a.uid
    boot = ports(BOOT_PAT, uid)
    if not boot:
        apps = ports(APP_PAT, uid)
        if not apps:
            raise SystemExit("no wearable on USB" + (f" with uid {uid}" if uid else ""))
        if len(apps) > 1:
            raise SystemExit("several wearables on USB: pick one with --uid\n  " +
                             "\n  ".join(p.name for p in apps))
        port = Port(str(apps[0]))
        try:
            time.sleep(0.5)
            line = ask_prov(port, 40.0)
            if not line:
                raise SystemExit("the wearable did not answer SN? (firmware too old?)")
            prov = parse_prov(line)
            uid = prov.get("uid", uid or "").upper()
            say(f"wearable {prov.get('id')} (uid {uid}, company {prov.get('company')}, "
                f"provisioned={prov.get('prov')}, fw {prov.get('fw')})")
            if build_id and prov.get("prov") != "1" and prov.get("id") != build_id and not a.force:
                raise SystemExit(f"the image is built for ID {build_id} but this board is "
                                 f"{prov.get('id')}: rebuild for it, or --force")
            reply = app_command(port, "SN BOOT", ["SN-OK", "SN-ERR"], 5.0)
        finally:
            port.close()
        if not reply or not reply.startswith("SN-OK"):
            raise SystemExit(f"the wearable did not enter its bootloader: {reply or 'no answer'}"
                             "\n(no MCUboot yet? flash build/<dir>/mcuboot + the signed app once over SWD)")
        say("in the bootloader; waiting for its USB port...")
        bport = wait_port(BOOT_PAT, uid, 20.0)
        if not bport:
            raise SystemExit("the bootloader's USB port did not appear")
    else:
        bport = boot[0]
        say(f"already in the bootloader: {bport.name}")
        uid = uid or bport.name.split(BOOT_PAT)[-1].split("-")[0]
    say(f"uploading over {bport.name}")
    upload(bport, data)

    say("waiting for the app...")
    aport = wait_port(APP_PAT, uid, 30.0)
    if not aport:
        raise SystemExit("the app's USB port did not come back: the board may still be in the "
                         "bootloader (run this again)")
    port = Port(str(aport))
    try:
        time.sleep(0.5)
        line = ask_prov(port, 60.0)
    finally:
        port.close()
    if not line:
        raise SystemExit("the app came back but did not answer SN?")
    prov = parse_prov(line)
    say(f"done: wearable {prov.get('id')} running, company {prov.get('company')}, "
        f"provisioned={prov.get('prov')}, fw {prov.get('fw')}")


if __name__ == "__main__":
    main()
