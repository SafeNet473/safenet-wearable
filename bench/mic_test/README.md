# mic_test

Streams the wearable PCB's ICS-43434 microphone over SEGGER RTT (SWD), so you
can check and record the mic without USB or a call. Every 10 ms frame (160
samples, 16 kHz, 16-bit LE mono) goes out RTT up-channel 1; channel 0 has a
once-a-second text line with the peak level. The speaker amp is held in
shutdown.

Build and flash (from the NCS workspace, as for the wearable app):

```sh
west build -b safenet_wearable -d build/mic_test <safenet-wearable>/bench/mic_test -- -DBOARD_ROOT=<safenet-wearable>
west flash -d build/mic_test
```

Record N seconds (default 10) to a WAV and play it; needs the J-Link attached:

```sh
bench/mic_test/tools/mic_rtt.sh 10 /tmp/mic.wav
```

`tools/mic_meter.py` shows a live level meter; `tools/rtt_to_wav.py` turns a
raw RTT capture into a WAV.
