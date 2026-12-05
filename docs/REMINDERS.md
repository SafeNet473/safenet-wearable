# Reminders: root to wearable without a connection

A nurse presses a button on the dashboard. The wearable plays a recorded
reminder:

| id | Clip | |
|---|---|---|
| 1 | REMIND_MEDS | "Reminder: it's time to take your medicine." |
| 2 | REMIND_PHONE | "Please check your phone. Your family is trying to reach you." |
| 3 | REMIND_STATION | "Please come to the nurse station." |
| 16 | NO_VOICE | The root's call manager uses this during an alarm when no link is good enough for voice. It goes to `sn_alarm_no_voice()`. |

Code: `src/sn_remind.{c,h}` here, `nrf/src/sn_remind.c` and `esp/main/anchor.c`
in safenet-anchor, `main/sn_remind*.c` in safenet-root, and the wire formats in
safenet-common `safenet_proto.h` (section "Reminders").

## Design

```
Pi  --"remind <wid> <id>"-->  root  --SN_T_CMD {wid,id,seq}, reliable, to EVERY anchor-->
anchor ESP --UART--> anchor nRF: non-connectable advert every 20-30 ms, up to 60 s
wearable: duty-cycled passive scan --> plays the clip --> beacon remind_ack = seq
anchors hear remind_ack: they stop advertising, and their SIGHTING carries it
root: SIGHTING remind_ack == seq --> "REMINDACK"; nothing in 60 s --> "REMINDFAIL"
```

- **Every anchor** gets the command, so a wrong location costs nothing. Anchors
  are mains powered and few.
- **seq** is a global 8-bit counter on the root. It starts at a random value at
  boot, never uses 0 (0 means "none"), and skips the wearable's current
  remind_ack, so an old ack can never confirm a new reminder.
- **Anchor advertisement** (`sn_remind_adv_t`): manufacturer data, the only AD
  structure of an ADV_NONCONN_IND:
  `company LE16 | 'R' | {wid, id, seq} x n`, with n = 1 to 8. It holds every
  pending reminder, one per wearable. A newer reminder for the same wearable
  replaces the older one, and the root reports the older one as REMINDFAIL.
  Its length (3 + 3n) is never 8, which is how it differs from a wearable
  beacon. This matters because 'R' (82) is also a valid wearable ID.
- **The ack is in the beacon.** `sn_adv_t` was full (8 bytes). Its `conn_cnt`
  (u16) was not read by anything, and wearables left it at 0. It is now
  `remind_ack` (u8) and `rsv` (u8, 0), so the beacon is still 8 bytes:

  | Byte | 0-1 | 2 | 3 | 4 | 5-6 | 7 |
  |---|---|---|---|---|---|---|
  | Field | company | wearable_id | **remind_ack** | rsv | event_seq | event_kind |

  Older anchors don't look at bytes 3-4. Android's `SnAdvert` still accepts the
  6 bytes after the company: its `connCount` now reads as `remind_ack`
  (low byte), which nothing uses.
- **Sighting**: `sn_sighting_t` is now 11 bytes, with `remind_ack` appended.
  Roots read the bytes they know, so an old root ignores the new byte, and a new
  root reads 0 from an old anchor.

### Wearable scan

| State | Scan |
|---|---|
| Alarm IDLE | Window `CONFIG_SN_REMIND_SCAN_WINDOW_MS` (30) every `CONFIG_SN_REMIND_SCAN_INTERVAL_MS` (4000) |
| Any alarm (CANDIDATE, GRACE, LIVE, also LIVE with no link) | Continuous, so NO_VOICE gets through in well under a second |
| Call LIVE | Off. The CIS needs the radio. |

The mode is re-checked once per idle interval, or every second during an
alarm. The anchors already scan continuously during a CIS on the same
controller, so scanning during GRACE probing is a known-good combination.

**Why the controller's own duty cycle, and not a timer that starts and stops a
scan.** Both give the same radio time (window / interval = 0.75 %). The
SoftDevice Controller releases the radio and the HFXO between the windows of a
duty-cycled scan. A timer would add two CPU wake-ups and two synchronous HCI
commands every period. With the controller's duty cycle, the CPU wakes only for
advertisements received inside a window.

**The scan callback must stay cheap.** In a hospital it runs for every BLE
advertisement heard in a window. It returns after at most 6 byte compares unless
the advert is our company's reminder, and only an entry with our own ID reaches
the work queue.

**Playing rules.**
- id 16 goes straight to `sn_alarm_no_voice()`, except during a live call.
- Ids 1-3 play only when there is no alarm, no link and no clip playing.
- Until a reminder plays, it is not acked, so the anchors keep advertising it
  and the wearable retries.
- A seq plays once. The last 8 seqs are remembered for 120 s.
- A clip that is not stored (`-ENOENT`) is still acked, so the radio path can be
  tested without the audio.

**Coexistence.**
- `CONFIG_SN_REMINDERS` selects `BT_OBSERVER` and `BT_SCAN_WITH_IDENTITY`.
- Without `BT_SCAN_WITH_IDENTITY`, a scan started while the beacon is off
  (during a call) sets a private random address. The beacon then cannot restart
  on its identity address while the scan runs: Zephyr's set-random-address call
  is refused while scanning, and anchors connect to the identity address.
  The anchor sets the same option for the same reason.
