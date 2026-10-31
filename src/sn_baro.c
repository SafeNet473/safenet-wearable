/* LPS33 sampling and height windows; see sn_baro.h. Register setup follows
 * fall_algo/src/barometer.c, except the on-chip low-pass filter is on. */
#include <errno.h>
#include <math.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "barometer.h"
#include "event_log.h"
#include "sn_baro.h"

LOG_MODULE_REGISTER(baro, LOG_LEVEL_INF);

#define LPS33_WHO_AM_I     0x0f
#define LPS33_CTRL_REG1    0x10
#define LPS33_CTRL_REG2    0x11
#define LPS33_STATUS_REG   0x27
#define LPS33_PRESS_OUT_XL 0x28
#define LPS33_EXPECTED_ID  0xb1
#define LPS33_IF_ADD_INC   0x10 /* CTRL_REG2 */
#define LPS33_ODR_25HZ     0x30 /* CTRL_REG1 ODR[6:4] = 011 */
#define LPS33_EN_LPFP      0x08 /* low-pass filter on; LPFP_CFG = 0: bandwidth ODR/9 */
#define LPS33_BDU          0x02
#define LPS33_CTRL1_MASK   0x7e /* ODR, EN_LPFP, LPFP_CFG, BDU */
#define LPS33_P_DA         0x01 /* STATUS: new pressure sample */
#define LPS33_LPFP_RES     0x33 /* reading it resets the low-pass filter */

#define SEA_LEVEL_HPA 1013.25f
/* Longest hole a window may have. Each detector event saves the event log to
 * flash, and the CPU stall makes imu_fifo.c miss 2-3 polls: 127-169 ms gaps
 * while moving (2026-10-24). A few missing samples don't move a 1 s mean. */
#define MAX_GAP_MS    250
/* The low-pass filter starts from 0: the first samples read far too low a
 * pressure (a ~100 m "drop" on 2026-10-24). Drop them. */
#define SETTLE_MS     1000
/* No sample for this long: the chip has probably lost power and its setup. The
 * drop check passes open without data, so say so and set it up again. */
#define STALL_MS      2000

static const struct i2c_dt_spec bus = I2C_DT_SPEC_GET(DT_NODELABEL(lps33));

struct sample {
	int64_t t_ms;
	float height_m;
};

static struct sample ring[SN_BARO_HISTORY];
static size_t ring_next, ring_count;
static struct sn_baro_stats stats;
static struct k_spinlock lock;
static bool ready;
static int64_t settled_ms;
static int64_t last_sample_ms;

static float hpa_to_height(float hpa)
{
	return 44330.0f * (1.0f - powf(hpa / SEA_LEVEL_HPA, 0.19029495f));
}

int barometer_init(void)
{
	uint8_t id, ctrl;
	int err;

	if (!i2c_is_ready_dt(&bus)) {
		LOG_WRN("I2C bus not ready: barometer off");
		return -ENODEV;
	}
	err = i2c_reg_read_byte_dt(&bus, LPS33_WHO_AM_I, &id);
	if (err) {
		LOG_WRN("LPS33 not answering at 0x%02x (%d): barometer off", bus.addr, err);
		return err;
	}
	if (id != LPS33_EXPECTED_ID) {
		LOG_WRN("WHO_AM_I 0x%02x, expected 0x%02x: barometer off", id, LPS33_EXPECTED_ID);
		return -ENODEV;
	}
	err = i2c_reg_update_byte_dt(&bus, LPS33_CTRL_REG2, LPS33_IF_ADD_INC, LPS33_IF_ADD_INC);
	if (!err) {
		err = i2c_reg_update_byte_dt(&bus, LPS33_CTRL_REG1, LPS33_CTRL1_MASK,
					     LPS33_ODR_25HZ | LPS33_EN_LPFP | LPS33_BDU);
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS33_CTRL_REG1, &ctrl);
	}
	if (!err && (ctrl & LPS33_CTRL1_MASK) != (LPS33_ODR_25HZ | LPS33_EN_LPFP | LPS33_BDU)) {
		err = -EIO;
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS33_LPFP_RES, &ctrl);
	}
	if (err) {
		LOG_ERR("LPS33 setup failed: %d", err);
		return err;
	}
	settled_ms = k_uptime_get() + SETTLE_MS;
	last_sample_ms = k_uptime_get();
	ready = true;
	LOG_INF("LPS33 at 0x%02x: 25 Hz, low-pass ODR/9", bus.addr);
	return 0;
}

