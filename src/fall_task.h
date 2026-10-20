#pragma once
/* The only seam between the fall algorithm (fall_algo/, Richard's
 * Nordic_Algo repo, used as-is) and the SafeNet radio code.
 *
 * fall_task_start() runs the self-tests, starts the LSM6DSO FIFO and a
 * thread that feeds every sample to the detector. When the detector decides
 * FALL_DETECTED, on_fall() is called from that thread. Nothing here knows
 * about Bluetooth or the mesh; the algorithm can change freely behind it. */

/* score/threshold: the classifier's logit and the threshold it was compared to. */
typedef void (*fall_cb_t)(float score, float threshold);

/* Returns 0, or a negative error if a self-test or the IMU setup failed
 * (the wearable keeps running without fall detection). */
int fall_task_start(fall_cb_t on_fall);
