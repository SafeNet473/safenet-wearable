#!/usr/bin/env python3
"""Live mic level over SWD: run, then talk or clap at the board. Ctrl+C quits."""
import subprocess, os, time, array, math, sys, signal
RAW = '/tmp/mic_live.raw'
if os.path.exists(RAW): os.remove(RAW)
p = subprocess.Popen(['JLinkRTTLogger','-Device','NRF52840_XXAA','-If','SWD','-Speed','1000',
                      '-RTTChannel','1',RAW], stdin=subprocess.PIPE,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
pos = 0
try:
    while not os.path.exists(RAW): time.sleep(0.1)
    f = open(RAW, 'rb')
    print("level (dBFS, 0.25 s windows). Quiet room is about -57.")
    while True:
        time.sleep(0.25)
        d = f.read(); 
        d = d[:len(d)//2*2]
        if not d: continue
        a = array.array('h'); a.frombytes(d)
        rms = math.sqrt(sum(x*x for x in a)/len(a)); pk = max(abs(x) for x in a)
        db = 20*math.log10(max(rms,1)/32768)
        bar = '#' * max(0, int((db + 70) * 1.0))
        print(f"{db:6.1f} dB  peak {pk:5d} {bar}")
except KeyboardInterrupt:
    pass
finally:
    try: p.stdin.write(b'\n'); p.stdin.flush()
    except Exception: pass
    try: p.wait(3)
    except Exception: p.kill()
