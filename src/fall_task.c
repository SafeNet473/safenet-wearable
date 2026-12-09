/* Fall detector thread: fall_algo/src/main.c's workflow without the LED or
 * the bench printouts' per-second spam (one line every 10 s instead).
 * Keep this in step with that file if its reset/gap policy changes. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/settings/settings.h>

#include "acquisition.h"
#include "fall_selftest.h"
#include "imu_fifo.h"
#include "imu_fifo_irq.h"
#include "fall_task.h"
#include "event_log.h"
#include "sn_baro.h"
#include "sample_clock.h"

/* Set by fall_task_repeat_reset() from any thread, read by the fall thread. */
static atomic_t repeat_reset;

void fall_task_repeat_reset(void)
{
	atomic_set(&repeat_reset, 1);
}

LOG_MODULE_REGISTER(fall, LOG_LEVEL_INF);

/* LSM6DSO registers and the values fall_algo/src/imu_fifo.c sets up. */
#define IMU_WHO_AM_I    0x0f
#define IMU_FIFO_CTRL3  0x09
#define IMU_FIFO_CTRL4  0x0a
#define IMU_CTRL1_XL    0x10
#define IMU_CTRL3_C     0x12
#define IMU_FIFO_STAT1  0x3a
#define IMU_FIFO_STAT2  0x3b
#define IMU_ACCEL_208HZ_16G     0x54
#define IMU_ACCEL_BATCH_208HZ   0x05
#define IMU_FIFO_CONTINUOUS     0x06
#define IMU_BDU_AND_INCREMENT   0x44
/* Seconds without samples before the IMU is set up again (then every so many). */
#define IMU_REARM_AFTER_S 3

static const struct i2c_dt_spec imu_i2c = I2C_DT_SPEC_GET(DT_INST(0, st_lsm6dso));

#define REPORT_INTERVAL_MS 10000
#define SAMPLE_TIMEOUT_MS  1000

/* Same nominal timebase as fall_algo/src/main.c: 1000 ticks per 208 Hz
 * sample, 1040 per 200 Hz detector sample. */
#define TIMESTAMP_TICKS_PER_SECOND UINT64_C(208000)
#define SENSOR_PERIOD_TICKS        UINT64_C(1000)
#define MAX_INPUT_GAP_TICKS        UINT64_C(1500)

static const AcquisitionConfig config = {
	.effective_range = LSM6DSOX_RANGE_16G,
	.configured_odr_hz = 208,
	.timestamp_ticks_per_second = TIMESTAMP_TICKS_PER_SECOND,
	.max_input_gap_ticks = MAX_INPUT_GAP_TICKS,
	.operating_point = IS_ENABLED(CONFIG_SN_FALL_SENSITIVE) ? FALL_SENSITIVITY_CANDIDATE
								: FALL_BALANCED_REFERENCE,
};

static AcquisitionState acq;
static struct fall_task_cbs cbs;
static struct sample_clock measurement_clock;
/* Set before acquisition_push: observer callbacks are synchronous. */
static int64_t input_measurement_ms;
static uint32_t sample_age_max_ms;

static struct {
	bool has_prev;
	uint32_t stream;
	uint32_t next_seq;
	unsigned in, out, triggers, falls, adl, resets;
	int64_t last_report;
} wf;

/* Checks after a classifier FALL, ANDed (each one off when its setting is 0):
 *   stillness  std of |a| over the check (CONFIG_SN_FALL_CONFIRM_MS)
 *   gravity    wrist more than CONFIG_SN_FALL_HANG_MAX_DEG from arm hanging,
 *              and no more than CONFIG_SN_FALL_PRE_MAX_DEG from it before the fall
 *   barometer  height drop >= CONFIG_SN_FALL_BARO_MIN_DROP_CM: mean height
 *              over [trigger - BARO_PRE_START_MS, trigger - BARO_PRE_END_MS]
 *              minus the mean over the last BARO_POST_MS of the check
 * The check runs on 200 Hz detector samples (5 ms) and lasts long enough for
 * both. No barometer data: that check passes (fail-open). */
#define SAMPLE_MS          5
#define CONFIRM_SAMPLES    (CONFIG_SN_FALL_CONFIRM_MS / SAMPLE_MS)
#define BARO_PRE_START_MS  1500
#define BARO_PRE_END_MS    500
#define BARO_POST_MS       1000
#define BARO_MIN_DROP_CM   CONFIG_SN_FALL_BARO_MIN_DROP_CM

struct confirm_state {
	bool active;
	unsigned n, n_target;
	double sum, sumsq;
	double axis_sum[3];  /* gravity direction while still */
	bool have_pre;
	int16_t pre_mg[3];
	int64_t trigger_ms; /* uptime of the detector's trigger sample */
	float score, threshold, f[3];
};
static struct confirm_state confirm;

/* Standalone barometer detector (fall_task_cbs.baro_drop): every
 * BARO_WATCH_EVERY_MS, mean height over [now - 3 s, now - 2 s] minus the
 * mean over the last 1 s, i.e. the same windows as the gate, relative to now. */
#define BARO_WATCH_EVERY_MS 200
#define BARO_WATCH_PRE_MS   3000

