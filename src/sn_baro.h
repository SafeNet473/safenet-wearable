#pragma once
/* Wearable barometer on i2c1 (shared with the IMU), heights for the fall check:
 * the breadboard's LPS33 or the PCB's LPS28DFW, told apart by WHO_AM_I in sn_baro.c.
 *
 * Stands in for fall_algo/src/barometer.c (not built). fall_algo's imu_fifo.c
 * still drives it through barometer.h: barometer_init() when the IMU starts,
 * barometer_poll() on IMU drains with CONFIG_SN_BARO_FIFO, otherwise every
 * 20 ms from its acquisition thread. Here the LPS33
 * runs at 25 Hz with its low-pass filter on (ODR/9, ~2.8 Hz) and, after the
 * first second (filter settling), every sample goes into a timestamped ring
 * of SN_BARO_HISTORY heights (~28 s).
 *
 * fall_task asks for the mean height in a window before the fall and one
 * after it; the difference is the drop it compares with
 * CONFIG_SN_FALL_BARO_MIN_DROP_CM. Absolute height is meaningless (weather,
 * no sea-level reference); only differences over a few seconds are used. */
#include <stdbool.h>
#include <stdint.h>

#define SN_BARO_HISTORY 700 /* samples kept, 28 s at 25 Hz: event_log's height trace needs 26.5 s */
#define SN_BARO_ODR_HZ  25

/* barometer_init() succeeded: the LPS33 answered and is sampling. */
bool sn_baro_ready(void);

/* Mean height (m, up is positive) of the samples in [from_ms, to_ms]
 * (k_uptime_get() time). Returns 0, or -ENODATA if the window is not covered:
 * fewer than half the expected samples, a gap over 250 ms, or not reaching
 * within 250 ms of either end. n (may be NULL) gets the sample count. */
int sn_baro_mean_height(int64_t from_ms, int64_t to_ms, float *height_m, unsigned *n);

struct sn_baro_stats {
	uint32_t samples;     /* kept in the ring since boot */
	uint32_t read_errors; /* I2C reads that failed (sample lost) */
	float temp_c;         /* latest LPS33 temperature */
	uint32_t max_gap_ms;  /* longest time between two kept samples since the last get */
	/* sn_baro_mean_height() -ENODATA since boot, by reason */
	uint32_t nodata_few, nodata_gap, nodata_edge;
	uint32_t polls, fifo_batches, fifo_peak, fifo_overruns, fifo_recoveries;
};

/* Also resets max_gap_ms. */
void sn_baro_get_stats(struct sn_baro_stats *out);
