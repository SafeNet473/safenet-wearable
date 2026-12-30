/* Wearable alarm: see sn_alarm.h. Spoken prompts (sn_clips.h):
 *   fall grace   FALL_PROMPT at the start, FALL_REMIND at SN_FALL_REMIND_MS
 *   SOS grace    SOS_PROMPT
 *   grace end    CALLING, then the call takes the speaker (CALLING_WAIT_MS at most)
 *   green        CANCELLED
 *   no voice     NO_VOICE (sn_alarm_no_voice(), from the root's reminder 16)
 *   no anchor    NO_ANCHOR (LIVE gave up: no anchor linked in SN_ALARM_RELINK_S) */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <hal/nrf_power.h>

#include "safenet_proto.h"
#include "sn_alarm.h"
#include "sn_beacon.h"
#include "sn_call.h"
#include "sn_clips.h"
#include "event_log.h"
#include "fall_task.h"

LOG_MODULE_REGISTER(sn_alarm, LOG_LEVEL_INF);

#define RELINK_FAST_MS 10000

/* Halfway through a fall's grace: "press green if you're okay". */
#define SN_FALL_REMIND_MS (SN_GRACE_FALL_MS / 2)

/* At the grace end CALLING (about 2.2 s with the speaker's tail) plays before
 * the call's decoder gets the speaker: both write the I2S from their own thread,
 * so they must not overlap. The root goes live on its own timer meanwhile and
 * only sends probes until the family answers, so this costs the call nothing.
 * Bounded, in case the clip hangs. */
#define CALLING_WAIT_MS 3000
#define CALLING_POLL_MS 50

/* Test builds only (CONFIG_SN_REMOTE_CALL): stay connectable while idle and
 * answer a call the root starts ("call <id>" on the root console, or the
 * dashboard's Call button), for walk tests away from a serial cable. A product
 * wearable stays silent until the wearer raises an alert. */
#define REMOTE_CALL IS_ENABLED(CONFIG_SN_REMOTE_CALL)

static K_MUTEX_DEFINE(lock);
static enum sn_alarm_state st;
static uint8_t kind;
static int8_t tx_override = INT8_MIN;
/* Regulator stages the board booted on DC/DC (its devicetree): only those are
 * ever switched. */
static bool reg0_dcdc, reg1_dcdc;

/* Lock held. Normal power for the idle beacon, boosted while an alarm runs.
 * REG0 and REG1 run on DC/DC, which saves 0.22 mA of 0.75 mA (-30 %) at idle
 * (PPK2, wearable 92, 2026-12-06), except in an emergency: GRACE (confirmed
 * fall, SOS, a call from the root) and LIVE run both on LDO, so the radio, mic
 * and sensors see no switching noise while it matters. A silent CANDIDATE stays
 * on DC/DC: most are rejected, and switching there would be churn. Stages that
 * boot on LDO (Pro Micro, or a devicetree without them) stay so. */
static void apply_power(void)
{
	if (IS_ENABLED(CONFIG_SN_ALARM_REG_LDO)) {
		bool emergency = st == SN_ALARM_GRACE || st == SN_ALARM_LIVE;

#if NRF_POWER_HAS_DCDCEN_VDDH
		if (reg0_dcdc && nrf_power_dcdcen_vddh_get(NRF_POWER) == emergency) {
			nrf_power_dcdcen_vddh_set(NRF_POWER, !emergency);
			LOG_INF("REG0 %s", emergency ? "LDO" : "DC/DC");
		}
#endif
		if (reg1_dcdc && nrf_power_dcdcen_get(NRF_POWER) == emergency) {
			nrf_power_dcdcen_set(NRF_POWER, !emergency);
			LOG_INF("REG1 %s", emergency ? "LDO" : "DC/DC");
		}
	}

	int8_t adv = st == SN_ALARM_IDLE ? CONFIG_SN_TX_POWER_NORMAL_DBM
					  : CONFIG_SN_TX_POWER_ALARM_DBM;
	int8_t link = CONFIG_SN_TX_POWER_ALARM_DBM;

	if (tx_override != INT8_MIN) {
		adv = link = tx_override;
	}
	sn_beacon_set_tx_power(adv);
	sn_call_set_tx_power(link);
}

