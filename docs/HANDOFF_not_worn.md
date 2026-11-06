# Handoff: "Not worn" on the dashboard + Pi dashboard (2026-11-05)

Where we stopped and what comes next, so another session can pick it up.

## Goal

The wearable's capacitive touch sensor (AT42QT1010) tells whether it is worn.
"Not worn" should travel wearable -> anchor -> mesh -> root -> Pi dashboard and
show under the wearable's card once it has been off the skin for X seconds.
**Not an alert:** no push, no Twilio call, just a flag on the card.

Decisions made with the user:
- Touch = worn, no touch = not worn. Ignore the QT1010's ~60 s recalibration
  (after ~60 s of continuous touch OUT drops while still worn): the user said
  to assume the sensor works; this is not the main feature.
- Board: the **Pro Micro wearable** (w=64), QT1010 OUT on **P0.17**.
- The wearable only sends raw worn yes/no; the X-second threshold lives in the
  dashboard (`SN_NOT_WORN_S`, default 30 s).
- Start from Venki's dashboard (SafeNet473/RPI5-TWILIO, branch `integration`),
  which was working on the Pi.

## Done (Part 1: dashboard), in this commit

- `tools/safenet_dash.py`: Venki's version (Twilio calls + ntfy push via
  `sn_alert.py`, room names saved on the Pi in `safenet_names.json`), plus:
  - Venki's Pi-only fix, which is not on GitHub: open the serial port with
    `stty` (Python termios left the CP2102 at the wrong baud on the Pi 5).
  - Our `WHERE` handling (fills in a wearable's location if the dashboard
    started after its `LOC FOUND`).
  - **Worn:** parses `worn=0|1` on the root's `SIGHT` line. Card shows a yellow
    "Not worn · 45 s" pill after `--not-worn-s` / `$SN_NOT_WORN_S` (default
    30 s); the log says "not worn for 30 s" / "worn again". No `worn=` field
    (old firmware) = nothing shown; hidden when the wearable has not been
    heard for 5 s.
- `tools/sn_alert.py`: unchanged from Venki.
- `tools/sn_fake_root.py`: Venki's + `w` key toggles worn, sends `LOC FOUND`
  at start and a `WHERE` every 3 s (the dashboard flushes input on open, so a
  single LOC FOUND is lost).
- `deploy/`: Venki's systemd service, env template (+ `SN_NOT_WORN_S`) and
  README (Test 2 has two new rows for worn).

Tested on the laptop with the fake root (`--not-worn-s 6`): worn -> not worn
-> flag + log line after 6 s -> worn again. Page JS passes `node --check`.
**Not yet looked at in a browser, not yet on the Pi.**

## The Pi

- `ssh venkiyer@35.3.248.244` (campus network). Key auth: the user's laptop key
  is in `~/.ssh/authorized_keys`; another machine needs its own public key
  added there (paste it on the Pi), or the password.
- Dashboard: http://35.3.248.244:8080/ (same network only).
- `~/safenet` is **copied files, not a git checkout**: `tools/`, `deploy/`, `logs/`.
  It still runs Venki's version (no worn flag).
- Service `safenet-dash` is enabled and running **with live alerts** (calls 1
  number, …6444, + ntfy push). A real fall/SOS from the root = a real phone
  call until Acknowledge is pressed on the page.
- Settings: `/etc/safenet/safenet.env` (root-owned, has the Twilio token: never
  copy it off the Pi or commit it). `sudo` needs the password: only the user
  can restart the service.
- Last thing the user said: "ok, i have a root on it, but ..." (cut off). Ask
  what went wrong with the root on the Pi before anything else.

### Deploying this commit to the Pi (not done yet; ask the user first)

```bash
# on the Pi: back up what is there
cp -r ~/safenet/tools ~/safenet/tools.bak-2026-11-05
# from the laptop, in the repo
scp tools/safenet_dash.py tools/sn_alert.py tools/sn_fake_root.py venkiyer@35.3.248.244:safenet/tools/
scp deploy/README.md deploy/safenet.env.example venkiyer@35.3.248.244:safenet/deploy/
# on the Pi (user, needs sudo)
sudo systemctl restart safenet-dash && journalctl -u safenet-dash -n 20 --no-pager
```