/* Barometer gate needs its post window even if the stillness check is off. */
static unsigned check_samples(void)
{
	unsigned n = CONFIRM_SAMPLES;

	if (BARO_MIN_DROP_CM > 0 && sn_baro_ready()) {
		n = MAX(n, BARO_POST_MS / SAMPLE_MS);
	}
	return n;
}

/* Mean height over [pre_from, pre_to] minus over [post_from, post_to], in cm
 * (positive = down), or EV_NO_DROP without enough data. */
static int16_t baro_drop_cm(int64_t pre_from, int64_t pre_to, int64_t post_from,
			    int64_t post_to)
{
	float pre, post;

	if (!sn_baro_ready() || sn_baro_mean_height(pre_from, pre_to, &pre, NULL) ||
	    sn_baro_mean_height(post_from, post_to, &post, NULL)) {
		return EV_NO_DROP;
	}
	return (int16_t)CLAMP((pre - post) * 100.0f, -32767.0f, 32767.0f);
}

/* "BARO h=<cm> drop=<cm>" every CONFIG_SN_FALL_BARO_LOG_MS, for tuning. */
static void baro_log(int64_t now, int16_t drop)
{
	static int64_t next_ms;
	static float ref_m;
	static bool have_ref;
	float h;

	if (CONFIG_SN_FALL_BARO_LOG_MS == 0 || now < next_ms ||
	    sn_baro_mean_height(now - BARO_POST_MS, now, &h, NULL)) {
		return;
	}
	next_ms = now + CONFIG_SN_FALL_BARO_LOG_MS;
	if (!have_ref) {
		ref_m = h;
		have_ref = true;
	}
	struct sn_baro_stats st;
	char d[8] = "n/a";

	sn_baro_get_stats(&st);
	if (drop != EV_NO_DROP) {
		snprintk(d, sizeof(d), "%d", drop);
	}
	LOG_INF("BARO h=%d cm drop=%s cm T=%.2f C n=%u err=%u gap=%u ms nodata=%u/%u/%u "
		"baro_polls=%u fifo_batches=%u fifo_peak=%u fifo_ovr=%u fifo_recovery=%u",
		(int)((h - ref_m) * 100.0f), d, (double)st.temp_c, st.samples, st.read_errors,
		st.max_gap_ms, st.nodata_few, st.nodata_gap, st.nodata_edge,
		st.polls, st.fifo_batches, st.fifo_peak, st.fifo_overruns, st.fifo_recoveries);
}

/* Deepest point after the fall: pre-fall mean minus the lowest 400 ms mean
 * between trigger - 500 ms and now (cm, positive = down). Shows whether
 * the fixed windows missed a drop that did happen. */
static int16_t baro_max_drop_cm(int64_t trigger_ms, int64_t now_ms)
{
	float pre, h, lowest = INFINITY;

	if (!sn_baro_ready() || sn_baro_mean_height(trigger_ms - BARO_PRE_START_MS,
						    trigger_ms - BARO_PRE_END_MS, &pre, NULL)) {
		return EV_NO_DROP;
	}
	for (int64_t t = trigger_ms - 500; t + 400 <= now_ms; t += 200) {
		if (!sn_baro_mean_height(t, t + 400, &h, NULL)) {
			lowest = MIN(lowest, h);
		}
	}
	if (lowest == INFINITY) {
		return EV_NO_DROP;
	}
	return (int16_t)CLAMP((pre - lowest) * 100.0f, -32767.0f, 32767.0f);
}

/* One log entry per height change, with its peak, once it has passed. */
static void baro_evlog(int16_t drop)
{
	static int16_t peak;
	static bool active;
	static const float none[3];
	bool big = drop != EV_NO_DROP && abs(drop) >= EV_BARO_CM;

	if (big) {
		if (!active || abs(drop) > abs(peak)) {
			peak = drop;
		}
		active = true;
	} else if (active) {
		event_log_add(peak > 0 ? EV_BARO_DROP : EV_BARO_RISE, 0, 0, none, EV_NO_STD, peak,
			      EV_NO_DROP, 0);
		active = false;
	}
}

/* Height trace of a classifier FALL: taken once its last bin has passed. A FALL
 * during the wait gets none, it's in the first one's trace. */
static struct {
	bool active;
	int64_t trigger_ms;
} trace;

static void trace_start(int64_t trigger_ms)
{
	if (sn_baro_ready() && !trace.active) {
		trace.active = true;
		trace.trigger_ms = trigger_ms;
	}
}

static void trace_poll(int64_t now)
{
	if (!trace.active ||
	    now < trace.trigger_ms + EV_TRACE_POST_BINS * EV_TRACE_STEP_MS + EV_TRACE_STEP_MS) {
		return;
	}
	trace.active = false;

	int16_t cm[EV_TRACE_BINS];
	float ref = 0;
	bool have_ref = false;

	for (int b = 0; b < EV_TRACE_BINS; b++) {
		int64_t mid = trace.trigger_ms + (b - EV_TRACE_PRE_BINS) * EV_TRACE_STEP_MS;
		float h;

		cm[b] = EV_NO_DROP;
		if (sn_baro_mean_height(mid - EV_TRACE_STEP_MS / 2, mid + EV_TRACE_STEP_MS / 2, &h,
					NULL)) {
			continue;
		}
		if (!have_ref) {
			ref = h;
			have_ref = true;
		}
		cm[b] = (int16_t)CLAMP((h - ref) * 100.0f, -32767.0f, 32767.0f);
	}
	event_log_trace((uint32_t)trace.trigger_ms, cm);
}

