#!/usr/bin/env python3
"""Recorded wearable messages: audio files -> LC3 -> wearable/src/sn_clips_data.c.

Each clip is trimmed of leading and trailing silence, resampled to 16 kHz mono,
peak-normalised to --peak-db, then LC3-encoded (10 ms frames, --octets bytes
each) with liblc3, as the calls are. The C file holds one frame array per clip
and the table sn_clips.c plays from; clips not given stay empty (-ENOENT).

Input is anything ffmpeg reads, or Soham's raw 8-bit 16 kHz .pcm files
(LE_Audio audio_message branch, samples/gpio_announcement/src).

  python3 tools/make_clips.py --lc3 .voice-build/liblc3.so \\
      fall=fall.wav not_worn=not_worn.wav

The clips in the repo were made 2026-12-05 with Piper (en_US-lessac-medium,
--length-scale 1.1), in enum order (sn_clips.h):
  fall            "It looks like you fell. If you're okay, press the green button."
  sos             "Calling for help. Press green to cancel."
  cancelled       "Okay, cancelled."
  not_worn        "Please put on your wearable."
  calibrated      "Calibrated."
  calib_failed    "Hold still with your arm down, then try again."
  fall_remind     "Press green if you're okay. Otherwise I'll call for help."
  calling         "Calling for help now. Stay where you are."
  no_voice        "Help has been told, but I can't connect a call here. Someone is coming."
  remind_meds     "Reminder: it's time to take your medicine. Press green when you've taken it."
  remind_phone    "Please check your phone. Your family is trying to reach you. Press green when you've seen this."
  remind_station  "Please come to the nurse station. Press green to let us know you're coming."
  remind_ok       "Thank you."
  remind_water    "Reminder: it's time to drink some water. Press green when you've had some."
  no_anchor       "I couldn't call for help. Sending a message through your phone."
                  (2026-12-08, added with --merge: the 14 above are unchanged)
(The three reminders gained "press green" on 2026-12-05 evening: they repeat
until the wearer confirms, sn_remind.c.)
--merge keeps every clip already in --out and replaces or adds only the ones
given, so one new message doesn't re-encode (and change) all the others.
For example, per clip:
  echo "$TEXT" | piper -m en_US-lessac-medium.onnx --length-scale 1.1 -f fall.wav
"""

import argparse
import ctypes
import os
import struct
import subprocess
import sys

RATE, FRAME_US, PCM_N = 16000, 10000, 160
NAMES = {"fall": "SN_CLIP_FALL_PROMPT", "sos": "SN_CLIP_SOS_PROMPT",
         "cancelled": "SN_CLIP_CANCELLED", "not_worn": "SN_CLIP_NOT_WORN",
         "calibrated": "SN_CLIP_CALIBRATED", "calib_failed": "SN_CLIP_CALIB_FAILED",
         "fall_remind": "SN_CLIP_FALL_REMIND", "calling": "SN_CLIP_CALLING",
         "no_voice": "SN_CLIP_NO_VOICE", "remind_meds": "SN_CLIP_REMIND_MEDS",
         "remind_phone": "SN_CLIP_REMIND_PHONE", "remind_station": "SN_CLIP_REMIND_STATION",
         "remind_ok": "SN_CLIP_REMIND_OK", "remind_water": "SN_CLIP_REMIND_WATER",
         "no_anchor": "SN_CLIP_NO_ANCHOR"}
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "sn_clips_data.c")


def pcm16(path, peak_db):
    """16 kHz mono s16le samples, silence trimmed, peak at peak_db dBFS."""
    src = ["-f", "s8", "-ar", "16000", "-ac", "1"] if path.endswith(".pcm") else []
    trim = ("silenceremove=start_periods=1:start_threshold=-50dB,areverse,"
            "silenceremove=start_periods=1:start_threshold=-50dB,areverse")
    raw = subprocess.run(["ffmpeg", "-v", "error", *src, "-i", path, "-af", trim,
                          "-ar", str(RATE), "-ac", "1", "-f", "s16le", "-"],
                         check=True, capture_output=True).stdout
    x = list(struct.unpack(f"<{len(raw) // 2}h", raw))
    peak = max(1, max(abs(v) for v in x))
    g = 32767 * 10 ** (peak_db / 20) / peak
    return [max(-32768, min(32767, round(v * g))) for v in x]