static void set_state(enum sn_alarm_state s)
{
	static const char *const name[] = {"IDLE", "CANDIDATE", "GRACE", "LIVE"};

	if (st != s) {
		LOG_WRN("alarm %s -> %s", name[st], name[s]);
		st = s;
		apply_power();
	}
}

static void grace_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(grace_work, grace_handler);
static void relink_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(relink_work, relink_handler);
static void remind_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(remind_work, remind_handler);
static void live_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(live_work, live_handler);
static bool call_pending; /* LIVE, waiting for CALLING to end before sn_call_go_live() */
static int64_t calling_until;

/* After a green cancel the anchor still wants the stream until the root's
 * VOICE_CLOSE reaches it, a few hundred ms over the mesh, so it reconnects to
 * the wearable it just lost. A REMOTE_CALL wearable took that for a call from
 * the root and ran an SOS grace; when the root's probe timer then closed the
 * stream as MOVING, the cancel ended as a LIVE call (2026-11-14 fuzz: 14 of 32
 * cancels). So after a cancel, stay non-connectable and refuse calls this long.
 * A product wearable is never connectable when idle; this changes nothing there. */
#define CANCEL_HOLDOFF_MS 5000
static int64_t no_call_until;

static void holdoff_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_IDLE) {
		sn_beacon_set_connectable(REMOTE_CALL);
	}
	k_mutex_unlock(&lock);
}
static K_WORK_DELAYABLE_DEFINE(holdoff_work, holdoff_handler);

/* Hangs up a refused call. sn_call_reset() sends an HCI command, which can't
 * wait inside the Bluetooth callback that reported the call. */
static void refuse_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_IDLE) {
		sn_call_reset();
	}
	k_mutex_unlock(&lock);
}
static K_WORK_DEFINE(refuse_work, refuse_handler);

/* Lock held. allow_call: connectable again at once (REMOTE_CALL builds). */
static void go_idle_ex(bool allow_call)
{
	k_work_cancel_delayable(&grace_work);
	k_work_cancel_delayable(&relink_work);
	k_work_cancel_delayable(&remind_work);
	k_work_cancel_delayable(&live_work);
	call_pending = false;
	sn_clips_stop();
	sn_call_reset();
	sn_beacon_link(false);
	sn_beacon_set_connectable(REMOTE_CALL && allow_call);
	sn_beacon_start();
	set_state(SN_ALARM_IDLE);
}

/* Lock held. */
static void go_idle(void)
{
	go_idle_ex(true);
}

/* A marker in the event log, for lining the log up with a tester's notes. */
static void log_marker(enum ev_kind k, float value)
{
	static const float none[3];

	event_log_add(k, value, 0.0f, none, EV_NO_STD, EV_NO_DROP, EV_NO_DROP, 0);
}

/* Lock held. CALLING is done (or took too long): open the mic and give the
 * call the speaker. */
static void call_go_live(void)
{
	call_pending = false;
	k_work_cancel_delayable(&live_work);
	sn_clips_stop(); /* the call has the speaker now */
	sn_call_go_live();
	if (sn_call_state() != SN_CALL_LIVE) {
		/* No anchor yet: don't wait for one forever. */
		k_work_reschedule(&relink_work, K_SECONDS(SN_ALARM_RELINK_S));
	}
}

/* Lock held. LIVE at once (buttons stop counting); the call itself opens when
 * CALLING has played. */
static void go_live(void)
{
	log_marker(EV_LIVE, kind == SN_EVT_SOS ? 2.0f : 1.0f);
	k_work_cancel_delayable(&grace_work);
	k_work_cancel_delayable(&remind_work);
	set_state(SN_ALARM_LIVE);
	/* "Calling for help now. Stay where you are." */
	if (sn_clips_play(SN_CLIP_CALLING) == 0) {
		call_pending = true;
		calling_until = k_uptime_get() + CALLING_WAIT_MS;
		k_work_reschedule(&live_work, K_MSEC(CALLING_POLL_MS));
	} else {
		call_go_live();
	}
}

static void live_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_LIVE && call_pending) {
		if (sn_clips_playing() && k_uptime_get() < calling_until) {
			k_work_reschedule(&live_work, K_MSEC(CALLING_POLL_MS));
		} else {
			call_go_live();
		}
	}
	k_mutex_unlock(&lock);
}

static void remind_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_GRACE && kind == SN_EVT_FALL) {
		/* "Press green if you're okay. Otherwise I'll call for help." */
		(void)sn_clips_play(SN_CLIP_FALL_REMIND);
	}
	k_mutex_unlock(&lock);
}