static void baro_watch(void)
{
	static int64_t next_ms;
	static bool above;
	int64_t now = k_uptime_get();

	if (!sn_baro_ready() || now < next_ms ||
	    (BARO_MIN_DROP_CM == 0 && CONFIG_SN_FALL_BARO_LOG_MS == 0)) {
		return;
	}
	next_ms = now + BARO_WATCH_EVERY_MS;
	trace_poll(now);

	int16_t drop = baro_drop_cm(now - BARO_WATCH_PRE_MS, now - BARO_WATCH_PRE_MS + 1000,
				    now - BARO_POST_MS, now);

	baro_log(now, drop);
	baro_evlog(drop);
	if (BARO_MIN_DROP_CM == 0) {
		return;
	}

	bool is_above = drop != EV_NO_DROP && drop >= BARO_MIN_DROP_CM;

	if (is_above && !above) {
		LOG_INF("BARO drop %d cm (min %d)", drop, BARO_MIN_DROP_CM);
		if (cbs.baro_drop) {
			cbs.baro_drop(drop);
		}
	}
	above = is_above;
}

/* Gravity direction: means over GRAV_BIN_SAMPLES, kept for the look back from a
 * trigger. Also printed for reading held poses over USB. */
#define GRAV_BIN_SAMPLES 100 /* 0.5 s */
#define GRAV_BINS        16
#define GRAV_PRE_FROM_MS 3000 /* before the trigger, clear of the fall itself */
#define GRAV_PRE_TO_MS   1000
#define GRAV_LOG_EVERY   2

/* A held pose: POSE_BINS bins within POSE_STILL_MG of each other, at least
 * POSE_NEW_DEG from the last one logged. */
#define POSE_BINS     4 /* 2 s */
#define POSE_STILL_MG 60
#define POSE_NEW_DEG  15

static struct {
	int64_t t_ms;
	float mg[3];
} grav_bins[GRAV_BINS];
static unsigned grav_next;
static double grav_sum[3];
static unsigned grav_n, grav_logged;
/* grav_bins/grav_next are written by the fall thread; the calibration reads
 * them from the system work queue. hang_mg the other way round. */
static struct k_spinlock grav_lock;

/* "Arm hanging" (fall_task.h). */
static int16_t hang_mg[3] = {CONFIG_SN_FALL_HANG_X_MG, CONFIG_SN_FALL_HANG_Y_MG,
			     CONFIG_SN_FALL_HANG_Z_MG};
static bool hang_calibrated;

static bool about_1g(const int16_t mg[3])
{
	float m = sqrtf((float)mg[0] * mg[0] + (float)mg[1] * mg[1] + (float)mg[2] * mg[2]);

	return m > 700.0f && m < 1300.0f;
}

static int hang_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	int16_t mg[3];

	if (strcmp(name, "hang") != 0 || len != sizeof(mg)) {
		return -ENOENT;
	}
	if (read_cb(cb_arg, mg, sizeof(mg)) != sizeof(mg)) {
		return -EIO;
	}
	if (about_1g(mg)) {
		K_SPINLOCK(&grav_lock) {
			memcpy(hang_mg, mg, sizeof(hang_mg));
			hang_calibrated = true;
		}
	}
	return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(snfall, "snfall", NULL, hang_set, NULL, NULL);

static int16_t angle_deg(const int16_t a[3], const int16_t b[3]);

static void pose_check(int64_t now)
{
	static int16_t last_mg[3];
	static bool have_last, have_ref;
	static float ref_m;
	float sum[3] = {0};

	if (grav_next < POSE_BINS) {
		return;
	}
	const float *newest = grav_bins[(grav_next - 1) % GRAV_BINS].mg;

	for (unsigned b = 0; b < POSE_BINS; b++) {
		const float *mg = grav_bins[(grav_next - 1 - b) % GRAV_BINS].mg;

		for (int k = 0; k < 3; k++) {
			if (fabsf(mg[k] - newest[k]) > POSE_STILL_MG) {
				return;
			}
			sum[k] += mg[k];
		}
	}
	int16_t mean[3];

	for (int k = 0; k < 3; k++) {
		mean[k] = (int16_t)(sum[k] / POSE_BINS);
	}
	if (have_last && angle_deg(mean, last_mg) < POSE_NEW_DEG) {
		return;
	}
	float h;
	int16_t height_cm = EV_NO_DROP;

	if (sn_baro_ready() && !sn_baro_mean_height(now - POSE_BINS * 500, now, &h, NULL)) {
		if (!have_ref) {
			ref_m = h;
			have_ref = true;
		}
		height_cm = (int16_t)CLAMP((h - ref_m) * 100.0f, -32767.0f, 32767.0f);
	}
	memcpy(last_mg, mean, sizeof(last_mg));
	have_last = true;
	event_log_pose_at((uint32_t)now, mean, height_cm);
}

/* Motion for the wear check (fall_task.h): per gravity bin, the std of |a|
 * and how far the mean moved from the bin before. MOTION every 10 s gives the
 * largest of each, to set the thresholds from a table and a still wrist. */