void barometer_poll(void)
{
	uint8_t status, out[5]; /* PRESS_OUT_XL/L/H, TEMP_OUT_L/H */

	if (k_uptime_get() - last_sample_ms >= STALL_MS) {
		static const float none[3];

		static bool logged;

		LOG_WRN("no samples for %d ms: setting it up again", STALL_MS);
		if (!logged) { /* once per stall: it would fill the ring and wear the flash */
			event_log_add(EV_BARO_STALL, 0, 0, none, EV_NO_STD, EV_NO_DROP, EV_NO_DROP,
				      0);
			logged = true;
		}
		last_sample_ms = k_uptime_get(); /* retry after STALL_MS even if this fails */
		barometer_init();
		return;
	}
	if (i2c_reg_read_byte_dt(&bus, LPS33_STATUS_REG, &status)) {
		stats.read_errors++;
		return;
	}
	if (!(status & LPS33_P_DA)) {
		return;
	}
	if (i2c_burst_read_dt(&bus, LPS33_PRESS_OUT_XL, out, sizeof(out))) {
		stats.read_errors++;
		return;
	}

	float hpa = (float)sys_get_le24(out) / 4096.0f;

	int64_t now = k_uptime_get();

	last_sample_ms = now;
	if (now < settled_ms || hpa < 260.0f || hpa > 1260.0f) {
		return;
	}

	struct sample s = { .t_ms = now, .height_m = hpa_to_height(hpa) };
	k_spinlock_key_t key = k_spin_lock(&lock);

	if (ring_count) {
		int64_t prev = ring[(ring_next + SN_BARO_HISTORY - 1) % SN_BARO_HISTORY].t_ms;

		stats.max_gap_ms = MAX(stats.max_gap_ms, (uint32_t)(now - prev));
	}
	ring[ring_next] = s;
	ring_next = (ring_next + 1) % SN_BARO_HISTORY;
	ring_count = MIN(ring_count + 1, SN_BARO_HISTORY);
	stats.samples++;
	stats.temp_c = (int16_t)sys_get_le16(&out[3]) / 100.0f;
	k_spin_unlock(&lock, key);
}

bool sn_baro_ready(void)
{
	return ready;
}

int sn_baro_mean_height(int64_t from_ms, int64_t to_ms, float *height_m, unsigned *n_out)
{
	double sum = 0;
	unsigned n = 0;
	int64_t first = 0, prev = 0;
	bool gap = false;
	k_spinlock_key_t key = k_spin_lock(&lock);

	/* Oldest to newest. */
	for (size_t i = 0; i < ring_count; i++) {
		const struct sample *s =
			&ring[(ring_next + SN_BARO_HISTORY - ring_count + i) % SN_BARO_HISTORY];

		if (s->t_ms < from_ms || s->t_ms > to_ms) {
			continue;
		}
		if (n == 0) {
			first = s->t_ms;
		} else if (s->t_ms - prev > MAX_GAP_MS) {
			gap = true;
		}
		prev = s->t_ms;
		sum += (double)s->height_m;
		n++;
	}

	if (n_out) {
		*n_out = n;
	}
	unsigned expected = (unsigned)((to_ms - from_ms) * SN_BARO_ODR_HZ / 1000);
	uint32_t *reason = NULL;

	if (n == 0 || n < expected / 2) {
		reason = &stats.nodata_few;
	} else if (gap) {
		reason = &stats.nodata_gap;
	} else if (first - from_ms > MAX_GAP_MS || to_ms - prev > MAX_GAP_MS) {
		reason = &stats.nodata_edge;
	}
	if (reason) {
		(*reason)++;
	}
	k_spin_unlock(&lock, key);
	if (reason) {
		return -ENODATA;
	}
	*height_m = (float)(sum / n);
	return 0;
}

void sn_baro_get_stats(struct sn_baro_stats *out)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	*out = stats;
	stats.max_gap_ms = 0;
	k_spin_unlock(&lock, key);
}
