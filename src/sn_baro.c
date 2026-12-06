/* Barometer sampling and height windows; see sn_baro.h. Two chips, told apart
 * by WHO_AM_I: the breadboard's LPS33 (setup as fall_algo/src/barometer.c,
 * except the on-chip low-pass filter is on) and the PCB's LPS28DFW. Without
 * CONFIG_SN_BARO_FIFO both are polled the same way: STATUS 0x27 P_DA,
 * pressure 0x28-0x2a at 4096 LSB/hPa (the LPS28DFW in its 1260 hPa mode),
 * temperature 0x2b-0x2c at 100 LSB/C. Their FIFOs differ, see below. */
#include <errno.h>
#include <math.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include "barometer.h"
#include "event_log.h"
#include "sn_baro.h"
#include "sn_noisetest.h"

LOG_MODULE_REGISTER(baro, LOG_LEVEL_INF);

#define LPS33_WHO_AM_I     0x0f
#define LPS33_CTRL_REG1    0x10
#define LPS33_CTRL_REG2    0x11
/* ST LPS33HW datasheet sections 4.4 and 4.8: dynamic stream has only
 * unread entries; a burst wraps 0x2c -> 0x28 for successive 5-byte samples. */
#define LPS33_FIFO_CTRL    0x14
#define LPS33_FIFO_STATUS  0x26
#define LPS33_FIFO_EN      0x40
#define LPS33_STOP_ON_FTH  0x20
#define LPS33_FIFO_DYNAMIC 0xc0
#define LPS33_FIFO_COUNT   0x3f
#define LPS33_FIFO_OVERRUN 0x40
#define LPS33_FIFO_DEPTH   32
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

/* LPS28DFW (ST lps28dfw_reg.h): same WHO_AM_I/CTRL_REG1/CTRL_REG2/STATUS/OUT
 * addresses as the LPS33, different bits. CTRL_REG2 bit 6 is FS_MODE here,
 * where the LPS33 has FIFO_EN: the LPS33 FIFO setup would switch this chip
 * to 4060 hPa full scale (2048 LSB/hPa) and halve every reading. */
#define LPS28_EXPECTED_ID  0xb4
#define LPS28_CTRL_REG3    0x12
#define LPS28_IF_ADD_INC   0x01 /* CTRL_REG3, on by default */
#define LPS28_ODR_25HZ     0x20 /* CTRL_REG1 ODR[6:3] = 0100 */
#define LPS28_AVG_32       0x03 /* CTRL_REG1 AVG[2:0] = 011 */
#define LPS28_LFPF_ODR9    0x20 /* CTRL_REG2: low-pass bandwidth ODR/9, as on the LPS33 */
#define LPS28_EN_LPFP      0x10 /* CTRL_REG2 */
#define LPS28_BDU          0x08 /* CTRL_REG2; FS_MODE (0x40) stays 0: 1260 hPa, 4096 LSB/hPa */
#define LPS28_FS_MODE      0x40
#define LPS28_CTRL1        (LPS28_ODR_25HZ | LPS28_AVG_32)
#define LPS28_CTRL2        (LPS28_LFPF_ODR9 | LPS28_EN_LPFP | LPS28_BDU)
/* FIFO: no enable bit, F_MODE in FIFO_CTRL[1:0] (0 bypass, which also empties
 * it; 2 continuous stream), 128 pressure-only samples, 3 bytes each at
 * FIFO_DATA_OUT_PRESS 0x78-0x7a, read one sample per transfer as ST's own
 * driver does. FIFO_STATUS1 is the level; FIFO_STATUS2 bit 6 the overrun. */
#define LPS28_FIFO_CTRL    0x14
#define LPS28_FIFO_BYPASS  0x00
#define LPS28_FIFO_STREAM  0x02
#define LPS28_FIFO_STATUS1 0x25
#define LPS28_FIFO_OVR_IA  0x40 /* FIFO_STATUS2 */
#define LPS28_FIFO_DEPTH   128
#define LPS28_FIFO_DATA    0x78
#define LPS28_TEMP_OUT_L   0x2b