static void grace_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_GRACE) {
		go_live();
	}
	k_mutex_unlock(&lock);
}

static void relink_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_LIVE && sn_call_state() != SN_CALL_LIVE) {
		LOG_WRN("no anchor came back in %d s", SN_ALARM_RELINK_S);
		go_idle();
		/* "I couldn't call for help. Sending a message through your phone."
		 * The beacon already carried the alert, which the relay phone app
		 * hears without any anchor. */
		(void)sn_clips_play(SN_CLIP_NO_ANCHOR);
	}
	k_mutex_unlock(&lock);
}

static void call_changed(enum sn_call_state cs);

/* sn_call state changes come from the BT RX thread, which must never wait for
 * our lock or the beacon's: their holders on the system work queue send HCI
 * commands, whose answers wait behind the ISO and advertising data that only the
 * RX thread drains. Seen as "command timeout" oopses 10 s after a CIS came up
 * (2026-12-21). So hand the change to the system work queue, in order. */
K_MSGQ_DEFINE(call_q, sizeof(uint8_t), 16, 1);

static void call_handler(struct k_work *w)
{
	uint8_t cs;

	while (k_msgq_get(&call_q, &cs, K_NO_WAIT) == 0) {
		call_changed(cs);
	}
}
static K_WORK_DEFINE(call_work, call_handler);

static void on_call(enum sn_call_state cs)
{
	uint8_t v = cs;

	if (k_msgq_put(&call_q, &v, K_NO_WAIT)) {
		LOG_ERR("call state %d lost: queue full", cs);
	}
	k_work_submit(&call_work);
}

static void call_changed(enum sn_call_state cs)
{
	k_mutex_lock(&lock, K_FOREVER);
	switch (cs) {
	case SN_CALL_PROBING:
	case SN_CALL_LIVE:
		if (st == SN_ALARM_IDLE && k_uptime_get() < no_call_until) {
			LOG_WRN("call right after a cancel: refused");
			k_work_submit(&refuse_work);
			break;
		}
		k_work_cancel_delayable(&relink_work);
		sn_beacon_link(true); /* quiet once any alert burst is done */
		if (REMOTE_CALL && st == SN_ALARM_IDLE) {
			/* The root called us. Run an SOS grace, as the root does, but
			 * raise no alert: the event number stays where it is. */
			LOG_WRN("call from the root");
			kind = SN_EVT_SOS;
			set_state(SN_ALARM_GRACE);
			k_work_reschedule(&grace_work, K_MSEC(SN_GRACE_SOS_MS));
		}
		break;
	case SN_CALL_LOST:
	case SN_CALL_MOVING:
		if (st == SN_ALARM_GRACE || st == SN_ALARM_LIVE) {
			sn_beacon_link(false);
			sn_beacon_set_connectable(true);
			sn_beacon_start();
			sn_beacon_fast(RELINK_FAST_MS);
			if (st == SN_ALARM_LIVE) {
				k_work_reschedule(&relink_work, K_SECONDS(SN_ALARM_RELINK_S));
			}
		}
		break;
	case SN_CALL_ENDED:
		if (st != SN_ALARM_IDLE) {
			LOG_WRN("call ended by the root");
			go_idle();
		}
		break;
	default:
		break;
	}
	/* A connection stops the beacon. If it goes again before it became a call
	 * (weak link, a REMOTE_CALL build called from far away), no alarm runs that
	 * would bring the beacon back: wearable 92 stayed silent (2026-12-29). */
	if (st == SN_ALARM_IDLE && cs != SN_CALL_PROBING && cs != SN_CALL_LIVE) {
		sn_beacon_link(false);
		sn_beacon_set_connectable(REMOTE_CALL && k_uptime_get() >= no_call_until);
		sn_beacon_start();
	}
	k_mutex_unlock(&lock);
}

static void start_alarm(uint8_t k, uint32_t grace_ms)
{
	kind = k;
	(void)sn_beacon_event(k);
	sn_beacon_set_connectable(true);
	sn_beacon_start();
	set_state(SN_ALARM_GRACE);
	k_work_reschedule(&grace_work, K_MSEC(grace_ms));
	if (k == SN_EVT_FALL) {
		/* "It looks like you fell. If you're okay, press the green button." */
		(void)sn_clips_play(SN_CLIP_FALL_PROMPT);
		k_work_reschedule(&remind_work, K_MSEC(SN_FALL_REMIND_MS));
	} else {
		/* "Calling for help. Press green to cancel." */
		(void)sn_clips_play(SN_CLIP_SOS_PROMPT);
	}
}