Expect the startup line `Not worn: flagged after 30 s off the skin`.
To test with the fake root, stop the service first (it owns port 8080 and makes
real calls) and run the dashboard with `--no-alerts` (deploy/README.md, Test 2).

## Next steps

Work part by part and stop after each one for the user to check. Don't flash
boards without asking. Commit/push only when asked.

### Part 2: anchor nRF + root (firmware)

Add one `flags` byte (bit 0 = worn) at the end of two structs in
`safenet_proto.h`, and make every hop accept both the old and the new size, so
boards that are not reflashed keep working (worn shown as unknown):

- `sn_adv_t` 8 -> 9 bytes: `uint8_t flags; /* SN_ADV_F_WORN 0x01 */`.
  Also add `#define SN_ADV_F_TOUCH 0x02` = "this wearable has a touch sensor",
  so "no flag" and "not worn" are told apart.
- `sn_sighting_t` 6 -> 7 bytes: same `flags`, the latest of the window.
- Update the `SN_STATIC_ASSERT`s.
- `anchor_nrf/src/sn_scan.c:34`: accept `data_len == 8 || data_len == 9`
  (copy what is there into a zeroed struct); add `flags` to `struct sn_heard`
  (`sn_scan.h`).
- `anchor_nrf/src/sn_sightings.c:47`: keep `a->flags = h->flags` next to
  `event_seq`, copy it out in `sn_sightings_take()`.
- `safenet_esp/main/root.c:211`: accept `h.len == 6 || h.len == 7`
  (memset the struct, copy `h.len` bytes). Line 216: append ` worn=%u` only
  when the TOUCH bit is set, so old wearables print no `worn=`. Update the
  comment at the top of root.c (line ~34).
- The anchor ESP forwards frames by length (`anchor.c`): check it does not
  hard-code `sizeof(sn_sighting_t)`.
- Teammate copies of these headers exist (Venki's `Integrated-anchors-and-audio`
  has byte-identical copies); tell the user a proto change touches them too.

### Part 3: wearable (Pro Micro, w=64)

- `wearable/boards/promicro_nrf52840_nrf52840_uf2.overlay`: `touch0` alias on
  P0.17 (push-pull, active high, no pull; see `touch_test` for the working
  overlay). Check P0.17 is free next to the IMU wiring (VIN, GND, SDA, SCL).
- `wearable/CMakeLists.txt`: build `src/sn_touch.c`.
- `wearable/src/main.c`: `sn_touch_init()` + `sn_touch_enable()` after BT;
  on PRESS / RELEASE set `adv_mfg.flags = SN_ADV_F_TOUCH | (touched ? SN_ADV_F_WORN : 0)`
  and `bt_le_adv_update_data()` on the system work queue (same pattern as
  `alert_work_handler`; stop+start gave -EALREADY before). The manufacturer
  data is `sizeof(adv_mfg)` (line 53), so it grows to 9 bytes on its own.
- Bench test: wearable + one anchor + root on the Pi: touch / release, watch
  `SIGHT ... worn=` on the root console and the card on the dashboard.

## Other open items

- `SN_LOCATE_WAIT_S` defaults to 4 s, but the root sends `ALERTAT` ~5 s after
  the first `ALERT` (`safenet_esp/main/root.c:38`), so the first Twilio call
  usually says "probably near Anchor N". Suggest 6-7 s to Venki.
- Phone numbers are a fixed list (`TWILIO_TO` in the Pi's env file), not
  "registered people" on the dashboard.
- Not in this commit: the user's uncommitted firmware work in `anchor_nrf/`,
  `safenet_esp/` (voice-over-mesh Part A downlink test, `dl_test.c/h`) and the
  raw logs in `logs/raw/`. They exist only on the user's laptop.