enum baro_chip { CHIP_NONE, CHIP_LPS33, CHIP_LPS28 };
static enum baro_chip chip;
static const char *chip_name(void)
{
	return chip == CHIP_LPS28 ? "LPS28DFW" : chip == CHIP_LPS33 ? "LPS33" : "barometer";
}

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
static int64_t last_fifo_measurement_ms;

static float hpa_to_height(float hpa)
{
	return 44330.0f * (1.0f - powf(hpa / SEA_LEVEL_HPA, 0.19029495f));
}

/* As before the LPS28DFW was added: stop conversions, set the FIFO up (or
 * off), 25 Hz with the low-pass filter, every setting read back. */
static int lps33_setup(void)
{
	uint8_t ctrl;
	int err;

	/* Stop conversions before flushing/configuring the FIFO. Explicitly
	 * disable it in polling builds too, including a warm firmware rollback. */
	err = i2c_reg_update_byte_dt(&bus, LPS33_CTRL_REG1, 0x70, 0);
	if (!err) {
		err = i2c_reg_write_byte_dt(&bus, LPS33_FIFO_CTRL, 0);
	}
	uint8_t ctrl2 = LPS33_IF_ADD_INC |
		(IS_ENABLED(CONFIG_SN_BARO_FIFO) ? LPS33_FIFO_EN : 0);
	if (!err) {
		err = i2c_reg_update_byte_dt(&bus, LPS33_CTRL_REG2,
			LPS33_IF_ADD_INC | LPS33_FIFO_EN | LPS33_STOP_ON_FTH, ctrl2);
	}
	if (!err && IS_ENABLED(CONFIG_SN_BARO_FIFO)) {
		err = i2c_reg_write_byte_dt(&bus, LPS33_FIFO_CTRL, LPS33_FIFO_DYNAMIC);
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS33_CTRL_REG2, &ctrl);
		if (!err && (ctrl & (LPS33_IF_ADD_INC | LPS33_FIFO_EN | LPS33_STOP_ON_FTH)) != ctrl2) {
			err = -EIO;
		}
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS33_FIFO_CTRL, &ctrl);
		if (!err && ctrl != (IS_ENABLED(CONFIG_SN_BARO_FIFO) ? LPS33_FIFO_DYNAMIC : 0)) {
			err = -EIO;
		}
	}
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
	return err;
}

/* Power down, empty the FIFO, then 25 Hz with the same filter as the LPS33;
 * every setting read back. */
static int lps28_setup(void)
{
	uint8_t ctrl1, ctrl2, ctrl3, fifo;
	const uint8_t want_fifo = IS_ENABLED(CONFIG_SN_BARO_FIFO) ? LPS28_FIFO_STREAM
								  : LPS28_FIFO_BYPASS;
	int err = i2c_reg_write_byte_dt(&bus, LPS33_CTRL_REG1, 0);

	if (!err) {
		err = i2c_reg_write_byte_dt(&bus, LPS28_FIFO_CTRL, LPS28_FIFO_BYPASS);
	}
	if (!err) {
		err = i2c_reg_update_byte_dt(&bus, LPS28_CTRL_REG3, LPS28_IF_ADD_INC,
					     LPS28_IF_ADD_INC);
	}
	if (!err) {
		err = i2c_reg_write_byte_dt(&bus, LPS33_CTRL_REG2, LPS28_CTRL2);
	}
	if (!err && want_fifo != LPS28_FIFO_BYPASS) {
		err = i2c_reg_write_byte_dt(&bus, LPS28_FIFO_CTRL, want_fifo);
	}
	if (!err) {
		err = i2c_reg_write_byte_dt(&bus, LPS33_CTRL_REG1, LPS28_CTRL1);
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS33_CTRL_REG1, &ctrl1);
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS33_CTRL_REG2, &ctrl2);
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS28_CTRL_REG3, &ctrl3);
	}
	if (!err) {
		err = i2c_reg_read_byte_dt(&bus, LPS28_FIFO_CTRL, &fifo);
	}
	/* CTRL_REG2 bit 7 is BOOT, which reads back 0 once done. */
	if (!err && (ctrl1 != LPS28_CTRL1 || (ctrl2 & 0x7f) != LPS28_CTRL2 ||
		     !(ctrl3 & LPS28_IF_ADD_INC) || (fifo & 0x0f) != want_fifo)) {
		LOG_ERR("LPS28DFW readback: CTRL_REG1 0x%02x CTRL_REG2 0x%02x CTRL_REG3 0x%02x "
			"FIFO_CTRL 0x%02x", ctrl1, ctrl2, ctrl3, fifo);
		err = -EIO;
	}
	return err;
}

