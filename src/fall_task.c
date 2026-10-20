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
static fall_cb_t on_fall;

static struct {
	bool has_prev;
	uint32_t stream;
	uint32_t next_seq;
	unsigned in, out, triggers, falls, adl, resets;
	int64_t last_report;
} wf;

/* Stillness check after a FALL decision (CONFIG_SN_FALL_CONFIRM_MS):
 * std of |a| over the next window, 200 Hz samples. */
#define CONFIRM_SAMPLES (CONFIG_SN_FALL_CONFIRM_MS / 5)

struct confirm_state {
	bool active;
	unsigned n;
	double sum, sumsq;
	float score, threshold, f[3];
};
static struct confirm_state confirm;

static void confirm_sample(const AccelSample *a)
{
	double x = a->ax, y = a->ay, z = a->az;
	double m = sqrt(x * x + y * y + z * z);

	confirm.sum += m;
	confirm.sumsq += m * m;
	if (++confirm.n < CONFIRM_SAMPLES) {
		return;
	}
	double mean = confirm.sum / confirm.n;
	double var = confirm.sumsq / confirm.n - mean * mean;
	uint16_t std_mg = (uint16_t)MIN(sqrt(MAX(var, 0.0)) * 1000.0, 65535.0);
	bool still = std_mg <= CONFIG_SN_FALL_STILL_MG;

	confirm.active = false;
	LOG_INF("fall check: std=%u mg (max %u) -> %s", std_mg, CONFIG_SN_FALL_STILL_MG,
		still ? "STILL, alert" : "moving, rejected");
	event_log_add(still ? EV_FALL : EV_FALL_MOVING, confirm.score, confirm.threshold,
		      confirm.f, std_mg);
	if (still) {
		wf.falls++;
		if (on_fall) {
			on_fall(confirm.score, confirm.threshold);
		}
	}
}

static void on_sample(void *ctx, const AcquisitionOutput *o, const FallDetector *d)
{
	ARG_UNUSED(ctx);
	wf.out++;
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

	if (o->result != FALL_DETECTED) {
		wf.adl++;
		event_log_add(EV_ADL, (float)d->event.score, (float)d->logit_threshold, f,
			      EV_NO_STD);
		return;
	}
	if (CONFIRM_SAMPLES == 0) {
		event_log_add(EV_FALL, (float)d->event.score, (float)d->logit_threshold, f,
			      EV_NO_STD);
		wf.falls++;
		if (on_fall) {
			on_fall((float)d->event.score, (float)d->logit_threshold);
		}
		return;
	}
	if (confirm.active) {
		/* Already checking an earlier FALL; that one decides. */
		event_log_add(EV_FALL_BUSY, (float)d->event.score, (float)d->logit_threshold, f,
			      EV_NO_STD);
		return;
	}
	confirm = (struct confirm_state){
		.active = true,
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

int fall_task_start(fall_cb_t cb)
{
	int err;

	on_fall = cb;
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
	return 0;
}
