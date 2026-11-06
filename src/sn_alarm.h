#pragma once
/* The wearable's alarm: everything between a fall or button press and a call.
 * Calls sn_clips.h, sn_beacon.h and sn_call.h; called from main.c's fall and
 * button callbacks. Safe from any thread (work runs on the system work queue).
 *
 *   IDLE       beacon slow, not connectable, audio off
 *   CANDIDATE  classifier said FALL, checks still running. Silent: fast beacon,
 *              audio powered. A rejection goes back to IDLE unheard.
 *   GRACE      fall confirmed (SN_GRACE_FALL_MS) or red (SN_GRACE_SOS_MS).
 *              Clip playing, connectable, mic off. An anchor may connect and
 *              probe. Green cancels. Red during a fall's grace goes straight to
 *              LIVE.
 *   LIVE       grace ran out: sn_call_go_live(), now or when a link arrives.
 *              Buttons do nothing. A lost link keeps it connectable with a fast
 *              beacon for SN_ALARM_RELINK_S; SN_CALL_ENDED returns to IDLE.
 *
 * Green cancels: sn_beacon_event(SN_EVT_CANCEL), sn_call_reset(), clip stopped,
 * not connectable, IDLE. The dropped link and the beacon both reach the root.
 *
 * The fall detector is paused from GRACE until IDLE: a second fall adds nothing
 * and a call needs the CPU. That also covers SN_FALL_REPEAT_S during the alarm.
 *
 * First version: buttons only, with no fall entry points and no clips, so the
 * grace period is silent. Falls and clips need no change to the rest of the path. */
#include <stdint.h>

#include "sn_call.h"

/* Give up answering a lost link after this long. Starting value. */
#define SN_ALARM_RELINK_S 60

enum sn_alarm_state {
	SN_ALARM_IDLE      = 0,
	SN_ALARM_CANDIDATE = 1,
	SN_ALARM_GRACE     = 2,
	SN_ALARM_LIVE      = 3,
};

/* Call before sn_call_init(), whose state callback must be
 * sn_alarm_call_state_cb(). Returns 0 or a negative errno. */
int sn_alarm_init(void);
sn_call_state_cb_t sn_alarm_call_state_cb(void);

/* From struct fall_task_cbs. fall_rejected is a new callback for a candidate
 * that failed its checks. */
void sn_alarm_fall_candidate(void);
void sn_alarm_fall_rejected(void);
void sn_alarm_fall_confirmed(void);

/* One press each. Setup sequences, when they exist, are handled before these. */
void sn_alarm_red_pressed(void);
void sn_alarm_green_pressed(void);

enum sn_alarm_state sn_alarm_state(void);

/* TX power: CONFIG_SN_TX_POWER_NORMAL_DBM for the idle beacon, _ALARM_DBM for
 * the beacon during an alarm and for the link. A test override (INT8_MIN to
 * clear) replaces both. sn_alarm_tx_dbm() is the link's current level. */
void sn_alarm_set_tx_override(int8_t dbm);
int8_t sn_alarm_tx_dbm(void);
