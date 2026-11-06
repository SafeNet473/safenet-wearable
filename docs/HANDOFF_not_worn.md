# Handoff: "worn" on the dashboard + Pi dashboard (2026-11-05, evening)

Where we stopped and what comes next.

## Status: working end to end on the bench

Wearable touch sensor -> anchor -> mesh -> root -> Pi dashboard. Seen on the
Pi at 20:03:

```
SN t=165.1 SIGHT w=64 a=3 avg=-63 max=-60 n=6 seq=170 worn=1
SN t=166.0 HELLO mac=04:b2:47:54:bd:2c a=3 layer=2 rssi=-51 q=0 up=162 uok=80 ubad=9
```

**Not yet seen: `worn=0`.** The wearable said "worn at boot" and never printed
a touch change while we watched. Next thing to check: let go of the pad and look
for `touch: NOT worn` on the wearable's console and `worn=0` on the root. If it
never changes, check the QT1010 wiring (OUT -> P0.17, VDD, GND); an unwired
P0.17 floats and can read high.

## Decisions (with Yagho)

- Touch = worn, no touch = not worn. Ignore the QT1010's ~60 s recalibration
  (after ~60 s of continuous touch OUT drops while still worn).
- Shown on the dashboard only. Never an alert: no push, no Twilio call.
- **The advertisement stays 8 bytes.** The worn state rides in the top bits of
  `sn_adv_t.event_kind`; the kind of the last event is the low nibble.

## How it works (this commit)

`safenet_proto.h`:
- `SN_EVT_KIND_MASK 0x0F`, `SN_WEAR_F_TOUCH 0x40` (has a touch sensor),
  `SN_WEAR_F_WORN 0x80` (touched), `SN_WEAR_F_MASK`.
- `sn_sighting_t` gets `uint8_t flags` (6 -> 7 bytes).

Wearable (`wearable/`, Pro Micro only):
- `boards/promicro_nrf52840_nrf52840_uf2.overlay`: `touch0` alias on P0.17.
- `src/main.c`: `sn_touch` (already in the repo) on `touch0`. Each press /
  release sets `wear_flags` and updates the advertisement in place; console
  `touch: worn` / `touch: NOT worn`. Boards without `touch0` (the 5340 DK)
  send no flags, as before.
- `CMakeLists.txt`: builds `src/sn_touch.c`.

Anchor nRF (`anchor_nrf/`):
- `sn_scan.c`: `event_kind & SN_EVT_KIND_MASK` for alerts, the top bits as
  `flags`; `sn_sightings.c` keeps the latest flags per window and sends them.

Root (`safenet_esp/main/root.c`):
- Accepts 6- or 7-byte sightings; prints ` worn=0|1` on `SIGHT` only when
  `SN_WEAR_F_TOUCH` is set.
- Masks the alert kind, so an anchor on older firmware that forwards
  `0x81` still reads as FALL.
- The anchor ESP forwards by length: **no reflash needed** for it.

Dashboard (`tools/safenet_dash.py`):
- Parses `worn=`. Wearable card: row "Worn" under State: green `worn`, or
  `not worn · m:ss` counting from when it came off, yellow, red after
  `SN_NOT_WORN_S` (default 30 s) when the log also gets "not worn for 30 s".
  No `worn=` (no sensor / old firmware) = no row; "—" when not heard for 5 s.
- `tools/sn_fake_root.py`: `w` + Enter toggles worn (test without hardware).

## Boards as flashed today (from this code)

| Board | Firmware |
|---|---|
| Wearable: nice!nano `83D652CF9D655BBB`, ID 64, QT1010 on P0.17 | this commit, `wearable/` for `promicro_nrf52840/nrf52840/uf2` |
| Anchor nRF: nice!nano `AF5F9B92C347537D`, **ID 3** | this commit, `-DCONFIG_SN_ANCHOR_ID=3` |
| Anchor ESP `04:b2:47:54:bd:2c` | `064926a` (no change needed) built with root MAC `b0:3f:d3:51:9c:e0` |
| Root ESP `b0:3f:d3:51:9c:e0` (on the Pi) | this commit, `CONFIG_SN_ROOT_MAC="b0:3f:d3:51:9c:e0"` |

Notes:
- The repo's `safenet_esp/sdkconfig` says root `20:50:0d:d9:d3:90`. For the root
  on the Pi, build with the MAC above (copy sdkconfig, change
  `CONFIG_SN_ROOT_MAC`, `idf.py -B build_9ce0 -D SDKCONFIG=<copy> build`).
  Root and anchors must be built with the same root MAC.
- Every **anchor nRF** needs this firmware to pass `worn` on (older ones
  send 6-byte sightings: no worn row). Other anchor nRFs on hand: `36C0…`
  (built as ID 2 before).
- Flash ESPs at `-b 115200` (`…bd:2c` has an unreliable serial link).
- nice!nano anchors: take the ESP 3V3 -> B+ wire off before plugging the
  nRF's USB; double-tap reset for the NICENANO drive; copy `zephyr.uf2`.
- Building in `safenet/`: `source ~/ncs/env_v3.4.1.sh; export ZEPHYR_BASE=~/ncs/v3.4.1/zephyr`.

## The Pi

- `ssh venkiyer@35.3.248.244` (campus network); add your public key to
  `~/.ssh/authorized_keys` on the Pi, or use the password.
- Dashboard: http://35.3.248.244:8080/ (same network only).
- `~/safenet` there is **copied files, not git**. It now runs this commit's
  `tools/` (copied 2026-11-05 ~20:10). Venki's previous version:
  `~/safenet/tools.bak-2026-11-05`, `~/safenet/deploy.bak-2026-11-05`.
- Service `safenet-dash` runs **with live alerts** (calls 1 number + ntfy push):
  a real fall/SOS = a real phone call until Acknowledge is pressed.
- Update without sudo: `scp tools/*.py venkiyer@35.3.248.244:safenet/tools/`, then on
  the Pi `kill $(systemctl show -p MainPID --value safenet-dash)`; systemd
  restarts it with the new code in ~5 s (`Restart=always`).
- Settings: `/etc/safenet/safenet.env` (root-owned, has the Twilio token:
  never copy it off the Pi or commit it). `SN_NOT_WORN_S` can go there.
- The dashboard opens the port with `stty` (Venki's fix: Python termios left the
  CP2102 at the wrong baud on the Pi 5).

## Next steps

1. Confirm `worn=0` and the timer (see Status).
2. Reflash any other anchor nRF that will be used with this firmware (unique
   IDs).
3. Open items for Venki: `SN_LOCATE_WAIT_S` default 4 s is shorter than the
   root's ~5 s `ALERTAT`, so the first call usually says "probably near";
   use 6-7 s. Phone numbers are a fixed list (`TWILIO_TO`), not registered on
   the dashboard.
