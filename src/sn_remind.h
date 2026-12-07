#pragma once
/* Reminders from the root (safenet_proto.h, "Reminders"): a nurse presses a
 * button on the dashboard and the wearable plays a recorded message. Also the
 * root's NO_VOICE during an alarm ("help has been told, no call possible").
 *
 * The wearable never connects for this. Anchors advertise sn_remind_adv_t
 * (non-connectable, every 20-30 ms) while a reminder is pending; we listen with
 * a duty-cycled passive scan, play the clip, and put its seq in our beacon's
 * remind_ack (sn_beacon_set_remind_ack()). The anchors stop when they hear it,
 * and the root reports REMINDACK from their sightings.
 *
 * Scan modes, checked every scan interval (idle) or every second (alarm):
 *   idle   window CONFIG_SN_REMIND_SCAN_WINDOW_MS every
 *          CONFIG_SN_REMIND_SCAN_INTERVAL_MS (30 ms / 4 s: about 0.75% radio
 *          time; see docs/REMINDERS.md for the current it costs)
 *   alarm  any alarm state (CANDIDATE, GRACE, LIVE, also LIVE with no link
 *          for up to 60 s): continuous (window = interval), so NO_VOICE gets
 *          through in well under a second. Entered within one idle interval
 *          (4 s) of the alarm starting; NO_VOICE only comes after the grace.
 *   call   off while sn_call is LIVE: the call needs the radio, and nothing
 *          needs saying over it
 *
 * Playing: NO_VOICE goes at once to sn_alarm_no_voice(), which ends the
 * alarm and plays it over any prompt (not during a live call: the root only
 * sends it once the call is closed). The others play only with no alarm, no link and no clip playing;
 * until then they are not acked, so the anchors keep advertising them (60 s)
 * and we pick them up again when free. A seq is played once: recent ones are
 * remembered for twice the anchors' timeout.
 *
 * Repeat: a played reminder (not NO_VOICE) plays again every
 * CONFIG_SN_REMIND_REPEAT_S (2 min) until the wearer presses green
 * (sn_remind_confirm(): "Thank you", SN_EVT_REMIND_OK in the beacon) or
 * CONFIG_SN_REMIND_REPEAT_FOR_S (15 min) passes; then the Pi tells the nurse
 * to call. Alarms, calls and other clips push a repeat back by 5 s.
 *
 * CONFIG_SN_REMINDERS=n removes all of it, including the observer role. */
#include <stdint.h>

#include <stdbool.h>

#if defined(CONFIG_SN_REMINDERS)
/* After bt_enable() and sn_beacon_start(). Returns 0 or a negative errno. */
int sn_remind_init(void);
/* Green pressed with no alarm. If a played reminder is still repeating
 * (CONFIG_SN_REMIND_REPEAT_S), stops it, says "Thank you" and raises
 * SN_EVT_REMIND_OK, then returns true. Call on the system work queue. */
bool sn_remind_confirm(void);
#else
static inline int sn_remind_init(void)
{
	return 0;
}
static inline bool sn_remind_confirm(void)
{
	return false;
}
#endif
