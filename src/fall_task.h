#pragma once
/* The only seam between the fall algorithm (fall_algo/, Richard's
 * Nordic_Algo repo, used as-is) and the SafeNet radio code.
 *
 * fall_task_start() runs the self-tests, starts the LSM6DSO FIFO and a
 * thread that feeds every sample to the detector. When the detector decides
 * FALL_DETECTED, on_fall() is called from that thread. Nothing here knows
 * about Bluetooth or the mesh; the algorithm can change freely behind it. */

#include <stdint.h>

/* score/threshold: the classifier's logit and the threshold it was compared to. */
typedef void (*fall_cb_t)(float score, float threshold);

/* All called from the fall thread; any may be NULL. Don't block. */
struct fall_task_cbs {
	/* The alert: classifier FALL AND stillness AND barometer drop. */
	fall_cb_t fall;
	/* Classifier FALL, before the stillness and barometer checks. */
	fall_cb_t imu_fall;
	/* Barometer alone, whatever the IMU says: the height fell by at least
	 * CONFIG_SN_FALL_BARO_MIN_DROP_CM within ~2 s. Once per drop; never
	 * with the threshold at 0. drop_cm is positive down. */
	void (*baro_drop)(int16_t drop_cm);
	/* A classifier FALL whose checks failed (moving, arm up, no drop, ...),
	 * or a repeat inside SN_FALL_REPEAT_S: no alert. */
	void (*rejected)(void);
};

/* cbs is copied. Returns 0, or a negative error if a self-test or the IMU
 * setup failed (the wearable keeps running without fall detection). */
int fall_task_start(const struct fall_task_cbs *cbs);

/* "Arm hanging" gravity, the reference for the arm-up and arm-down checks.
 * Starts as CONFIG_SN_FALL_HANG_*_MG; a calibration saved in settings
 * ("snfall/hang") replaces it at boot, since it depends on how the IMU sits.
 *
 * Calibrate: take the current held pose as hanging and save it. Wear it with
 * the arm hanging still first. Returns 0 (out = the new reference, mg),
 * -EAGAIN if the wrist wasn't held still for the last 2 s, -ERANGE if that
 * wasn't about 1 g, or a settings error (the new reference is then still used
 * until reboot). */
int fall_task_calibrate_hang(int16_t out_mg[3]);
void fall_task_hang_ref(int16_t out_mg[3], bool *calibrated);

/* The wearer cancelled an alarm: the next fall that passes the checks alerts
 * even inside SN_FALL_REPEAT_S. 2026-11-23: a real fall 14 s after a cancelled
 * one was dropped as a repeat. Any thread. */
void fall_task_repeat_reset(void);

/* Wear check backup: k_uptime_get_32() of the last 0.5 s bin in which the
 * IMU saw motion (std of |a| over CONFIG_SN_WEAR_MOVE_MG, or a gravity shift
 * over CONFIG_SN_WEAR_SHIFT_MG). A wrist is never that still; a table is.
 * 0 until the first motion. Any thread. */
uint32_t fall_task_last_motion_ms(void);

/* Motion since the last call (for the event log): the stillest 10 s window
 * (its largest 0.5 s std, mg), the largest 0.5 s std, and the % of 0.5 s bins
 * that counted as moving. Any thread. */
void fall_task_motion_take(uint16_t *stillest_mg, uint16_t *max_mg, uint8_t *moving_pct);

/* Diagnostics: log the IMU's key registers next to the values set up. */
void fall_task_imu_dump(void);

/* Set the accelerometer and FIFO up again. The fall thread calls it by itself
 * after IMU_REARM_AFTER_S without samples. */
void fall_task_imu_rearm(unsigned stalled_s);
