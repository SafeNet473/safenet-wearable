#!/usr/bin/env python3
"""Raw 16 kHz s16le mono (from JLinkRTTLogger channel 1) -> WAV, plus levels."""
import sys, wave, array, math
src, dst = sys.argv[1], sys.argv[2]
raw = open(src, 'rb').read()
raw = raw[:len(raw) // 2 * 2]
a = array.array('h'); a.frombytes(raw)
with wave.open(dst, 'wb') as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000); w.writeframes(raw)
if a:
    rms = math.sqrt(sum(x * x for x in a) / len(a))
    print(f"{len(a)/16000:.1f} s, peak {max(abs(x) for x in a)}, rms {rms:.0f} "
          f"({20*math.log10(max(rms,1)/32768):.1f} dBFS), DC {sum(a)/len(a):.0f}")