#define MOTION_LOG_BINS 20 /* 10 s */
static double mot_sum, mot_sq;
static float mot_prev_mg[3];
static bool mot_have_prev;
static atomic_t last_motion_ms;
static float mot_std_max, mot_shift_max;
static unsigned mot_bins, mot_moving;

uint32_t fall_task_last_motion_ms(void)
{
	return (uint32_t)atomic_get(&last_motion_ms);
}

/* Since the last fall_task_motion_take(). */
static struct k_spinlock mot_lock;
static float acc_stillest = -1, acc_max;
static uint32_t acc_bins, acc_moving;

void fall_task_motion_take(uint16_t *stillest_mg, uint16_t *max_mg, uint8_t *moving_pct)
{
	k_spinlock_key_t key = k_spin_lock(&mot_lock);

	*stillest_mg = acc_stillest < 0 ? EV_NO_STD : (uint16_t)MIN(acc_stillest, 65000.0f);
	*max_mg = (uint16_t)MIN(acc_max, 65000.0f);
	*moving_pct = acc_bins ? (uint8_t)(acc_moving * 100U / acc_bins) : 0;
	acc_stillest = -1;
	acc_max = 0;
	acc_bins = acc_moving = 0;
	k_spin_unlock(&mot_lock, key);
}

static void motion_bin(const float mg[3], unsigned n)
{
	double mean = mot_sum / n;
	double var = mot_sq / n - mean * mean;
	float std_mg = var > 0 ? (float)(sqrt(var) * 1000.0) : 0.0f;
	float shift = 0;

	mot_sum = mot_sq = 0;
	if (mot_have_prev) {
		for (int k = 0; k < 3; k++) {
			shift = MAX(shift, fabsf(mg[k] - mot_prev_mg[k]));
		}
	}
	memcpy(mot_prev_mg, mg, sizeof(mot_prev_mg));
	mot_have_prev = true;

	bool moving = std_mg > CONFIG_SN_WEAR_MOVE_MG || shift > CONFIG_SN_WEAR_SHIFT_MG;

	if (moving) {
		atomic_set(&last_motion_ms, (atomic_val_t)k_uptime_get_32());
		mot_moving++;
	}
	mot_std_max = MAX(mot_std_max, std_mg);
	mot_shift_max = MAX(mot_shift_max, shift);
	k_spinlock_key_t key = k_spin_lock(&mot_lock);

	acc_max = MAX(acc_max, std_mg);
	acc_bins++;
	acc_moving += moving;
	if (mot_bins + 1 >= MOTION_LOG_BINS) {
		acc_stillest = acc_stillest < 0 ? mot_std_max : MIN(acc_stillest, mot_std_max);
	}
	k_spin_unlock(&mot_lock, key);
	if (++mot_bins >= MOTION_LOG_BINS) {
		LOG_INF("MOTION std_max=%u mg shift_max=%u mg moving=%u/%u (limits %d/%d)",
			(unsigned)mot_std_max, (unsigned)mot_shift_max, mot_moving, mot_bins,
			CONFIG_SN_WEAR_MOVE_MG, CONFIG_SN_WEAR_SHIFT_MG);
		mot_std_max = mot_shift_max = 0;
		mot_bins = mot_moving = 0;
	}
}

static void grav_sample(const AccelSample *a, int64_t sample_ms)
{
	double ax = a->ax, ay = a->ay, az = a->az;
	double mag = sqrt(ax * ax + ay * ay + az * az);

	mot_sum += mag;
	mot_sq += mag * mag;
	grav_sum[0] += (double)a->ax;
	grav_sum[1] += (double)a->ay;
	grav_sum[2] += (double)a->az;
	if (++grav_n < GRAV_BIN_SAMPLES) {
		return;
	}
	k_spinlock_key_t key = k_spin_lock(&grav_lock);
	unsigned i = grav_next % GRAV_BINS;

	grav_bins[i].t_ms = sample_ms;
	for (int k = 0; k < 3; k++) {
		grav_bins[i].mg[k] = (float)(grav_sum[k] / grav_n * 1000.0);
		grav_sum[k] = 0;
	}
	grav_next++;
	k_spin_unlock(&grav_lock, key);
	motion_bin(grav_bins[i].mg, grav_n);
	grav_n = 0;
	pose_check(sample_ms);
	if (++grav_logged >= GRAV_LOG_EVERY) {
		grav_logged = 0;
		LOG_INF("GRAV x=%d y=%d z=%d mg", (int)grav_bins[i].mg[0], (int)grav_bins[i].mg[1],
			(int)grav_bins[i].mg[2]);
	}
}

/* Mean gravity over [trigger - GRAV_PRE_FROM_MS, trigger - GRAV_PRE_TO_MS]. */
static bool grav_pre(int64_t trigger_ms, int16_t mg[3])
{
	float sum[3] = {0};
	unsigned n = 0;

	for (unsigned i = 0; i < MIN(grav_next, GRAV_BINS); i++) {
		int64_t t = grav_bins[i].t_ms;

		if (t >= trigger_ms - GRAV_PRE_FROM_MS && t <= trigger_ms - GRAV_PRE_TO_MS) {
			for (int k = 0; k < 3; k++) {
				sum[k] += grav_bins[i].mg[k];
			}
			n++;
		}
	}
	if (n == 0) {
		return false;
	}
	for (int k = 0; k < 3; k++) {
		mg[k] = (int16_t)(sum[k] / n);
	}
	return true;
}

