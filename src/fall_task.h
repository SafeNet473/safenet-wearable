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

/* Diagnostics: log the IMU's key registers next to the values set up. */
void fall_task_imu_dump(void);

/* Set the accelerometer and FIFO up again. The fall thread calls it by itself
 * after IMU_REARM_AFTER_S without samples. */
void fall_task_imu_rearm(unsigned stalled_s);
