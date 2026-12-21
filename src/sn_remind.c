/* Wearable reminders: see sn_remind.h and docs/REMINDERS.md.
 *
 * Why the controller's own duty cycle (scan interval 4 s, window 30 ms) and not
 * a timer that starts and stops a continuous scan: the radio time is the same
 * either way, window / interval = 0.75%, and the SoftDevice Controller sleeps
 * (radio off, HFXO released) between windows of a duty-cycled scan, just as it
 * does between advertising events. What differs is the CPU: a timer would wake
 * the CPU twice per period and send two synchronous HCI commands (scan enable,
 * scan disable) through the host, each a few hundred microseconds of CPU plus
 * the controller's own work, and a scan stopped and started is never shorter
 * than the controller's start-up. With the controller doing it, the CPU wakes
 * only for advertisements actually received in a window. Each window costs
 * the radio's RX current for the window plus one HFXO start (about 0.4 ms) and
 * radio ramp-up (about 0.1 ms), which no scheme avoids.
 *
 * The scan callback runs on the Bluetooth RX thread for every advertisement
 * heard in a window, and a hospital is full of BLE devices: it rejects
 * everything but an ADV_NONCONN_IND whose first AD structure is our company's
 * reminder in a few byte compares, before any parsing. */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/logging/log.h>

#include "safenet_proto.h"
#include "sn_prov.h"
#include "sn_alarm.h"
#include "sn_beacon.h"
#include "sn_call.h"
#include "sn_clips.h"
#include "sn_remind.h"

LOG_MODULE_REGISTER(sn_remind, LOG_LEVEL_INF);

/* NO_VOICE (id 16) goes to the alarm, which ends it and plays the clip:
 * sn_alarm_no_voice() from alarm-ux's sn_alarm.c. Declared here as well, so
 * this branch builds without it; the weak fallback only plays the clip and is
 * replaced by sn_alarm.c's once the branches merge. */
void sn_alarm_no_voice(void);

__weak void sn_alarm_no_voice(void)
{
	(void)sn_clips_play(SN_CLIP_NO_VOICE);
}

#define MS_TO_SCAN(ms)  ((ms) * 8 / 5) /* 0.625 ms units */
#define ALARM_CHECK_MS  1000
#define CONT_MS         60  /* alarm: window = interval, so the radio never stops listening */
#define HISTORY         8
#define HISTORY_MS      (2 * SN_REMIND_TIMEOUT_MS)

BUILD_ASSERT(CONFIG_SN_REMIND_SCAN_WINDOW_MS <= CONFIG_SN_REMIND_SCAN_INTERVAL_MS,
	     "scan window longer than its interval");
BUILD_ASSERT(MS_TO_SCAN(CONFIG_SN_REMIND_SCAN_INTERVAL_MS) <= 0x4000,
	     "scan interval over 10.24 s");

enum mode { M_OFF, M_IDLE, M_ALARM };

static enum mode mode = M_OFF;
static uint16_t company;
static uint8_t my_id;

/* Last heard reminder for us, from the RX thread to the work item. */
static atomic_t heard; /* id << 8 | seq; 0 = none */

static struct {
	uint8_t seq;
	int64_t at; /* 0 = free */
} played[HISTORY];
static size_t played_next;

/* The newest reminder played, repeated every CONFIG_SN_REMIND_REPEAT_S until
 * green confirms it or CONFIG_SN_REMIND_REPEAT_FOR_S passes. All on the system
 * work queue (heard_handler, repeat_handler, and green from the buttons). */
static struct {
	bool on;
	enum sn_clip clip;
	uint8_t seq;
	int64_t until;
} pending;

static void repeat_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(repeat_work, repeat_handler);
#define REPEAT_BUSY_MS 5000 /* alarm, call or another clip: try again this soon */
static atomic_val_t deferred; /* the heard value that was busy; retried by mode_handler */

static void heard_handler(struct k_work *w);
static K_WORK_DEFINE(heard_work, heard_handler);
static void mode_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(mode_work, mode_handler);

/* Bluetooth RX thread, for every advertisement in a window: keep it short. */
static void scan_cb(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
		    struct net_buf_simple *ad)
{
	const uint8_t *d = ad->data;
	uint8_t l;