static int16_t angle_deg(const int16_t a[3], const int16_t b[3])
{
	double dot = 0, na = 0, nb = 0;

	for (int k = 0; k < 3; k++) {
		dot += (double)a[k] * b[k];
		na += (double)a[k] * a[k];
		nb += (double)b[k] * b[k];
	}
	if (na == 0 || nb == 0) {
		return 0;
	}
	return (int16_t)(acos(CLAMP(dot / sqrt(na * nb), -1.0, 1.0)) * 57.29578);
}

static void raise_fall(float score, float threshold)
{
	wf.falls++;
	if (cbs.fall) {
		cbs.fall(score, threshold);
	}
}

static void confirm_sample(const AccelSample *a, int64_t now)
{
	double x = a->ax, y = a->ay, z = a->az;
	double m = sqrt(x * x + y * y + z * z);

	confirm.sum += m;
	confirm.sumsq += m * m;
	confirm.axis_sum[0] += x;
	confirm.axis_sum[1] += y;
	confirm.axis_sum[2] += z;
	if (++confirm.n < confirm.n_target) {
		return;
	}
	confirm.active = false;

	uint16_t std_mg = EV_NO_STD;
	bool still = true;

	if (CONFIRM_SAMPLES > 0) {
		double mean = confirm.sum / confirm.n;
		double var = confirm.sumsq / confirm.n - mean * mean;

		std_mg = (uint16_t)MIN(sqrt(MAX(var, 0.0)) * 1000.0, 65535.0);
		still = std_mg <= CONFIG_SN_FALL_STILL_MG;
	}

	int16_t drop = baro_drop_cm(confirm.trigger_ms - BARO_PRE_START_MS,
				    confirm.trigger_ms - BARO_PRE_END_MS,
				    now - MIN(BARO_POST_MS, (int64_t)confirm.n * SAMPLE_MS), now);
	int16_t max_drop = baro_max_drop_cm(confirm.trigger_ms, now);
	/* The deepest point, not the fixed window: on 2026-10-31 real falls read
	 * -78..+15 cm there while reaching 25-88 cm, as the reading came back up. */
	bool dropped = BARO_MIN_DROP_CM == 0 || max_drop == EV_NO_DROP ||
		       max_drop >= BARO_MIN_DROP_CM;
	int16_t hang_ref[3];
	int16_t post_mg[3];
	bool calibrated;

	/* The arm checks need this wearable's "arm hanging": another board's, or
	 * one mounted differently, rejects real falls (2026-11-07: 3 of 5). */
	fall_task_hang_ref(hang_ref, &calibrated);

	for (int k = 0; k < 3; k++) {
		post_mg[k] = (int16_t)(confirm.axis_sum[k] / confirm.n * 1000.0);
	}
	int16_t hang_deg = angle_deg(post_mg, hang_ref);
	bool arm_down = calibrated && CONFIG_SN_FALL_HANG_MAX_DEG > 0 &&
			hang_deg <= CONFIG_SN_FALL_HANG_MAX_DEG;
	int16_t pre_deg = confirm.have_pre ? angle_deg(confirm.pre_mg, hang_ref) : 0;
	bool arm_up = calibrated && CONFIG_SN_FALL_PRE_MAX_DEG > 0 &&
		      pre_deg > CONFIG_SN_FALL_PRE_MAX_DEG;
	static int64_t last_alert_ms;
	static bool alerted;

	if (atomic_cas(&repeat_reset, 1, 0)) {
		alerted = false; /* the wearer cancelled: the next fall alerts again */
	}
	bool repeat = alerted && now - last_alert_ms < CONFIG_SN_FALL_REPEAT_S * 1000;
	enum ev_kind kind = !still      ? EV_FALL_MOVING
			    : arm_up    ? EV_FALL_ARM_UP
			    : arm_down  ? EV_FALL_ARM_DOWN
			    : !dropped  ? EV_FALL_NO_DROP
			    : repeat    ? EV_FALL_REPEAT
					: EV_FALL;

	if (kind == EV_FALL) {
		last_alert_ms = now;
		alerted = true;
	}

	LOG_INF("fall check: %d deg from arm hanging (min %d), %d before (max %d)%s", hang_deg,
		CONFIG_SN_FALL_HANG_MAX_DEG, pre_deg, CONFIG_SN_FALL_PRE_MAX_DEG,
		calibrated ? "" : ", arm checks off (not calibrated)");

	if (drop == EV_NO_DROP) {
		LOG_INF("fall check: std=%u mg (max %u), baro drop n/a (min %d cm) -> %s",
			std_mg, CONFIG_SN_FALL_STILL_MG, BARO_MIN_DROP_CM,
			kind == EV_FALL ? "ALERT" : !still ? "moving, rejected"
				: arm_up ? "arm up before, rejected"
				: arm_down ? "arm down, rejected"
				: repeat && dropped ? "repeat, not sent" : "no drop, rejected");
	} else {
		LOG_INF("fall check: std=%u mg (max %u), baro drop %d cm (max %d, min %d) -> %s",
			std_mg, CONFIG_SN_FALL_STILL_MG, drop, max_drop, BARO_MIN_DROP_CM,
			kind == EV_FALL ? "ALERT" : !still ? "moving, rejected"
				: arm_up ? "arm up before, rejected"
				: arm_down ? "arm down, rejected"
				: repeat && dropped ? "repeat, not sent" : "no drop, rejected");
	}
	event_log_add_at((uint32_t)now, kind, confirm.score, confirm.threshold, confirm.f, std_mg, drop, max_drop,
		      (uint16_t)CLAMP(now - confirm.trigger_ms, 0, UINT16_MAX));
	if (confirm.have_pre) {
		event_log_tilt(confirm.pre_mg, post_mg, angle_deg(confirm.pre_mg, post_mg));
	}
	if (kind == EV_FALL) {
		raise_fall(confirm.score, confirm.threshold);
	} else if (cbs.rejected) {
		cbs.rejected();
	}
}