def encode(lib, x, octets):
    lib.lc3_encoder_size.restype = ctypes.c_uint
    lib.lc3_setup_encoder.restype = ctypes.c_void_p
    lib.lc3_setup_encoder.argtypes = [ctypes.c_int] * 3 + [ctypes.c_void_p]
    lib.lc3_encode.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int,
                               ctypes.c_int, ctypes.c_void_p]
    mem = ctypes.create_string_buffer(lib.lc3_encoder_size(FRAME_US, RATE))
    enc = lib.lc3_setup_encoder(FRAME_US, RATE, 0, mem)
    x = x + [0] * (-len(x) % PCM_N + PCM_N)  # whole frames, then one of silence to flush
    frames = []
    for i in range(0, len(x), PCM_N):
        out = ctypes.create_string_buffer(octets)
        lib.lc3_encode(enc, 0, struct.pack(f"<{PCM_N}h", *x[i:i + PCM_N]), 1, octets, out)
        frames.append(out.raw)
    return frames


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--lc3", required=True, help="liblc3.so (see tools/sn_pc_call.py)")
    ap.add_argument("--octets", type=int, default=40, help="LC3 bytes per 10 ms frame")
    ap.add_argument("--peak-db", type=float, default=-1.0, help="peak level, dBFS")
    ap.add_argument("--out", default=OUT)
    ap.add_argument("--merge", action="store_true",
                    help="keep the clips already in --out, replace or add only the ones given")
    ap.add_argument("clips", nargs="+", metavar="NAME=FILE", help=f"NAME is one of {', '.join(NAMES)}")
    args = ap.parse_args()
    lib = ctypes.CDLL(args.lc3)

    blocks, table = {}, {}
    if args.merge:
        import re
        old = open(args.out).read()
        for m in re.finditer(r"/\* (\w+): [^\n]*\*/\nstatic const uint8_t clip_\w+\[\d+\] = \{.*?\n\};\n", old, re.S):
            blocks[m.group(1)] = m.group(0)
        for m in re.finditer(r"^\t\[(\w+)\] = \{clip_(\w+), .*$", old, re.M):
            table[m.group(2)] = m.group(0)
        assert blocks.keys() == table.keys(), "can't parse " + args.out
    for spec in args.clips:
        name, _, path = spec.partition("=")
        if name not in NAMES or not path:
            sys.exit(f"bad clip {spec!r}: use NAME=FILE with NAME in {', '.join(NAMES)}")
        frames = encode(lib, pcm16(path, args.peak_db), args.octets)
        data = b"".join(frames)
        rows = [", ".join(f"0x{b:02x}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
        blocks[name] = (f"/* {name}: {os.path.basename(path)}, {len(frames) * 10} ms */\n"
                    f"static const uint8_t clip_{name}[{len(data)}] = {{\n\t"
                    + ",\n\t".join(rows) + ",\n};\n")
        table[name] = f"\t[{NAMES[name]}] = {{clip_{name}, {len(frames)}, {args.octets}}},"
        print(f"{name}: {len(frames) * 10} ms, {len(data)} bytes")

    with open(args.out, "w") as f:
        f.write("/* Generated by tools/make_clips.py: don't edit. LC3, 16 kHz, 10 ms frames. */\n"
                "#include <stdint.h>\n\n#include \"sn_clips.h\"\n\n")
        order = [n for n in NAMES if n in blocks]  # enum order
        f.write("\n".join(blocks[n] for n in order))
        f.write("\nconst struct sn_clip_data sn_clip_data[SN_CLIP_COUNT] = {\n"
                + "\n".join(table[n] for n in order) + "\n};\n")
    print("wrote", os.path.relpath(args.out))


if __name__ == "__main__":
    main()
