#!/usr/bin/env python3
"""Run a held-out test session: same commands on Windows, macOS and Linux.

    python eval/session.py check            is this laptop ready? (run this first)
    python eval/session.py ports            which wearables are plugged in, by USB serial
    python eval/session.py start S1         one viewer per wearable on this laptop
    python eval/session.py end S1           fetch the Pi log, score, show health

Wearables are found by their USB serial number (the chip's DEVICEID), so nobody
types COM port names, and the same eval/wearables.json works on every laptop:
a wearable that is not plugged in is simply skipped. See eval/WORKFLOW.md.
Needs Python 3.8+ and pyserial; ssh/scp only for fetching the Pi's log.
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
TOOLS = os.path.join(REPO, "tools")
RESULTS = os.path.join(REPO, "results")
CONFIG = os.path.join(HERE, "wearables.json")
EXAMPLE = os.path.join(HERE, "wearables.example.json")
BASE_PORT = 8769            # W1 -> 8770 ... W5 -> 8774, the same all week (8766 is
                            # often taken by Keysight's Communications Fabric)
FROZEN = "12a613f"          # s2-arm20: main + arm-ended-down 20 deg, from Session 2 on
                            # (Session 1 ran main: fall code = 70edb92 / a874884, 40 deg)

sys.path.insert(0, HERE)
from make_test_log import WEAR  # noqa: E402
import make_plan  # noqa: E402

# Known PCBs (from .claude/skills/flash-wearable-pcb): USB serial = DEVICEID.
PCBS = {"22645B0C88839BC1": "PCB #1, wearable id 91", "8AC3C6774FB34B27": "wearable id 92",
        "A85EC3C8FD0328C2": "wearable id 93", "ACAB733A20ECBAB7": "wearable id 94",
        "AE55CF85834342C8": "no wearable id yet"}


def load_config():
    path = CONFIG if os.path.exists(CONFIG) else EXAMPLE
    with open(path, encoding="utf-8") as f:
        return json.load(f), path


def serial_ports():
    """[(device, usb serial or '')] of every serial port, or None without pyserial."""
    try:
        from serial.tools import list_ports
    except ImportError:
        return None
    return [(p.device, (p.serial_number or "").upper()) for p in list_ports.comports()]


def find_port(entry, ports):
    if entry.get("port"):
        return entry["port"]
    want = (entry.get("usb_serial") or "").upper()
    for dev, ser in ports or []:
        if want and ser == want:
            return dev
    return None


def lan_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.255.255.255", 1))
        ip = s.getsockname()[0]
        s.close()
        return ip
    except OSError:
        return "127.0.0.1"


def pairing(session):
    """person -> wearable for a session (S0 uses Session 1's)."""
    m = WEAR["S1" if session == "S0" else session]
    return {p: m[p][0] for p in sorted(m)}


def cmd_ports(_a):
    ports = serial_ports()
    if ports is None:
        sys.exit("pyserial is missing: pip install pyserial")
    cfg, _ = load_config()
    by_ser = {(v.get("usb_serial") or "").upper(): w for w, v in cfg["wearables"].items()}
    if not ports:
        print("no serial ports: plug a wearable in (data cable, not charge-only)")
    for dev, ser in ports:
        who = by_ser.get(ser)
        print("%-24s serial %-18s %s%s" % (dev, ser or "-", PCBS.get(ser, ""),
                                           ("  -> " + who) if who else ""))


def port_free(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("0.0.0.0", port))
        return True
    except OSError:
        return False
    finally:
        s.close()


def cmd_check(a):
    ok = True

    def line(good, text, fix=""):
        nonlocal ok
        ok &= good
        print(("  ok   " if good else "  FIX  ") + text + ("" if good or not fix else "  ->  " + fix))

    print("This laptop:")
    line(sys.version_info >= (3, 8), "Python %s" % sys.version.split()[0], "install Python 3.8 or newer")
    ports = serial_ports()
    line(ports is not None, "pyserial installed", "%s -m pip install pyserial" % os.path.basename(sys.executable))
    for f in ("wearable_view.py", "fall_session.py"):
        line(os.path.exists(os.path.join(TOOLS, f)), "tools/" + f, "git pull (branch eval-tools)")
    vf = os.path.join(TOOLS, "wearable_view.py")
    line(os.path.exists(vf) and "--plan" in open(vf, encoding="utf-8").read(),
         "viewer has the trial-plan page", "git pull (branch eval-tools)")
    try:
        head = subprocess.run(["git", "-C", REPO, "log", "-1", "--format=%h %s"], capture_output=True,
                              text=True, timeout=10).stdout.strip()
        fw = subprocess.run(["git", "-C", REPO, "merge-base", "--is-ancestor", FROZEN, "HEAD"],
                            timeout=10).returncode == 0
        line(fw, "repo at %s (contains frozen firmware %s)" % (head, FROZEN), "git fetch; git switch eval-tools")
    except (OSError, subprocess.SubprocessError):
        line(False, "git not found", "only needed for this check")
    cfg, path = load_config()
    line(path == CONFIG, "config " + os.path.relpath(path, REPO),
         "copy eval/wearables.example.json to eval/wearables.json and fill it in")
    print("\nWearables (plug in the ones this laptop runs):")
    for w, v in sorted(cfg["wearables"].items()):
        dev = find_port(v, ports)
        ser = v.get("usb_serial") or ""
        if not ser and not v.get("port"):
            print("  -    %s: no usb_serial in the config yet" % w)
            continue
        state = ("plugged in on " + dev) if dev else "not plugged in here"
        mid = v.get("mesh_id")
        print("  %s %s: %s, mesh id %s, web port %d%s" % (
            "ok  " if dev else "-   ", w, state, mid if mid else "MISSING", BASE_PORT + int(w[1:]),
            "" if port_free(BASE_PORT + int(w[1:])) else " (in use: a viewer already running?)"))
    print("\nNetwork: phones open http://%s:<web port>  (same Wi-Fi; campus Wi-Fi may block it: use a hotspot)"
          % lan_ip())
    pi = cfg.get("pi", {})
    if a.pi and pi.get("host"):
        target = "%s@%s" % (pi.get("user"), pi["host"])
        if not shutil.which("ssh"):
            line(False, "ssh", "install OpenSSH, or copy walk_*.log by hand")
        else:
            r = subprocess.run(["ssh", "-o", "ConnectTimeout=6", "-o", "BatchMode=yes", target, "true"],
                               capture_output=True, text=True)
            line(r.returncode == 0, "ssh to the Pi (%s)" % target,
                 "same network? key set up? see WORKFLOW.md (or copy walk_*.log by hand)")
    else:
        print("  (add --pi to also test ssh to the Pi)")
    print("\n" + ("Ready." if ok else "Fix the lines marked FIX, then run this again."))
    return 0 if ok else 1


def cmd_start(a):
    session = a.session.upper()
    ports = serial_ports()
    if ports is None:
        sys.exit("pyserial is missing: pip install pyserial")
    cfg, _ = load_config()
    only = {x.strip().upper() for x in a.only.split(",")} if a.only else None
    sdir = os.path.join(RESULTS, session)
    os.makedirs(sdir, exist_ok=True)
    ip = lan_ip()
    jobs = []
    print("Session %s on this laptop:" % session)
    for person, w in pairing(session).items():
        if only and w not in only:
            continue
        entry = cfg["wearables"].get(w, {})
        dev = find_port(entry, ports)
        if not dev:
            print("  %s wears %s: not plugged in here, skipped" % (person, w))
            continue
        http = BASE_PORT + int(w[1:])
        log = os.path.join(sdir, "%s_%s_%s.log" % (session, w, person))
        plan = None
        if session != "S3":   # S3 is the normal-wear day: no trial plan, just the log
            plan = os.path.join(sdir, "plan_%s_%s.json" % (session, person))
            sys.argv = ["make_plan", session, person, plan] + (["nofall"] if a.no_falls else [])
            make_plan.main()
        cmd = [sys.executable, os.path.join(TOOLS, "wearable_view.py"), "-p", dev, "-g", log,
               "--http", str(http), "--no-open"] + (["--plan", plan] if plan else []) + \
            ([] if a.local else ["--lan"])
        out = open(os.path.join(sdir, "viewer_%s.out" % w), "a", encoding="utf-8")
        print("  %s wears %s on %s:  http://%s:%d" % (person, w, dev, ip if not a.local else "127.0.0.1", http))
        if a.dry_run:
            print("     " + " ".join(cmd))
            continue
        jobs.append((w, subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT, cwd=REPO), out))
    if a.dry_run or not jobs:
        return 0
    if a.open:
        import webbrowser
        for w, _, _ in jobs:
            webbrowser.open("http://127.0.0.1:%d/" % (BASE_PORT + int(w[1:])))
    print("\nPer wearable, on USB: power-cycle and check the boot line (600 mg / 20 cm), calibrate,")
    print("check the angle tile (<10 deg standing, <25 deg walking), fill in its Setup row.")
    print("Keep this window open. Ctrl-C stops all viewers. At the end: python eval/session.py end %s"
          % session)
    try:
        while jobs:
            time.sleep(2)
            for job in list(jobs):
                w, p, out = job
                if p.poll() is not None:
                    print("!! viewer for %s stopped (exit %s): see results/%s/viewer_%s.out"
                          % (w, p.returncode, session, w))
                    jobs.remove(job)
    except KeyboardInterrupt:
        print("\nstopping viewers")
        for w, p, out in jobs:
            p.terminate()
    return 0


