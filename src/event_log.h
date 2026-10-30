#pragma once
/* Detector event log in flash, for collecting data with no USB attached.
 *
 * Every classifier FALL and what the checks made of it, and every ADL with
 * CONFIG_SN_EVLOG_ADL, is appended to a ring of the last EVENT_LOG_LEN entries, saved through settings (NVS) so it survives a
 * power loss. event_log_dump() prints it as one "EVLOG" line per event
 * (main calls it at boot); plug the DK in, reset it and read the console. */
#include <stdint.h>

#define EVENT_LOG_LEN 64

enum ev_kind {
	EV_ADL = 0,         /* classifier: daily activity (CONFIG_SN_EVLOG_ADL) */
	EV_FALL = 1,        /* classifier FALL, stillness check passed: alert sent */
	EV_FALL_MOVING = 2, /* classifier FALL, still moving afterwards: no alert */
	EV_FALL_BUSY = 3,   /* classifier FALL while an earlier one was being checked */
	EV_FALL_NO_DROP = 4, /* classifier FALL, still, but the barometer saw too small a drop */
	EV_IMU_MISSING = 5, /* IMU never answered at boot: fall detection off this boot */
};

#define EV_NO_STD  0xFFFF /* stillness not measured */
#define EV_NO_DROP INT16_MIN /* barometer drop not measured */

/* After settings_load(). Starts a new boot number, records why we reset
 * (hwinfo reset cause) and prints the log. */
void event_log_init(uint32_t reset_cause);

/* Any thread; the flash write happens on the system work queue. */
/* drop_cm: barometer height drop the check used (positive = down);
 * max_drop_cm: deepest point seen around the fall, for checking the windows.
 * Either is EV_NO_DROP if not measured. */
void event_log_add(enum ev_kind kind, float score, float threshold, const float features[3],
		   uint16_t still_std_mg, int16_t drop_cm, int16_t max_drop_cm);

void event_log_dump(void);