int sn_alarm_init(void)
{
	k_mutex_lock(&lock, K_FOREVER);
#if NRF_POWER_HAS_DCDCEN_VDDH
	reg0_dcdc = nrf_power_dcdcen_vddh_get(NRF_POWER);
#endif
	reg1_dcdc = nrf_power_dcdcen_get(NRF_POWER);
	LOG_INF("regulators at boot: REG0 %s, REG1 %s", reg0_dcdc ? "DC/DC" : "LDO",
		reg1_dcdc ? "DC/DC" : "LDO");
	apply_power();
	if (REMOTE_CALL) {
		LOG_WRN("remote call test build: connectable while idle");
		sn_beacon_set_connectable(true);
	}
	k_mutex_unlock(&lock);
	return 0;
}

void sn_alarm_set_tx_override(int8_t dbm)
{
	k_mutex_lock(&lock, K_FOREVER);
	tx_override = dbm;
	apply_power();
	k_mutex_unlock(&lock);
}

int8_t sn_alarm_tx_dbm(void)
{
	if (tx_override != INT8_MIN) {
		return tx_override;
	}
	return CONFIG_SN_TX_POWER_ALARM_DBM;
}

/* Classifier FALL, checks still running: silent. Fast beacon, so anchors have
 * fresh sightings when the alert comes. */
void sn_alarm_fall_candidate(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_IDLE) {
		set_state(SN_ALARM_CANDIDATE);
		sn_beacon_fast(SN_BEACON_BURST_MS + CONFIG_SN_FALL_CONFIRM_MS);
	}
	k_mutex_unlock(&lock);
}

void sn_alarm_fall_rejected(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_CANDIDATE) {
		set_state(SN_ALARM_IDLE); /* unheard: nobody was told */
	}
	k_mutex_unlock(&lock);
}

/* Ignored once an alarm runs: a second fall adds nothing. */
void sn_alarm_fall_confirmed(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_IDLE || st == SN_ALARM_CANDIDATE) {
		start_alarm(SN_EVT_FALL, SN_GRACE_FALL_MS);
	}
	k_mutex_unlock(&lock);
}

void sn_alarm_red_pressed(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st == SN_ALARM_IDLE || st == SN_ALARM_CANDIDATE) {
		start_alarm(SN_EVT_SOS, SN_GRACE_SOS_MS);
	} else if (st == SN_ALARM_GRACE && kind == SN_EVT_FALL) {
		go_live(); /* asked for help: no point waiting */
	}
	k_mutex_unlock(&lock);
}

void sn_alarm_green_pressed(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	log_marker(EV_GREEN, (float)st);
	if (st == SN_ALARM_GRACE || st == SN_ALARM_CANDIDATE) {
		LOG_WRN("cancelled");
		log_marker(EV_CANCEL, (float)st);
		fall_task_repeat_reset();
		(void)sn_beacon_event(SN_EVT_CANCEL);
		no_call_until = k_uptime_get() + CANCEL_HOLDOFF_MS;
		go_idle_ex(false);
		k_work_reschedule(&holdoff_work, K_MSEC(CANCEL_HOLDOFF_MS));
		(void)sn_clips_play(SN_CLIP_CANCELLED); /* "Okay, cancelled." */
	}
	k_mutex_unlock(&lock);
}

/* On the work queue: go_idle() sends HCI commands, and sn_remind may report
 * from a Bluetooth callback. */
static void no_voice_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);
	if (st != SN_ALARM_IDLE) {
		LOG_WRN("no voice line: the alert stands, no call");
		go_idle();
	}
	/* "Help has been told, but I can't connect a call here. Someone is coming." */
	(void)sn_clips_play(SN_CLIP_NO_VOICE);
	k_mutex_unlock(&lock);
}
static K_WORK_DEFINE(no_voice_work, no_voice_handler);

void sn_alarm_no_voice(void)
{
	k_work_submit(&no_voice_work);
}

enum sn_alarm_state sn_alarm_state(void)
{
	return st;
}

sn_call_state_cb_t sn_alarm_call_state_cb(void)
{
	return on_call;
}
