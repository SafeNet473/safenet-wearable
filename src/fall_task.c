/* Fall detector thread: fall_algo/src/main.c's workflow without the LED or
 * the bench printouts' per-second spam (one line every 10 s instead).
 * Keep this in step with that file if its reset/gap policy changes. */
#include <math.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "acquisition.h"
#include "fall_selftest.h"
#include "imu_fifo.h"
#include "fall_task.h"
#include "event_log.h"
#include "sn_baro.h"

LOG_MODULE_REGISTER(fall, LOG_LEVEL_INF);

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

static struct {
	bool has_prev;
	uint32_t stream;
	uint32_t next_seq;
	unsigned in, out, triggers, falls, adl, resets;
	int64_t last_report;
} wf;

/* Checks after a classifier FALL, ANDed (each one off when its setting is 0):
 *   stillness  std of |a| over the check (CONFIG_SN_FALL_CONFIRM_MS)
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
	LOG_INF("BARO h=%d cm drop=%s cm T=%.2f C n=%u err=%u gap=%u ms nodata=%u/%u/%u",
		(int)((h - ref_m) * 100.0f), d, (double)st.temp_c, st.samples, st.read_errors,
		st.max_gap_ms, st.nodata_few, st.nodata_gap, st.nodata_edge);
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

	int16_t drop = baro_drop_cm(now - BARO_WATCH_PRE_MS, now - BARO_WATCH_PRE_MS + 1000,
				    now - BARO_POST_MS, now);

	baro_log(now, drop);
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

static void raise_fall(float score, float threshold)
{
	wf.falls++;
	if (cbs.fall) {
		cbs.fall(score, threshold);
	}
}

static void confirm_sample(const AccelSample *a)
{
	double x = a->ax, y = a->ay, z = a->az;
	double m = sqrt(x * x + y * y + z * z);

	confirm.sum += m;
	confirm.sumsq += m * m;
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

	int64_t now = k_uptime_get();
	int16_t drop = baro_drop_cm(confirm.trigger_ms - BARO_PRE_START_MS,
				    confirm.trigger_ms - BARO_PRE_END_MS,
				    now - MIN(BARO_POST_MS, (int64_t)confirm.n * SAMPLE_MS), now);
	int16_t max_drop = baro_max_drop_cm(confirm.trigger_ms, now);
	bool dropped = BARO_MIN_DROP_CM == 0 || drop == EV_NO_DROP || drop >= BARO_MIN_DROP_CM;
	enum ev_kind kind = !still ? EV_FALL_MOVING : !dropped ? EV_FALL_NO_DROP : EV_FALL;

	if (drop == EV_NO_DROP) {
		LOG_INF("fall check: std=%u mg (max %u), baro drop n/a (min %d cm) -> %s",
			std_mg, CONFIG_SN_FALL_STILL_MG, BARO_MIN_DROP_CM,
			kind == EV_FALL ? "ALERT" : "moving, rejected");
	} else {
		LOG_INF("fall check: std=%u mg (max %u), baro drop %d cm (max %d, min %d) -> %s",
			std_mg, CONFIG_SN_FALL_STILL_MG, drop, max_drop, BARO_MIN_DROP_CM,
			kind == EV_FALL ? "ALERT" : !still ? "moving, rejected"
							     : "no drop, rejected");
	}
	event_log_add(kind, confirm.score, confirm.threshold, confirm.f, std_mg, drop, max_drop);
	if (kind == EV_FALL) {
		raise_fall(confirm.score, confirm.threshold);
	}
}

static void on_sample(void *ctx, const AcquisitionOutput *o, const FallDetector *d)
{
	ARG_UNUSED(ctx);
	wf.out++;
	baro_watch();
	if (confirm.active) {
		confirm_sample(&o->sample);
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

	if (o->result == FALL_DETECTED && cbs.imu_fall) {
		cbs.imu_fall((float)d->event.score, (float)d->logit_threshold);
	}
	if (o->result != FALL_DETECTED) {
		wf.adl++;
		if (IS_ENABLED(CONFIG_SN_EVLOG_ADL)) {
			event_log_add(EV_ADL, (float)d->event.score, (float)d->logit_threshold,
				      f, EV_NO_STD, EV_NO_DROP, EV_NO_DROP);
		}
		return;
	}
	unsigned n_target = check_samples();

	if (n_target == 0) {
		event_log_add(EV_FALL, (float)d->event.score, (float)d->logit_threshold, f,
			      EV_NO_STD, EV_NO_DROP, EV_NO_DROP);
		raise_fall((float)d->event.score, (float)d->logit_threshold);
		return;
	}
	if (confirm.active) {
		/* Already checking an earlier FALL; that one decides. */
		event_log_add(EV_FALL_BUSY, (float)d->event.score, (float)d->logit_threshold, f,
			      EV_NO_STD, EV_NO_DROP, EV_NO_DROP);
		return;
	}
	confirm = (struct confirm_state){
		.active = true,
		.n_target = n_target,
		/* The decision sample is arriving now; trigger was this many samples earlier. */
		.trigger_ms = k_uptime_get() - (d->event.decision - d->event.trigger) * SAMPLE_MS,
		.score = (float)d->event.score,
		.threshold = (float)d->logit_threshold,
		.f = {f[0], f[1], f[2]},
	};
}

static bool reset_detection(void)
{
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

	imu_fifo_get_stats(&st);
	LOG_INF("in=%u out=%u triggers=%u falls=%u adl=%u resets=%u bus_err=%ld ovr=%ld drops=%ld",
		wf.in, wf.out, wf.triggers, wf.falls, wf.adl, wf.resets,
		st.bus_errors, st.overruns, st.queue_drops);
	wf.last_report = now;
}

static void fall_thread(void *a, void *b, void *c)
{
	while (1) {
		ImuFifoSample s;

		if (imu_fifo_get_sample(&s, K_MSEC(SAMPLE_TIMEOUT_MS)) != 0) {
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
		wf.stream = s.stream;
		wf.next_seq = s.sequence + 1;
		wf.has_prev = true;
		wf.in++;

		AcquisitionResult r = acquisition_push_lsm6dsox_sample(
			&acq, s.xyz[0], s.xyz[1], s.xyz[2],
			(uint64_t)s.sequence * SENSOR_PERIOD_TICKS);

		if (r.status != TIMING_BUFFERED && r.status != TIMING_EMITTED) {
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

int fall_task_start(const struct fall_task_cbs *c)
{
	int err;

	cbs = *c;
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