static void on_sample(void *ctx, const AcquisitionOutput *o, const FallDetector *d)
{
	ARG_UNUSED(ctx);
	wf.out++;
	int64_t sample_ms = sample_clock_ms(&measurement_clock, input_measurement_ms,
					 o->logical_timestamp, o->bracket_timestamp);
	sample_age_max_ms = MAX(sample_age_max_ms,
		(uint32_t)CLAMP(k_uptime_get() - sample_ms, 0, UINT32_MAX));
	grav_sample(&o->sample, sample_ms);
	baro_watch();
	if (confirm.active) {
		confirm_sample(&o->sample, sample_ms);
	}
	if (d->trace.accepted_trigger) {
		wf.triggers++;
	}
	if (o->result == FALL_NO_DECISION) {
		return;
	}
	/* Same fields as fall_algo's EVENT line, to compare misses with his runs. */
	LOG_INF("EVENT %s score=%.3f threshold=%.3f features=[%.4f %.4f %.4f]",
		o->result == FALL_DETECTED ? "FALL_DETECTED" : "ADL",
		(double)d->event.score, (double)d->logit_threshold,
		(double)d->event.features[0], (double)d->event.features[1],
		(double)d->event.features[2]);
	float f[3] = {(float)d->event.features[0], (float)d->event.features[1],
		      (float)d->event.features[2]};
	uint16_t trig_ago_ms = (uint16_t)MIN((d->event.decision - d->event.trigger) * SAMPLE_MS,
					     UINT16_MAX);

	if (o->result == FALL_DETECTED) {
		trace_start(sample_ms - (d->event.decision - d->event.trigger) * SAMPLE_MS);
	}
	if (o->result == FALL_DETECTED && cbs.imu_fall) {
		cbs.imu_fall((float)d->event.score, (float)d->logit_threshold);
	}
	if (o->result != FALL_DETECTED) {
		wf.adl++;
		if (IS_ENABLED(CONFIG_SN_EVLOG_ADL) && (double)d->event.score >= EV_ADL_MIN_SCORE) {
			event_log_add_at((uint32_t)sample_ms, EV_ADL, (float)d->event.score, (float)d->logit_threshold,
				      f, EV_NO_STD, EV_NO_DROP, EV_NO_DROP, trig_ago_ms);
		}
		return;
	}
	unsigned n_target = check_samples();

	if (n_target == 0) {
		event_log_add_at((uint32_t)sample_ms, EV_FALL, (float)d->event.score, (float)d->logit_threshold, f,
			      EV_NO_STD, EV_NO_DROP, EV_NO_DROP, trig_ago_ms);
		raise_fall((float)d->event.score, (float)d->logit_threshold);
		return;
	}
	if (confirm.active) {
		/* Already checking an earlier FALL. The stronger one decides: a stumble
		 * followed by the real fall must not be judged on the stumble's check. */
		if ((float)d->event.score <= confirm.score) {
			event_log_add_at((uint32_t)sample_ms, EV_FALL_BUSY, (float)d->event.score,
				      (float)d->logit_threshold, f, EV_NO_STD, EV_NO_DROP,
				      EV_NO_DROP, trig_ago_ms);
			return;
		}
		event_log_add_at((uint32_t)sample_ms, EV_FALL_BUSY, confirm.score, confirm.threshold, confirm.f, EV_NO_STD,
			      EV_NO_DROP, EV_NO_DROP, 0);
	}
	confirm = (struct confirm_state){
		.active = true,
		.n_target = n_target,
		/* Anchor to acquisition time, including time spent waiting in the FIFO. */
		.trigger_ms = sample_ms - (d->event.decision - d->event.trigger) * SAMPLE_MS,
		.score = (float)d->event.score,
		.threshold = (float)d->logit_threshold,
		.f = {f[0], f[1], f[2]},
	};
	confirm.have_pre = grav_pre(confirm.trigger_ms, confirm.pre_mg);
}

static void reset_measurement_history(void)
{
	measurement_clock = (struct sample_clock){0};
	confirm = (struct confirm_state){0};
	trace.active = false;
	grav_next = grav_n = grav_logged = 0;
	memset(grav_sum, 0, sizeof(grav_sum));
}

static bool reset_detection(void)
{
	reset_measurement_history();
	wf.has_prev = false;
	wf.resets++;
	return acquisition_reconfigure(&acq, &config);
}

