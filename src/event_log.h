#pragma once
/* Detector event log in flash, for collecting data with no USB attached.
 *
 * Three rings, so one kind can't push out another:
 * classifier FALLs and what the checks made of them, plus button/alarm markers; barometer height changes
 * and stalls; ADLs scoring at least EV_ADL_MIN_SCORE (with CONFIG_SN_EVLOG_ADL).
 * Diagnostics are batched for EV_SAVE_DELAY_MS from the first pending update.
 * They survive power loss only after a successful save; boot bookkeeping is
 * saved immediately. event_log_dump() prints them as one
 * "EVLOG" line per event, oldest first. With a USB console that happens each
 * time a terminal opens the port, so no reset is needed; with a plain UART
 * console, at boot. */
#include <stdint.h>

#define EV_FALL_LOG_LEN 104 /* own NVS value: 104 x 36 B, under one 4 kB sector */
#define EV_BARO_LOG_LEN 24
#define EV_ADL_LOG_LEN  104 /* own NVS value, like the fall ring */
#define EV_SAVE_DELAY_MS CONFIG_SN_EVLOG_SAVE_DELAY_MS
#if IS_ENABLED(CONFIG_SN_EVLOG_ADL)
#define EV_ADL_MIN_SCORE (CONFIG_SN_EVLOG_ADL_MIN_SCORE_X10 / 10.0)
#else
#define EV_ADL_MIN_SCORE 0.0
#endif

enum ev_kind {
	EV_ADL = 0,         /* classifier: daily activity (CONFIG_SN_EVLOG_ADL) */
	EV_FALL = 1,        /* classifier FALL, stillness check passed: alert sent */
	EV_FALL_MOVING = 2, /* classifier FALL, still moving afterwards: no alert */
	EV_FALL_BUSY = 3,   /* classifier FALL while an earlier one was being checked */
	EV_FALL_NO_DROP = 4, /* classifier FALL, still, but the barometer saw too small a drop */
	EV_IMU_MISSING = 5, /* IMU never answered at boot: fall detection off this boot */
	EV_BARO_DROP = 6,   /* height fell by >= EV_BARO_CM; drop_cm = the peak */
	EV_BARO_RISE = 7,   /* height rose by >= EV_BARO_CM; drop_cm = the peak (negative) */
	EV_BARO_STALL = 8,  /* no new barometer sample for a while: drop check passes open */
	EV_FALL_ARM_DOWN = 9, /* classifier FALL, still, but the wrist ended near hanging */
	EV_FALL_REPEAT = 10, /* passed every check, but soon after an alert: not sent again */
	EV_IMU_STALL = 11,  /* no IMU samples for a while: no fall detection until they return */
	EV_FALL_ARM_UP = 12, /* classifier FALL, but the arm was raised before it */
	/* Markers, in the fall ring so they sort among the falls: */
	EV_GREEN = 13,      /* green pressed: tester's sync tap (any alarm state) */
	EV_CANCEL = 14,     /* green cancelled an alarm; score = alarm state it left */
	EV_LIVE = 15,       /* an alarm went live; score = 1 fall, 2 SOS */
	/* Wear check, in the ADL ring (build with CONFIG_SN_EVLOG_ADL=n to keep them): */
	EV_TOUCH_ON = 16,   /* touch IC output high; score = s it was off */
	EV_TOUCH_OFF = 17,  /* touch IC output low; score = s it was on */
	EV_WORN = 18,       /* reported worn; still_mg = s the IMU had been still */
	EV_NOT_WORN = 19,   /* reported not worn; still_mg = s the IMU had been still */
	EV_WEAR_RECAL = 20, /* touch IC power-cycled; score 1 = quiet (IMU), 0 = asked;
			     * thr = 1 if it read touched after */
	EV_MOTION = 21,     /* every 5 min: still_mg = stillest 10 s (max 0.5 s std, mg),
			     * drop_cm = largest 0.5 s std, max_drop_cm = % of 0.5 s bins
			     * moving, score = touch on, thr = worn */
};

/* Height around a classifier FALL, in cm from the first bin (up = positive):
 * the mean over each EV_TRACE_STEP_MS, from EV_TRACE_PRE_BINS bins before the
 * trigger to EV_TRACE_POST_BINS after it. Printed as "EVTRACE" lines. */
/* 2026-11-23: 1 s bins out to 20 s after (was 0.5 s to 10 s, 12 kept), to see
 * whether the wearer stays low after a fall once the arm-swing pressure has
 * passed. 60 x 60 B fits one NVS value. */
#define EV_TRACE_LEN       60
#define EV_TRACE_STEP_MS   1000
#define EV_TRACE_PRE_BINS  5
#define EV_TRACE_POST_BINS 20
#define EV_TRACE_BINS      (EV_TRACE_PRE_BINS + 1 + EV_TRACE_POST_BINS)

#define EV_NO_STD  0xFFFF /* stillness not measured */
#define EV_NO_DROP INT16_MIN /* barometer drop not measured */
#define EV_BARO_CM 25 /* below the alert's minimum drop, to see near misses */

/* After settings_load(). Starts a new boot number, records why we reset
 * (hwinfo reset cause) and prints the log. */
void event_log_init(uint32_t reset_cause);

/* Any thread; the flash write happens on the system work queue. */
/* drop_cm: barometer height drop the check used (positive = down);
 * max_drop_cm: deepest point seen around the fall, for checking the windows.
 * Either is EV_NO_DROP if not measured.
 * trig_ago_ms: how long before this entry the detector's trigger was, 0 if none. */
void event_log_add(enum ev_kind kind, float score, float threshold, const float features[3],
		   uint16_t still_std_mg, int16_t drop_cm, int16_t max_drop_cm,
		   uint16_t trig_ago_ms);

/* Same record format, with measurement uptime rather than processing uptime. */
void event_log_add_at(uint32_t t_ms, enum ev_kind kind, float score, float threshold,
		      const float features[3], uint16_t still_std_mg, int16_t drop_cm,
		      int16_t max_drop_cm, uint16_t trig_ago_ms);

/* A new held pose: gravity direction (mg) and height (cm from the first pose of
 * this boot, EV_NO_DROP if unknown), logged whenever the wrist has settled at a
 * new angle. Printed as "EVPOSE" lines. */
#define EV_POSE_LEN 64
void event_log_pose(const int16_t mg[3], int16_t height_cm);
void event_log_pose_at(uint32_t t_ms, const int16_t mg[3], int16_t height_cm);

/* Any thread, right after the event_log_add() of a checked FALL: gravity
 * direction before the trigger and during the stillness check (mg), and the
 * angle between them. Printed as an "EVTILT" line after that event. */
void event_log_tilt(const int16_t pre_mg[3], const int16_t post_mg[3], int16_t deg);

/* Any thread. A bin is EV_NO_DROP if the barometer had no data for it. */
void event_log_trace(uint32_t trigger_ms, const int16_t cm[EV_TRACE_BINS]);

void event_log_dump(void);