- The beacon stays non-connectable outside alarms. Nothing here connects.

**RAM and flash** (PCB, ID 91):

| Build | Flash | RAM |
|---|---|---|
| Without reminders | 458,108 B | 200,852 B |
| With `CONFIG_SN_REMINDERS=y` | 476,292 B (+18 kB, mostly the controller's scanner) | 201,876 B (+1.0 kB) |

`CONFIG_SN_REMINDERS=n` builds the same image as before, apart from 48 B.

## Expected average current

The board runs REG1 on the LDO (see `HIGH_SLEEP.md` section 7). In LDO mode the
chip draws its core current straight from VDD.

| Item | Value | Source |
|---|---|---|
| RX, 1 Mbps, whole system | 6.26 mA with DC/DC at 3 V | nRF52840 PS, I_RADIO_RX. Older revisions said 4.6 mA. |
| RX in LDO mode | about 10-12 mA (estimate) | The PS gives no 52840 LDO figure. The DC/DC figure scaled by about 1.6-2x, the usual LDO/DC-DC ratio at 3 V. |
| Per window overhead | about 0.5 ms at about 5 mA, 2.5 uC | HFXO start (~0.36 ms), radio ramp-up (40-140 us), controller and CPU wake |
| Adverts from other devices | about 1 uA | Example: 50 devices at 100 ms gives about 15 reports per window, at about 60 us of CPU each |

Average added current = (I_RX x window + overhead) / interval:

| Window / interval | I_RX 6.3 mA | I_RX 11 mA (LDO estimate) |
|---|---|---|
| 30 ms / 4 s (default) | 48 uA | **83 uA** |
| 30 ms / 8 s (fallback) | 24 uA | 42 uA |
| 20 ms / 4 s | 32 uA | 56 uA |

The default may be over the 50-60 uA budget if the LDO RX current is as high as
estimated. Only the measurement below decides. During an alarm the continuous
scan costs about 10 mA, but an alarm also powers the audio path, so it is not
idle power.

## Measuring it (PPK2 or DMM)

1. **Setup as in HIGH_SLEEP section 7.**
   - 4.2 V bench supply on VBAT (J2), USB unplugged, /CE (P1.10) driven high.
   - DM34461A in series on the 100 mA range, NPLC 10, means over 70 s.
   - Or a PPK2 in source mode at 4.2 V.
   - Same wearable, same worn state, sensor on the same surface.
2. **Two builds with the same ID**, differing only in the reminders option:
   ```
   west build -p always -b safenet_wearable -d build/rem_y app -- -DBOARD_ROOT=$PWD \
     -DCONFIG_SN_COMPANY_ID=0xFFFE -DCONFIG_SN_WEARABLE_ID=91
   west build -p always -b safenet_wearable -d build/rem_n app -- -DBOARD_ROOT=$PWD \
     -DCONFIG_SN_COMPANY_ID=0xFFFE -DCONFIG_SN_WEARABLE_ID=91 -DCONFIG_SN_REMINDERS=n
   ```
3. **Measure each 3 times, alternating** n, y, n, y, n, y. Before each run, wait
   30 s after boot, then record the mean. No anchor may be advertising a
   reminder (no `remind` sent in the last 60 s).
4. **On the PPK2**, at 100 kS/s for a few seconds of the y build, check that:
   - the 30 ms plateaus come every 4 s (proof of the duty cycle);
   - their height is the real RX current in LDO mode. Put it in the table
     above.
5. **Worst case:** repeat the y build while an anchor advertises a reminder for
   another wearable ID. Our callback then runs for every one of its adverts in
   each window.
6. **Acceptance:** the mean of y minus the mean of n must be 60 uA or less.
   - If it is more, rebuild with `-DCONFIG_SN_REMIND_SCAN_INTERVAL_MS=8000`,
     which halves the cost, and measure again.
   - If 8 s is still too much, try a 20 ms window. It catches an advert about
     80 % of the time instead of nearly always.
   - Record the numbers in a table here.

Turning reminders off: `CONFIG_SN_REMINDERS=n`. It removes the scan and the
observer role. The beacon's remind_ack stays 0, and the root reports REMINDFAIL
after 60 s for reminders to that wearable.

## Latency

- **Idle, worst case:** one scan interval (4 s), plus the mesh path from the
  root to the anchors (under 1 s), plus about 0.5 s for the anchor to start
  advertising.
  - Anchor advert events are 20-30 ms apart, so a 30 ms window holds one unless
    a packet is lost (Wi-Fi next to the anchor, the anchor's own scan, a
    collision).
  - Each window that misses adds 4 s.
  - The 60 s anchor timeout allows about 15 windows.
- **Ack back to the root:** the beacon (200 ms), plus the anchor's sighting
  window (1 s), plus the mesh. About 1.5 s.
- **Reminder to REMINDACK:** typically 2-6 s, worst case around 10 s.
- **During an alarm (NO_VOICE):**
  - The scan is continuous, so the wearable hears it within tens of
    milliseconds of the anchor starting to advertise.
  - The scan switches to continuous within one idle interval (4 s) of the
    alarm starting, which is well before any NO_VOICE.
- **Busy (an alarm, a link, or a clip playing):** a reminder waits. It plays
  within one interval after the wearable is free, as long as the anchors' 60 s
  have not run out. If they have, the root has already reported REMINDFAIL.