static void report(void)
{
	int64_t now = k_uptime_get();

	if (now - wf.last_report < REPORT_INTERVAL_MS) {
		return;
	}
	ImuFifoStats st;
	long irq, irq_timeout;

	imu_fifo_get_stats(&st);
	imu_fifo_get_irq_stats(&irq, &irq_timeout);
	LOG_INF("in=%u out=%u triggers=%u falls=%u adl=%u resets=%u bus_err=%ld ovr=%ld drops=%ld "
		"irq=%ld irq_timeout=%ld peak=%ld age_max_ms=%u",
		wf.in, wf.out, wf.triggers, wf.falls, wf.adl, wf.resets,
		st.bus_errors, st.overruns, st.queue_drops, irq, irq_timeout, st.peak_entries, sample_age_max_ms);
	sample_age_max_ms = 0;
	wf.last_report = now;
}

#if defined(CONFIG_SN_POWERTEST)
#include <cmsis_core.h>
/* Bench: CPU cycles per sample through acquisition (resampler, detector and
 * on_sample), from the DWT counter. Read over SWD (nm zephyr.elf | grep
 * sn_fall_cycles). Interrupts that land inside a sample inflate mean and max;
 * min is the clean figure. */
volatile struct {
	uint32_t n;
	uint32_t min;
	uint32_t max;
	uint32_t float_build; /* 1 with CONFIG_SN_FALL_FLOAT */
	uint64_t total;
} sn_fall_cycles = {.min = UINT32_MAX, .float_build = IS_ENABLED(CONFIG_SN_FALL_FLOAT)};

static void cycles_init(void)
{
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static void cycles_add(uint32_t c)
{
	sn_fall_cycles.n++;
	sn_fall_cycles.total += c;
	sn_fall_cycles.min = MIN(sn_fall_cycles.min, c);
	sn_fall_cycles.max = MAX(sn_fall_cycles.max, c);
}
#endif

static void fall_thread(void *a, void *b, void *c)
{
	bool stalled = false;
	unsigned stalled_s = 0;

#if defined(CONFIG_SN_POWERTEST)
	cycles_init();
#endif

	while (1) {
		ImuFifoSample s;

		if (imu_fifo_get_sample(&s, K_MSEC(SAMPLE_TIMEOUT_MS)) != 0) {
			if (++stalled_s % IMU_REARM_AFTER_S == 0) {
				fall_task_imu_rearm(stalled_s);
			}
			if (!stalled) { /* once per stall */
				static const float none[3];

				event_log_add(EV_IMU_STALL, 0, 0, none, EV_NO_STD, EV_NO_DROP,
					      EV_NO_DROP, 0);
				stalled = true;
			}
			if (wf.has_prev && !reset_detection()) {
				LOG_ERR("could not reset acquisition");
				return;
			}
			LOG_WRN("no IMU samples");
			continue;
		}
		if (wf.has_prev && (s.stream != wf.stream || s.sequence != wf.next_seq)) {
			if (!reset_detection()) {
				LOG_ERR("could not reset acquisition");
				return;
			}
		}
		stalled = false;
		stalled_s = 0;
		wf.stream = s.stream;
		wf.next_seq = s.sequence + 1;
		wf.has_prev = true;
		wf.in++;

		input_measurement_ms = s.measurement_time_ms;
#if defined(CONFIG_SN_POWERTEST)
		uint32_t c0 = DWT->CYCCNT;
#endif
		AcquisitionResult r = acquisition_push_lsm6dsox_sample(
			&acq, s.xyz[0], s.xyz[1], s.xyz[2],
			(uint64_t)s.sequence * SENSOR_PERIOD_TICKS);
#if defined(CONFIG_SN_POWERTEST)
		cycles_add(DWT->CYCCNT - c0);
#endif

		if (r.status != TIMING_BUFFERED && r.status != TIMING_EMITTED) {
			reset_measurement_history();
			wf.resets++;
			if (!acq.configured) {
				LOG_ERR("acquisition stopped: invalid configuration");
				return;
			}
		}
		report();
	}
}

/* The detector state is large (doubles); give the thread room. */
K_THREAD_STACK_DEFINE(fall_stack, 4096);
static struct k_thread fall_thr;

void fall_task_imu_dump(void)
{
	static const struct {
		uint8_t reg;
		const char *name;
	} regs[] = {
		{IMU_WHO_AM_I, "WHO_AM_I"}, {IMU_CTRL1_XL, "CTRL1_XL"},
		{IMU_CTRL3_C, "CTRL3_C"}, {IMU_FIFO_CTRL3, "FIFO_CTRL3"},
		{IMU_FIFO_CTRL4, "FIFO_CTRL4"}, {IMU_FIFO_STAT1, "FIFO_STATUS1"},
		{IMU_FIFO_STAT2, "FIFO_STATUS2"},
	};

	LOG_INF("IMU registers (set up: WHO_AM_I 0x6c, CTRL1_XL 0x54, CTRL3_C 0x44, "
		"FIFO_CTRL3 0x05, FIFO_CTRL4 0x06):");
	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		uint8_t v = 0;
		int err = i2c_reg_read_byte_dt(&imu_i2c, regs[i].reg, &v);

		LOG_INF("  %-12s 0x%02x%s", regs[i].name, v, err ? "  (read failed)" : "");
	}
}

