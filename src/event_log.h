#pragma once
/* Detector event log in flash, for collecting data with no USB attached.
 *
 * Every fall-detector decision (fall or ADL) is appended to a ring of the
 * last EVENT_LOG_LEN entries, saved through settings (NVS) so it survives a
 * power loss. event_log_dump() prints it as one "EVLOG" line per event
 * (main calls it at boot); plug the DK in, reset it and read the console. */
#include <stdint.h>

#define EVENT_LOG_LEN 64

enum ev_kind {
	EV_ADL = 0,         /* classifier: daily activity */
	EV_FALL = 1,        /* classifier FALL, stillness check passed: alert sent */
	EV_FALL_MOVING = 2, /* classifier FALL, still moving afterwards: no alert */
	EV_FALL_BUSY = 3,   /* classifier FALL while an earlier one was being checked */
};

#define EV_NO_STD 0xFFFF /* stillness not measured */

/* After settings_load(). Starts a new boot number, records why we reset
 * (hwinfo reset cause) and prints the log. */
void event_log_init(uint32_t reset_cause);

/* Any thread; the flash write happens on the system work queue. */
void event_log_add(enum ev_kind kind, float score, float threshold, const float features[3],
		   uint16_t still_std_mg);

void event_log_dump(void);