def cmd_end(a):
    session = a.session.upper()
    cfg, _ = load_config()
    sdir = os.path.join(RESULTS, session)
    pi = cfg.get("pi", {})
    if not a.no_pi and pi.get("host"):
        target = "%s@%s" % (pi.get("user"), pi["host"])
        if not shutil.which("ssh"):
            print("ssh not found: copy the Pi's walk_*.log into %s by hand" % sdir)
        else:
            print("Fetching today's dashboard logs from %s ..." % target)
            r = subprocess.run(["ssh", "-o", "ConnectTimeout=8", "-o", "BatchMode=yes", target,
                                "find %s -name 'walk_*.log' -mtime -1" % pi.get("log_dir", "~/safenet/logs/raw")],
                               capture_output=True, text=True)
            files = [f for f in r.stdout.split() if f.endswith(".log")]
            if r.returncode != 0 or not files:
                print("  could not fetch (%s): delivery will be blank; copy walk_*.log into %s by hand"
                      % ((r.stderr.strip().splitlines() or ["no recent walk_*.log"])[-1], sdir))
            for f in files:
                subprocess.run(["scp", "-q", "-o", "ConnectTimeout=8", "%s:%s" % (target, f), sdir + os.sep])
                print("  copied " + os.path.basename(f))
    r = subprocess.run([sys.executable, os.path.join(HERE, "fill_results.py"), RESULTS,
                        "--config", CONFIG if os.path.exists(CONFIG) else EXAMPLE])
    print("\nSession files in results/%s: %s_results.csv, %s_unmatched.csv, %s_health.txt"
          % (session, session, session, session))
    return r.returncode


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check", help="is this laptop ready?")
    c.add_argument("--pi", action="store_true", help="also test ssh to the Pi")
    sub.add_parser("ports", help="list serial ports and which wearable each is")
    s = sub.add_parser("start", help="start the viewers for a session")
    s.add_argument("session", choices=["S0", "S1", "S2", "S3", "s0", "s1", "s2", "s3"])
    s.add_argument("--only", help="only these wearables, e.g. W1,W2")
    s.add_argument("--local", action="store_true", help="no phone access (this computer only)")
    s.add_argument("--open", action="store_true", help="open each viewer in the browser here")
    s.add_argument("--dry-run", action="store_true", help="show what would start, start nothing")
    s.add_argument("--no-falls", action="store_true", help="S0 only: practice with everyday moves, no falls")
    e = sub.add_parser("end", help="fetch the Pi log, score, show health")
    e.add_argument("session", choices=["S0", "S1", "S2", "S3", "s0", "s1", "s2", "s3"])
    e.add_argument("--no-pi", action="store_true", help="don't fetch from the Pi")
    a = ap.parse_args()
    sys.exit({"check": cmd_check, "ports": cmd_ports, "start": cmd_start, "end": cmd_end}[a.cmd](a) or 0)


if __name__ == "__main__":
    main()