/* No samples for a while: the IMU may have reset (power dip, bus trouble) and
 * lost its setup, which imu_fifo.c's own retry (FIFO mode only) can't fix. Set
 * the accelerometer and FIFO up again, as imu_fifo.c does at start. */
void fall_task_imu_rearm(unsigned stalled_s)
{
	uint8_t xl = 0, c3 = 0;
	int err = i2c_reg_read_byte_dt(&imu_i2c, IMU_CTRL1_XL, &xl);

	LOG_WRN("no IMU samples for %u s (CTRL1_XL=0x%02x%s): setting the IMU up again",
		stalled_s, xl, err ? ", read failed" : "");
	err = i2c_reg_write_byte_dt(&imu_i2c, IMU_FIFO_CTRL4, 0);
	err |= i2c_reg_write_byte_dt(&imu_i2c, IMU_FIFO_CTRL3, IMU_ACCEL_BATCH_208HZ);
	err |= i2c_reg_read_byte_dt(&imu_i2c, IMU_CTRL3_C, &c3);
	err |= i2c_reg_write_byte_dt(&imu_i2c, IMU_CTRL3_C, c3 | IMU_BDU_AND_INCREMENT);
	err |= i2c_reg_write_byte_dt(&imu_i2c, IMU_CTRL1_XL, IMU_ACCEL_208HZ_16G);
	err |= i2c_reg_write_byte_dt(&imu_i2c, IMU_FIFO_CTRL4, IMU_FIFO_CONTINUOUS);
	if (err) {
		LOG_ERR("IMU setup again failed");
	}
}

int fall_task_start(const struct fall_task_cbs *c)
{
	int err;

	cbs = *c;
	err = sample_clock_selftest();
	if (err) {
		LOG_ERR("measurement clock self-test FAILED: %d", err);
		return -EIO;
	}
	LOG_INF("measurement clock self-test passed; diagnostic save delay %d ms",
		EV_SAVE_DELAY_MS);
	err = fall_workflow_selftest(&acq.detector);
	if (err) {
		LOG_ERR("detector self-test FAILED: %d", err);
		return -EIO;
	}
	err = fall_timing_selftest(&acq);
	if (err) {
		LOG_ERR("timing self-test FAILED: %d", err);
		return -EIO;
	}
	err = imu_fifo_start();
	if (err) {
		LOG_ERR("IMU FIFO setup failed: %d", err);
		return err;
	}
	if (!acquisition_init(&acq, &config, on_sample, NULL)) {
		LOG_ERR("acquisition config rejected");
		return -EINVAL;
	}
	wf.last_report = k_uptime_get();
	k_thread_create(&fall_thr, fall_stack, K_THREAD_STACK_SIZEOF(fall_stack), fall_thread,
			NULL, NULL, NULL, 6, K_FP_REGS, K_NO_WAIT);
	k_thread_name_set(&fall_thr, "fall");
	LOG_INF("fall detector running (208 Hz FIFO -> 200 Hz detector, threshold %.3f)",
		(double)acq.detector.logit_threshold);
	LOG_INF("fall checks: stillness %d ms (max %d mg), barometer %s (min drop %d cm)",
		CONFIG_SN_FALL_CONFIRM_MS, CONFIG_SN_FALL_STILL_MG,
		sn_baro_ready() ? "on" : "absent", BARO_MIN_DROP_CM);
	return 0;
}

void fall_task_hang_ref(int16_t out_mg[3], bool *calibrated)
{
	K_SPINLOCK(&grav_lock) {
		memcpy(out_mg, hang_mg, sizeof(hang_mg));
		if (calibrated) {
			*calibrated = hang_calibrated;
		}
	}
}

int fall_task_calibrate_hang(int16_t out_mg[3])
{
	float sum[3] = {0};
	bool still = true;
	int64_t newest_t = 0;

	K_SPINLOCK(&grav_lock) {
		if (grav_next < POSE_BINS) {
			still = false;
			K_SPINLOCK_BREAK;
		}
		const float *newest = grav_bins[(grav_next - 1) % GRAV_BINS].mg;

		newest_t = grav_bins[(grav_next - 1) % GRAV_BINS].t_ms;
		for (unsigned b = 0; b < POSE_BINS && still; b++) {
			const float *mg = grav_bins[(grav_next - 1 - b) % GRAV_BINS].mg;

			for (int k = 0; k < 3; k++) {
				still = still && fabsf(mg[k] - newest[k]) <= POSE_STILL_MG;
				sum[k] += mg[k];
			}
		}
	}
	/* A stale pose means the IMU stopped: nothing to calibrate from. Bins carry
	 * measurement time (sample_clock.h), up to a FIFO batch behind. */
	if (!still || k_uptime_get() - newest_t > 1500) {
		return -EAGAIN;
	}
	int16_t mg[3];

	for (int k = 0; k < 3; k++) {
		mg[k] = (int16_t)(sum[k] / POSE_BINS);
	}
	if (!about_1g(mg)) {
		return -ERANGE;
	}
	K_SPINLOCK(&grav_lock) {
		memcpy(hang_mg, mg, sizeof(hang_mg));
		hang_calibrated = true;
	}
	memcpy(out_mg, mg, sizeof(mg));
	return settings_save_one("snfall/hang", mg, sizeof(mg));
}