int barometer_init(void)
{
	uint8_t id;
	int err;

	ready = false;

	if (!i2c_is_ready_dt(&bus)) {
		LOG_WRN("I2C bus not ready: barometer off");
		return -ENODEV;
	}
	err = i2c_reg_read_byte_dt(&bus, LPS33_WHO_AM_I, &id);
	if (err) {
		LOG_WRN("barometer not answering at 0x%02x (%d): barometer off", bus.addr, err);
		return err;
	}
	if (id == LPS28_EXPECTED_ID) {
		chip = CHIP_LPS28;
		err = lps28_setup();
	} else if (id == LPS33_EXPECTED_ID) {
		chip = CHIP_LPS33;
		err = lps33_setup();
	} else {
		LOG_WRN("WHO_AM_I 0x%02x, expected 0x%02x (LPS33) or 0x%02x (LPS28DFW): "
			"barometer off", id, LPS33_EXPECTED_ID, LPS28_EXPECTED_ID);
		return -ENODEV;
	}
	if (err) {
		LOG_ERR("%s setup failed: %d", chip_name(), err);
		return err;
	}
	/* Reinitialization invalidates pressure windows spanning missing data. */
	k_spinlock_key_t key = k_spin_lock(&lock);
	ring_next = ring_count = 0;
	k_spin_unlock(&lock, key);
	last_fifo_measurement_ms = 0;
	settled_ms = k_uptime_get() + SETTLE_MS;
	last_sample_ms = k_uptime_get();
	ready = true;
	LOG_INF("%s at 0x%02x: 25 Hz, low-pass ODR/9, %s", chip_name(), bus.addr,
		IS_ENABLED(CONFIG_SN_BARO_FIFO) ? "dynamic FIFO" : "20 ms polling");
	return 0;
}

/* out: PRESS_OUT_XL/L/H (24 bits, 4096 LSB/hPa), then TEMP_OUT_L/H unless
 * temp is false (LPS28DFW FIFO entries hold pressure only). */