	ARG_UNUSED(addr);
	ARG_UNUSED(rssi);
	/* [len][0xFF][company lo][company hi]['R'][wid id seq]... */
	if (type != BT_GAP_ADV_TYPE_ADV_NONCONN_IND || ad->len < 8 || d[1] != BT_DATA_MANUFACTURER_DATA ||
	    d[2] != (uint8_t)company || d[3] != (uint8_t)(company >> 8) || d[4] != SN_REMIND_MAGIC) {
		return;
	}
	l = d[0]; /* type + data */
	if (l + 1 > ad->len || l < 1 + SN_REMIND_ADV_LEN(1) || (l - 1 - 3) % 3) {
		return;
	}
	for (const uint8_t *e = d + 5; e < d + 1 + l; e += 3) {
		if (e[0] == my_id && e[2] != 0) {
			if (atomic_set(&heard, e[1] << 8 | e[2]) != (e[1] << 8 | e[2])) {
				k_work_submit(&heard_work);
			}
			return;
		}
	}
}

static bool was_played(uint8_t seq, int64_t now)
{
	for (size_t i = 0; i < HISTORY; i++) {
		if (played[i].at && now - played[i].at < HISTORY_MS && played[i].seq == seq) {
			return true;
		}
	}
	return false;
}

static int clip_of(uint8_t id, enum sn_clip *clip)
{
	switch (id) {
	case SN_REMIND_MEDS:     *clip = SN_CLIP_REMIND_MEDS; return 0;
	case SN_REMIND_PHONE:    *clip = SN_CLIP_REMIND_PHONE; return 0;
	case SN_REMIND_STATION:  *clip = SN_CLIP_REMIND_STATION; return 0;
	case SN_REMIND_WATER:    *clip = SN_CLIP_REMIND_WATER; return 0;
	case SN_REMIND_NO_VOICE: *clip = SN_CLIP_NO_VOICE; return 0;
	default:                 return -EINVAL;
	}
}

/* System work queue. */
static void heard_handler(struct k_work *w)
{
	atomic_val_t v = atomic_get(&heard);
	uint8_t id = v >> 8, seq = v & 0xff;
	int64_t now = k_uptime_get();
	enum sn_clip clip;
	int err;

	if (!v || was_played(seq, now)) {
		return;
	}
	if (clip_of(id, &clip)) {
		LOG_WRN("reminder seq=%u: unknown id %u, ignored", seq, id);
		return;
	}
	if (sn_call_state() == SN_CALL_LIVE ||
	    (id != SN_REMIND_NO_VOICE &&
	     (sn_alarm_state() != SN_ALARM_IDLE || sn_call_state() != SN_CALL_IDLE ||
	      sn_clips_playing()))) {
		/* Busy: not acked, so the anchors keep it on the air. mode_handler
		 * tries again (every second in an alarm, else every scan interval);
		 * a newer reminder heard meanwhile comes in through the callback. */
		if (deferred != v) {
			LOG_INF("reminder id=%u seq=%u: busy, later", id, seq);
		}
		deferred = v;
		return;
	}
	if (id == SN_REMIND_NO_VOICE) {
		LOG_WRN("reminder seq=%u: NO_VOICE, to the alarm", seq);
		sn_alarm_no_voice();
		err = 0;
	} else {
		err = sn_clips_play(clip);
	}
	if (err == -ENOENT) {
		/* Acked anyway: the radio path worked, the clip isn't stored. */
		LOG_WRN("reminder id=%u seq=%u: clip %d not stored", id, seq, clip);
	} else if (err) {
		LOG_ERR("reminder id=%u seq=%u: play %d", id, seq, err);
		deferred = v;
		return;
	} else {
		LOG_WRN("reminder id=%u seq=%u: playing", id, seq);
	}
	deferred = 0;
	if (id != SN_REMIND_NO_VOICE && CONFIG_SN_REMIND_REPEAT_S > 0) {
		/* A newer reminder replaces an unconfirmed older one. */
		pending.on = true;
		pending.clip = clip;
		pending.seq = seq;
		pending.until = now + CONFIG_SN_REMIND_REPEAT_FOR_S * 1000LL;
		k_work_reschedule(&repeat_work, K_SECONDS(CONFIG_SN_REMIND_REPEAT_S));
	}
	played[played_next].seq = seq;
	played[played_next].at = now | 1;
	played_next = (played_next + 1) % HISTORY;
	sn_beacon_set_remind_ack(seq);
}

