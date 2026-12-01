#!/bin/bash
# Record the wearable's mic over SWD for N seconds (default 10), write a WAV,
# print levels, and play it. Needs the J-Link attached and mic_test flashed.
set -e
SECS=${1:-10}
OUT=${2:-/tmp/mic.wav}
RAW=${OUT%.wav}.raw
# The logger quits on a keypress: send one after SECS (SIGTERM via timeout was
# not reliable), with a hard kill as the backstop.
(sleep "$SECS"; echo) | timeout -s KILL $((SECS+5)) JLinkRTTLogger -Device NRF52840_XXAA -If SWD -Speed 1000 -RTTChannel 1 "$RAW" >/dev/null 2>&1 || true
python3 "$(dirname "$0")/rtt_to_wav.py" "$RAW" "$OUT"
command -v aplay >/dev/null && aplay -q "$OUT" || echo "wrote $OUT"