static void store_sample(const uint8_t *out, bool temp, int64_t now)
{
	float hpa = (float)sys_get_le24(out) / 4096.0f;

	if (now < settled_ms || hpa < 260.0f || hpa > 1260.0f) {
		return;
	}

	sn_noisetest_add(SN_NT_PRESS, (int32_t)sys_get_le24(out)); /* bench builds only */
	if (temp) {
		sn_noisetest_add(SN_NT_TEMP, (int16_t)sys_get_le16(&out[3]));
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
	if (temp) {
		stats.temp_c = (int16_t)sys_get_le16(&out[3]) / 100.0f;
	}
	k_spin_unlock(&lock, key);
}

static void recover_fifo(void)
{
	stats.fifo_recoveries++;
	/* Never join pre-loss and post-loss samples into a height window. */
	(void)barometer_init();
}

static void drain_baro_fifo(void)
{
	uint8_t status;
	if (i2c_reg_read_byte_dt(&bus, LPS33_FIFO_STATUS, &status)) {
		stats.read_errors++;
		return;
	}
	unsigned count = status & LPS33_FIFO_COUNT;
	stats.fifo_peak = MAX(stats.fifo_peak, count);
	if ((status & LPS33_FIFO_OVERRUN) || count > LPS33_FIFO_DEPTH) {
		stats.fifo_overruns++;
		recover_fifo();
		return;
	}
	if (!count) {
		return;
	}
	int64_t batch_ms = k_uptime_get();
	uint8_t data[LPS33_FIFO_DEPTH * 5];
	if (i2c_burst_read_dt(&bus, LPS33_PRESS_OUT_XL, data, count * 5)) {
		stats.read_errors++;
		recover_fifo(); /* A partial transfer may have popped an unknown number. */
		return;
	}
	/* Reject a batch if the FIFO overflowed during its transfer. */
	if (i2c_reg_read_byte_dt(&bus, LPS33_FIFO_STATUS, &status)) {
		stats.read_errors++;
		recover_fifo();
		return;
	}
	if (status & LPS33_FIFO_OVERRUN) {
		stats.fifo_overruns++;
		recover_fifo();
		return;
	}
	stats.fifo_batches++;
	last_sample_ms = k_uptime_get();
	for (unsigned i = 0; i < count; ++i) {
		/* Estimate sampling uptime, not the time each queued entry is read.
		 * Sensor phase is unknown within one 40 ms period. */
		int64_t sample_ms = batch_ms - (int64_t)(count - i - 1) * (1000 / SN_BARO_ODR_HZ);
		sample_ms = MAX(sample_ms, last_fifo_measurement_ms + 1);
		last_fifo_measurement_ms = sample_ms;
		store_sample(&data[i * 5], true, sample_ms);
	}
}

static void drain_lps28_fifo(void)
{
	uint8_t st[2]; /* FIFO_STATUS1 (level), FIFO_STATUS2 */

	if (i2c_burst_read_dt(&bus, LPS28_FIFO_STATUS1, st, sizeof(st))) {
		stats.read_errors++;
		return;
	}
	unsigned count = st[0];

	stats.fifo_peak = MAX(stats.fifo_peak, count);
	if ((st[1] & LPS28_FIFO_OVR_IA) || count > LPS28_FIFO_DEPTH) {
		stats.fifo_overruns++;
		recover_fifo();
		return;
	}
	if (!count) {
		return;
	}
	int64_t batch_ms = k_uptime_get();
	static uint8_t data[LPS28_FIFO_DEPTH][3]; /* acquisition thread only */

	for (unsigned i = 0; i < count; ++i) {
		if (i2c_burst_read_dt(&bus, LPS28_FIFO_DATA, data[i], 3)) {
			stats.read_errors++;
			recover_fifo(); /* Some entries are gone: don't join across the hole. */
			return;
		}
	}
	/* Reject a batch if the FIFO overflowed while it was being read. */
	if (i2c_burst_read_dt(&bus, LPS28_FIFO_STATUS1, st, sizeof(st))) {
		stats.read_errors++;
		recover_fifo();
		return;
	}
	if (st[1] & LPS28_FIFO_OVR_IA) {
		stats.fifo_overruns++;
		recover_fifo();
		return;
	}
	/* Temperature isn't in the FIFO: the current value, once per batch. */
	uint8_t t[2];

	if (i2c_burst_read_dt(&bus, LPS28_TEMP_OUT_L, t, sizeof(t)) == 0) {
		stats.temp_c = (int16_t)sys_get_le16(t) / 100.0f;
		sn_noisetest_add(SN_NT_TEMP, (int16_t)sys_get_le16(t)); /* bench builds only */
	}
	stats.fifo_batches++;
	last_sample_ms = k_uptime_get();
	for (unsigned i = 0; i < count; ++i) {
		/* As drain_baro_fifo(): estimated sampling uptime, 40 ms apart. */
		int64_t sample_ms = batch_ms - (int64_t)(count - i - 1) * (1000 / SN_BARO_ODR_HZ);

		sample_ms = MAX(sample_ms, last_fifo_measurement_ms + 1);
		last_fifo_measurement_ms = sample_ms;
		store_sample(data[i], false, sample_ms);
	}
}

void barometer_poll(void)
{
	uint8_t status, out[5]; /* PRESS_OUT_XL/L/H, TEMP_OUT_L/H */
	stats.polls++;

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
	if (!ready) {
		return; /* Retry via the bounded STALL_MS path above. */
	}
	if (IS_ENABLED(CONFIG_SN_BARO_FIFO)) {
		if (chip == CHIP_LPS28) {
			drain_lps28_fifo();
		} else {
			drain_baro_fifo();
		}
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

	last_sample_ms = k_uptime_get();
	store_sample(out, true, last_sample_ms);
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