/* System work queue: plays the pending reminder again. */
static void repeat_handler(struct k_work *w)
{
	int64_t now = k_uptime_get();

	ARG_UNUSED(w);
	if (!pending.on) {
		return;
	}
	if (now >= pending.until) {
		/* The Pi notices too (no confirmation in time) and tells the nurse. */
		LOG_WRN("reminder seq=%u: not confirmed in %d s, stopped", pending.seq,
			CONFIG_SN_REMIND_REPEAT_FOR_S);
		pending.on = false;
		return;
	}
	if (sn_alarm_state() != SN_ALARM_IDLE || sn_call_state() != SN_CALL_IDLE ||
	    sn_clips_playing()) {
		k_work_reschedule(&repeat_work, K_MSEC(REPEAT_BUSY_MS));
		return;
	}
	LOG_WRN("reminder seq=%u: not confirmed yet, again", pending.seq);
	(void)sn_clips_play(pending.clip);
	k_work_reschedule(&repeat_work, K_SECONDS(CONFIG_SN_REMIND_REPEAT_S));
}

bool sn_remind_confirm(void)
{
	if (!pending.on) {
		return false;
	}
	pending.on = false;
	k_work_cancel_delayable(&repeat_work);
	LOG_WRN("reminder seq=%u: confirmed (green)", pending.seq);
	(void)sn_beacon_event(SN_EVT_REMIND_OK);
	(void)sn_clips_play(SN_CLIP_REMIND_OK); /* "Thank you." */
	return true;
}

static int scan_set(enum mode m)
{
	struct bt_le_scan_param p = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_NONE, /* the anchors' adverts repeat: no dup filter */
	};
	int err = 0;

	if (m == mode) {
		return 0;
	}
	if (mode != M_OFF) {
		err = bt_le_scan_stop();
		if (err && err != -EALREADY) {
			return err;
		}
		mode = M_OFF;
	}
	if (m == M_IDLE) {
		p.interval = MS_TO_SCAN(CONFIG_SN_REMIND_SCAN_INTERVAL_MS);
		p.window = MS_TO_SCAN(CONFIG_SN_REMIND_SCAN_WINDOW_MS);
	} else if (m == M_ALARM) {
		p.interval = p.window = MS_TO_SCAN(CONT_MS);
	} else {
		return 0;
	}
	err = bt_le_scan_start(&p, scan_cb);
	if (!err) {
		mode = m;
		LOG_INF("reminder scan: %s", m == M_IDLE ? "idle" : "continuous");
	}
	return err;
}

/* System work queue: picks the scan mode from the alarm and call state. */
static void mode_handler(struct k_work *w)
{
	enum mode m = M_IDLE;
	int err;

	enum sn_call_state cs = sn_call_state();

	if (cs == SN_CALL_LIVE || cs == SN_CALL_PROBING) {
		/* A link is up: the continuous scan takes radio time from it and,
		 * on LE 1M, starved it until both ends dropped it (2026-12-21).
		 * NO_VOICE comes only once no anchor holds a link. */
		m = M_OFF;
	} else if (sn_alarm_state() != SN_ALARM_IDLE) {
		m = M_ALARM;
	}
	err = scan_set(m);
	if (deferred && deferred == atomic_get(&heard)) {
		k_work_submit(&heard_work);
	}
	if (err) {
		LOG_WRN("reminder scan: %d, retrying", err);
	}
	/* Idle: check again at the scan interval, so the CPU wakes no more often
	 * than the radio does. An alarm needs the continuous scan within a few
	 * seconds: NO_VOICE comes only after the grace and a failed call. */
	k_work_reschedule(&mode_work, K_MSEC(m == M_IDLE && !err ? CONFIG_SN_REMIND_SCAN_INTERVAL_MS
							       : ALARM_CHECK_MS));
}

int sn_remind_init(void)
{
	company = sn_prov_company();
	my_id = sn_prov_device_id();
	k_work_reschedule(&mode_work, K_NO_WAIT);
	LOG_INF("reminders: scan %d ms every %d ms while idle", CONFIG_SN_REMIND_SCAN_WINDOW_MS,
		CONFIG_SN_REMIND_SCAN_INTERVAL_MS);
	return 0;
}
