# SafeNet wearable firmware (app/)

Firmware for the wearable PCB (board `safenet_wearable`, u-blox BMD-340 / nRF52840):
fall detection (LSM6DSO IMU + LPS33 barometer), SOS and cancel buttons, the
AT42QT1011 capacitive wear sensor, spoken prompts and the voice call.
The shared modules live in `../src`.

## Buttons

Red = SOS (header B1), green = cancel (header B2). Every press is debounced
(30 ms of steady level).

| Action | When | What happens |
|---|---|---|
| Press **red** | any time | SOS: "calling for help, press green to cancel", the call starts after 5 s unless cancelled. During a fall countdown it calls at once. |
| Press **green** | fall countdown (20 s) or SOS countdown (5 s) | Cancels on the first press, says "okay, cancelled". No call can start for the next 5 s. |
| Hold **green** 5 s | no alarm running | Calibrates "arm hanging" for the fall checks. Wear it and let the arm hang still. Says "calibrated" or "hold still with your arm down, then try again". |
| Tap **green** 3 times | no alarm running | Recalibrates the wear sensor (below). |

Tap rules: a tap is a press let go within 600 ms. Taps less than 500 ms
apart form one sequence, which is acted on 500 ms after the last tap. Exactly
3 taps run the command; 2 or 4 do nothing.

The rules also keep the commands apart:
- A hold can't count as taps, and taps can't add up to a hold: the 5 s timer
  restarts on every press and stops on every release.
- A green press during an alarm, and any green press up to 3 s after it, is
  never counted as a tap. Pressing cancel a few times can't start a
  recalibration.

## Alarm prompts and timing

Spoken clips are LC3 in flash (`src/sn_clips_data.c`, made by
`tools/make_clips.py` from Piper TTS; the texts are listed there).

| Moment | Says |
|---|---|
| Fall confirmed (20 s countdown starts) | "It looks like you fell. If you're okay, press the green button." |
| 10 s into a fall countdown | "Press green if you're okay. Otherwise I'll call for help." |
| Red pressed (5 s countdown) | "Calling for help. Press green to cancel." |
| Countdown over, or red during a fall countdown | "Calling for help now. Stay where you are." The call opens when this ends (3 s at most). |
| Green during a countdown | "Okay, cancelled." |
| The root found no usable voice link | "Help has been told, but I can't connect a call here. Someone is coming." (needs the reminders build) |

The root keeps the same countdowns (`SN_GRACE_FALL_MS`, `SN_GRACE_SOS_MS` in
common) from the first alert it receives, so it ends a moment after the
wearable. If no anchor ever links once the call is due, the wearable stays
connectable with a fast beacon for 60 s (`SN_ALARM_RELINK_S`), then goes idle.

## Wear sensor (capacitive)

The AT42QT1011 drives its output high while the electrode senses skin, which
sets "worn". It is powered from a GPIO (`SENSE_PWR`), and it learns its
"not touched" level each time it powers up. Recalibrating = cutting its power
and turning it back on.

To recalibrate:
1. Take the wearable off the wrist.
2. Tap green 3 times, then put it down. Keep hands off it.
3. 2 s later its power is off for 200 ms, back on, then 500 ms to calibrate.
4. It says "calibrated". The log shows `touch recalibrated (0): not touched`.

Whatever the sensor feels during step 3 becomes "not worn". Done while worn,
skin becomes the baseline and it will read not worn on the wrist. Recalibrate
after building or moving the electrode, or if the readings drift.

Off the skin for 30 s with no alarm (`CONFIG_SN_NOT_WORN_PROMPT_S`), it says
"please put on your wearable", and the dashboard shows it as not worn.

### Electrode

A flat spiral of magnet wire, one layer with the turns touching, glued inside
the case floor. One end is stripped and soldered to J3; the other end is left
free. It senses through the plastic floor.
- More area means more sensitivity.
- Keep the lead to J3 short and away from ground and the battery.
- The battery sits right above the floor and loads the electrode. If "worn"
  is weak, put a thin foam spacer between the spiral and the battery.
- Test with the spiral taped in place before gluing it.

## Console (USB serial)

Keys stand in for the buttons and help testing:

| Key | Does |
|---|---|
| `r` / `g` | red / green press |
| `c` | calibrate arm hanging (as holding green) |
| `w` | recalibrate the wear sensor (as 3 green taps) |
| `f` | test fall |
| `n` | play the not-worn prompt |
| `s` | status: alarm, call, anchor RSSI, TX power |
| `i` | I2C scan (expect 0x5c LPS33, 0x6a LSM6DSO) |
| `m` | IMU key registers |
| `k` | I2C 100 / 400 kHz |
| `+` / `-` / `=` | TX power up / down / back to configured |
| `x` | drop the link as a radio loss would |
| `]` / `[` | speaker 1 dB louder / quieter (until reboot) |
| `h` | speaker low-cut filter off / on |

## Build and flash

See `.claude/skills/flash-wearable-pcb/SKILL.md`. In short (NCS v3.4.1):

```
source ~/ncs/env_v3.4.1.sh
export ZEPHYR_BASE=~/ncs/v3.4.1/zephyr
cd ~/ncs/v3.4.1
west build -p always -b safenet_wearable -d ~/safenet-wearable/build/pcb<ID> ~/safenet-wearable/app -- \
  -DBOARD_ROOT=$HOME/safenet-wearable -DCONFIG_SN_COMPANY_ID=0xFFFE -DCONFIG_SN_WEARABLE_ID=<ID>
```

Flash `<build dir>/app/zephyr/zephyr.hex` over SWD with an nRF52840
DK as the J-Link (commands in the skill).

## Status

- The 3-tap recalibration builds cleanly but has not been tested on a board
  yet. The 200 ms off time and 500 ms calibration wait are estimates: if the
  first reading after a recalibration is wrong, lengthen them
  (`TOUCH_RECAL_OFF_MS`, `TOUCH_RECAL_CAL_MS` in `src/main.c`).
- Other green tap counts (2, 4) are free for future commands.
