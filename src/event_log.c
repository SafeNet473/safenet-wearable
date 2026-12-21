#include <string.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>

#include "event_log.h"
#include "sn_call.h"

LOG_MODULE_REGISTER(evlog, LOG_LEVEL_INF);

struct ev {
	uint32_t t_ms;   /* uptime at the decision */
	uint16_t boot;   /* which power-up it happened in */
	uint8_t kind;    /* enum ev_kind */
	uint8_t rsv;
	uint16_t std_mg; /* stillness check: std of |a|, EV_NO_STD if not run */
	int16_t drop_cm; /* barometer drop, EV_NO_DROP if not measured */
	int16_t max_drop_cm;
	uint16_t trig_ago_ms; /* detector trigger this long before t_ms */
	float score;
	float threshold;
	float f[3];      /* ga_C2, jerk_abs_mean, ga_parallel_peak */
};

enum { RING_FALL, RING_BARO, RING_ADL, RING_COUNT };

static const uint32_t ring_len[RING_COUNT] = {EV_FALL_LOG_LEN, EV_BARO_LOG_LEN, EV_ADL_LOG_LEN};

/* The fall ring is a value of its own, so a fall session (15 falls plus the
 * moves around them made ~50 entries in 18 min on 2026-11-23) fits; the
 * barometer and ADL rings share the boot bookkeeping. */
struct log_blob {
	uint32_t total[RING_COUNT]; /* entries ever logged; index = total % LEN */
	uint16_t boot;
	uint16_t rsv;
	uint32_t cause[16]; /* reset cause by boot % 16 */
	struct ev baro[EV_BARO_LOG_LEN];
};
/* An NVS value has to fit in one 4 kB sector. */
BUILD_ASSERT(sizeof(struct log_blob) <= 3800);
static struct log_blob log_data;

struct fall_blob {
	struct ev ring[EV_FALL_LOG_LEN];
};
BUILD_ASSERT(sizeof(struct fall_blob) <= 3800);
static struct fall_blob fall_data;

struct adl_blob {
	struct ev ring[EV_ADL_LOG_LEN];
};
BUILD_ASSERT(sizeof(struct adl_blob) <= 3800);
static struct adl_blob adl_data;

static struct ev *ring_slot(struct log_blob *d, struct fall_blob *f, struct adl_blob *a, int r,
			    uint32_t i)
{
	struct ev *base = r == RING_FALL ? f->ring : r == RING_BARO ? d->baro : a->ring;

	return &base[i % ring_len[r]];
}

struct trace {
	uint32_t trigger_ms;
	uint16_t boot;
	int16_t cm[EV_TRACE_BINS];
};

struct trace_blob {
	uint32_t total;
	struct trace ring[EV_TRACE_LEN];
};
BUILD_ASSERT(sizeof(struct trace_blob) <= 3800);
static struct trace_blob trace_data;

/* Parallel to the fall ring. */
struct tilt {
	bool valid;
	int16_t pre_mg[3], post_mg[3];
	int16_t deg;
};
static struct tilt tilt_data[EV_FALL_LOG_LEN];

struct pose {
	uint32_t t_ms;
	uint16_t boot;
	int16_t mg[3];
	int16_t height_cm;
};

struct pose_blob {
	uint32_t total;
	struct pose ring[EV_POSE_LEN];
};
BUILD_ASSERT(sizeof(struct pose_blob) <= 3800);
BUILD_ASSERT(sizeof(struct tilt) * EV_FALL_LOG_LEN <= 3800);
static struct pose_blob pose_data;

static struct k_mutex lock;
static bool have_data3;

/* The data2 layout began with the same header, so its boot count and reset
 * causes carry over. */
struct old_header {
	uint32_t total[RING_COUNT];
	uint16_t boot;
	uint16_t rsv;
	uint32_t cause[16];
};
static struct old_header old_hdr;
static bool have_old_hdr;

static int log_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	/* data4/fall/adl/tilt2: the 2026-11-23 layout. Of the older data2/data3
	 * only the boot count is kept; they and the old tilt are deleted at init. */
	if (strcmp(name, "data4") == 0 && len == sizeof(log_data)) {
		have_data3 = true;
		return read_cb(cb_arg, &log_data, sizeof(log_data)) < 0 ? -EIO : 0;
	}
	if (strcmp(name, "adl") == 0 && len == sizeof(adl_data)) {
		return read_cb(cb_arg, &adl_data, sizeof(adl_data)) < 0 ? -EIO : 0;
	}
	if ((strcmp(name, "data2") == 0 || strcmp(name, "data3") == 0) &&
	    len >= sizeof(old_hdr) && !have_old_hdr) {
		have_old_hdr = read_cb(cb_arg, &old_hdr, sizeof(old_hdr)) == sizeof(old_hdr);
		return 0;
	}
	if (strcmp(name, "fall") == 0 && len == sizeof(fall_data)) {
		return read_cb(cb_arg, &fall_data, sizeof(fall_data)) < 0 ? -EIO : 0;
	}
	if (strcmp(name, "pose") == 0 && len == sizeof(pose_data)) {
		return read_cb(cb_arg, &pose_data, sizeof(pose_data)) < 0 ? -EIO : 0;
	}
	if (strcmp(name, "tilt2") == 0 && len == sizeof(tilt_data)) {
		return read_cb(cb_arg, tilt_data, sizeof(tilt_data)) < 0 ? -EIO : 0;
	}
	if (strcmp(name, "trace2") == 0 && len == sizeof(trace_data)) {
		return read_cb(cb_arg, &trace_data, sizeof(trace_data)) < 0 ? -EIO : 0;
	}
	return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(snlog, "snlog", NULL, log_set, NULL, NULL);

static void save_work_handler(struct k_work *work)
{
	static struct log_blob copy;
	static struct fall_blob fall_copy;
	static struct adl_blob adl_copy;
	static uint32_t saved_adl;
	static struct trace_blob trace_copy;
	static uint32_t saved_traces;
	static struct tilt tilt_copy[EV_FALL_LOG_LEN];
	static struct pose_blob pose_copy;
	static uint32_t saved_poses;
	int64_t started_ms = k_uptime_get();
	unsigned attempted_bytes = sizeof(copy) + sizeof(fall_copy) + sizeof(tilt_copy);
	unsigned errors = 0;

	/* Not while a call link is up: writing and erasing flash takes radio time
	 * from it. The events stay in RAM until the call ends. */
	enum sn_call_state cs = sn_call_state();

	if (cs == SN_CALL_PROBING || cs == SN_CALL_LIVE) {
		k_work_reschedule(k_work_delayable_from_work(work), K_SECONDS(5));
		return;
	}
	k_mutex_lock(&lock, K_FOREVER);
	copy = log_data;
	fall_copy = fall_data;
	adl_copy = adl_data;
	trace_copy = trace_data;
	memcpy(tilt_copy, tilt_data, sizeof(tilt_copy));
	pose_copy = pose_data;
	k_mutex_unlock(&lock);

	int err = settings_save_one("snlog/data4", &copy, sizeof(copy));

	if (err) {
		errors++;
		LOG_ERR("save: %d", err);
	}
	if (copy.total[RING_ADL] != saved_adl) {
		attempted_bytes += sizeof(adl_copy);
		err = settings_save_one("snlog/adl", &adl_copy, sizeof(adl_copy));
		if (err) {
			errors++;
			LOG_ERR("save adl: %d", err);
		} else {
			saved_adl = copy.total[RING_ADL];
		}
	}
	err = settings_save_one("snlog/fall", &fall_copy, sizeof(fall_copy));
	if (err) {
		errors++;
		LOG_ERR("save fall: %d", err);
	}
	err = settings_save_one("snlog/tilt2", tilt_copy, sizeof(tilt_copy));
	if (err) {
		errors++;
		LOG_ERR("save tilt: %d", err);
	}
	if (pose_copy.total != saved_poses) {
		attempted_bytes += sizeof(pose_copy);
		err = settings_save_one("snlog/pose", &pose_copy, sizeof(pose_copy));
		if (err) {
			errors++;
			LOG_ERR("save pose: %d", err);
		} else {
			saved_poses = pose_copy.total;
		}
	}
	if (trace_copy.total != saved_traces) {
		attempted_bytes += sizeof(trace_copy);
		err = settings_save_one("snlog/trace2", &trace_copy, sizeof(trace_copy));
		if (err) {
			errors++;
			LOG_ERR("save trace: %d", err);
		} else {
			saved_traces = trace_copy.total;
		}
	}
	if (IS_ENABLED(CONFIG_SN_PERF_METRICS)) {
		LOG_INF("PERF diagnostic_save elapsed_ms=%u attempted_payload_bytes=%u errors=%u",
			(unsigned)(k_uptime_get() - started_ms), attempted_bytes, errors);
	}
}
/* Coalesce diagnostics from the first pending request, without postponing its
 * deadline on every event. Boot bookkeeping below is saved immediately.
 * Payload bytes above exclude NVS metadata/erases and unchanged-value skips. */
static K_WORK_DELAYABLE_DEFINE(save_work, save_work_handler);

void event_log_dump(void)
{
	/* A copy: the printing takes seconds and must not block event_log_add(). */
	static struct log_blob d;
	static struct fall_blob fd;
	static struct adl_blob ad;
	static struct trace_blob tr;
	static struct tilt ti[EV_FALL_LOG_LEN];
	static struct pose_blob po;
	uint32_t next[RING_COUNT], left = 0;

	k_mutex_lock(&lock, K_FOREVER);
	d = log_data;
	fd = fall_data;
	ad = adl_data;
	tr = trace_data;
	memcpy(ti, tilt_data, sizeof(ti));
	po = pose_data;
	k_mutex_unlock(&lock);

	static const char *const kind_name[] = {"ADL", "FALL", "FALL_MOVING", "FALL_BUSY",
						    "FALL_NO_DROP", "IMU_MISSING", "BARO_DROP",
						    "BARO_RISE", "BARO_STALL", "FALL_ARM_DOWN",
						    "FALL_REPEAT", "IMU_STALL", "FALL_ARM_UP",
						    "GREEN", "CANCEL", "LIVE", "TOUCH_ON",
						    "TOUCH_OFF", "WORN", "NOT_WORN", "WEAR_RECAL",
						    "MOTION"};

	for (int r = 0; r < RING_COUNT; r++) {
		uint32_t n = MIN(d.total[r], ring_len[r]);

		next[r] = d.total[r] - n;
		left += n;
	}
	LOG_INF("EVLOG begin: %u stored (fall %u, baro %u, adl %u ever), this is boot %u", left,
		d.total[RING_FALL], d.total[RING_BARO], d.total[RING_ADL], d.boot);
	/* Reset causes (hwinfo RESET_*): 0 = power-on (nRF sets no flag: power was
	 * cut), 0x1 pin, 0x2 software (crash reboot or debugger reset), 0x4 brownout,
	 * 0x10 watchdog, 0x20 debug, 0x100 CPU lockup. */
	for (int b = MAX((int)d.boot - 15, 1); b <= d.boot; b++) {
		LOG_INF("EVLOG boot=%d reset_cause=0x%x", b, d.cause[b % 16]);
		k_msleep(15);
	}
	for (uint32_t i = 0; left > 0; i++, left--) {
		/* The oldest remaining entry of the three rings. */
		const struct ev *e = NULL;
		int from = 0;

		for (int r = 0; r < RING_COUNT; r++) {
			if (next[r] == d.total[r]) {
				continue;
			}
			const struct ev *c = ring_slot(&d, &fd, &ad, r, next[r]);

			if (!e || c->boot < e->boot || (c->boot == e->boot && c->t_ms < e->t_ms)) {
				e = c;
				from = r;
			}
		}
		uint32_t slot = next[from] % ring_len[from];

		next[from]++;

		char std[8] = "-", drop[8] = "-", max_drop[8] = "-";

		if (e->std_mg != EV_NO_STD) {
			snprintk(std, sizeof(std), "%u", e->std_mg);
		}
		if (e->drop_cm != EV_NO_DROP) {
			snprintk(drop, sizeof(drop), "%d", e->drop_cm);
		}
		if (e->max_drop_cm != EV_NO_DROP) {
			snprintk(max_drop, sizeof(max_drop), "%d", e->max_drop_cm);
		}
		LOG_INF("EVLOG #%u boot=%u t=%u.%03us %s score=%.3f thr=%.3f f=[%.4f %.4f %.4f] "
			"still_mg=%s drop_cm=%s max_drop_cm=%s trig_ago_ms=%u", i, e->boot,
			e->t_ms / 1000, e->t_ms % 1000,
			e->kind < ARRAY_SIZE(kind_name) ? kind_name[e->kind] : "?",
			(double)e->score, (double)e->threshold, (double)e->f[0],
			(double)e->f[1], (double)e->f[2], std, drop, max_drop, e->trig_ago_ms);
		if (from == RING_FALL && ti[slot].valid) {
			const struct tilt *g = &ti[slot];

			LOG_INF("EVTILT boot=%u t=%u.%03us pre=[%d %d %d] post=[%d %d %d] deg=%d",
				e->boot, e->t_ms / 1000, e->t_ms % 1000, g->pre_mg[0], g->pre_mg[1],
				g->pre_mg[2], g->post_mg[0], g->post_mg[1], g->post_mg[2], g->deg);
			/* Without this pause the EVLOG+EVTILT pair overran the log
			 * buffer and ~1 line in 10 was dropped (2026-11-23 dump). */
			k_msleep(40);
		}
		/* Deferred logging: one ~170-char line is ~15 ms on the 115200 UART;
		 * 15 ms here overran the log buffer and garbled the dump. */
		k_msleep(40);
	}
	for (uint32_t i = tr.total - MIN(tr.total, EV_TRACE_LEN); i < tr.total; i++) {
		const struct trace *t = &tr.ring[i % EV_TRACE_LEN];
		char line[EV_TRACE_BINS * 7 + 1];
		size_t len = 0;

		for (int b = 0; b < EV_TRACE_BINS; b++) {
			if (t->cm[b] == EV_NO_DROP) {
				len += snprintk(line + len, sizeof(line) - len, " x");
			} else {
				len += snprintk(line + len, sizeof(line) - len, " %d", t->cm[b]);
			}
		}
		LOG_INF("EVTRACE boot=%u t=%u.%03us step_ms=%d pre=%d cm=%s", t->boot,
			t->trigger_ms / 1000, t->trigger_ms % 1000, EV_TRACE_STEP_MS,
			EV_TRACE_PRE_BINS, line);
		k_msleep(40);
	}
	for (uint32_t i = po.total - MIN(po.total, EV_POSE_LEN); i < po.total; i++) {
		const struct pose *p = &po.ring[i % EV_POSE_LEN];

		LOG_INF("EVPOSE boot=%u t=%u.%03us g=[%d %d %d] h_cm=%d", p->boot, p->t_ms / 1000,
			p->t_ms % 1000, p->mg[0], p->mg[1], p->mg[2], p->height_cm);
		k_msleep(40);
	}
	LOG_INF("EVLOG end");
}

#if IS_ENABLED(CONFIG_UART_LINE_CTRL)
#define DUMP_POLL_MS   250
#define DUMP_SETTLE_MS 500

/* Dump when a terminal opens the USB port (DTR goes high). */
static void dump_thread(void *a, void *b, void *c)
{
	const struct device *console = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	bool was_open = false;

	/* The log thread starts at CONFIG_LOG_PROCESS_THREAD_STARTUP_DELAY_MS; a dump
	 * before that overruns the log buffer and loses its oldest lines. */
	k_msleep(CONFIG_LOG_PROCESS_THREAD_STARTUP_DELAY_MS + 1000);

	while (1) {
		uint32_t dtr = 0;
		bool open = uart_line_ctrl_get(console, UART_LINE_CTRL_DTR, &dtr) == 0 && dtr;

		if (open && !was_open) {
			k_msleep(DUMP_SETTLE_MS);
			event_log_dump();
		}
		was_open = open;
		k_msleep(DUMP_POLL_MS);
	}
}
K_THREAD_DEFINE(evlog_dump, 2048, dump_thread, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
		0, K_TICKS_FOREVER);
#endif

void event_log_init(uint32_t reset_cause)
{
	k_mutex_init(&lock);
	if (!have_data3 && have_old_hdr) {
		log_data.boot = old_hdr.boot;
		memcpy(log_data.cause, old_hdr.cause, sizeof(log_data.cause));
	}
	if (have_old_hdr) {
		(void)settings_delete("snlog/data2");
		(void)settings_delete("snlog/data3");
		(void)settings_delete("snlog/tilt");
		(void)settings_delete("snlog/trace");
	}
	log_data.boot++;
	log_data.cause[log_data.boot % 16] = reset_cause;
#if IS_ENABLED(CONFIG_UART_LINE_CTRL)
	k_thread_start(evlog_dump);
#else
	event_log_dump();
#endif
	k_work_schedule(&save_work, K_NO_WAIT);
}

void event_log_tilt(const int16_t pre_mg[3], const int16_t post_mg[3], int16_t deg)
{
	k_mutex_lock(&lock, K_FOREVER);

	struct tilt *g = &tilt_data[(log_data.total[RING_FALL] - 1) % EV_FALL_LOG_LEN];

	g->valid = true;
	memcpy(g->pre_mg, pre_mg, sizeof(g->pre_mg));
	memcpy(g->post_mg, post_mg, sizeof(g->post_mg));
	g->deg = deg;
	k_mutex_unlock(&lock);
}

void event_log_pose(const int16_t mg[3], int16_t height_cm)
{
	event_log_pose_at((uint32_t)k_uptime_get(), mg, height_cm);
}

void event_log_pose_at(uint32_t t_ms, const int16_t mg[3], int16_t height_cm)
{
	k_mutex_lock(&lock, K_FOREVER);

	struct pose *p = &pose_data.ring[pose_data.total % EV_POSE_LEN];

	p->t_ms = t_ms;
	p->boot = log_data.boot;
	memcpy(p->mg, mg, sizeof(p->mg));
	p->height_cm = height_cm;
	pose_data.total++;
	k_mutex_unlock(&lock);
	k_work_schedule(&save_work, K_MSEC(EV_SAVE_DELAY_MS));
}

void event_log_trace(uint32_t trigger_ms, const int16_t cm[EV_TRACE_BINS])
{
	k_mutex_lock(&lock, K_FOREVER);

	struct trace *t = &trace_data.ring[trace_data.total % EV_TRACE_LEN];

	t->trigger_ms = trigger_ms;
	t->boot = log_data.boot;
	memcpy(t->cm, cm, sizeof(t->cm));
	trace_data.total++;
	k_mutex_unlock(&lock);
	k_work_schedule(&save_work, K_MSEC(EV_SAVE_DELAY_MS));
}

void event_log_add(enum ev_kind kind, float score, float threshold, const float features[3],
		   uint16_t still_std_mg, int16_t drop_cm, int16_t max_drop_cm,
		   uint16_t trig_ago_ms)
{
	event_log_add_at((uint32_t)k_uptime_get(), kind, score, threshold, features,
			 still_std_mg, drop_cm, max_drop_cm, trig_ago_ms);
}

void event_log_add_at(uint32_t t_ms, enum ev_kind kind, float score, float threshold,
		      const float features[3], uint16_t still_std_mg, int16_t drop_cm,
		      int16_t max_drop_cm, uint16_t trig_ago_ms)
{
	int r = kind == EV_ADL || kind >= EV_TOUCH_ON ? RING_ADL
		: kind == EV_BARO_DROP || kind == EV_BARO_RISE || kind == EV_BARO_STALL ? RING_BARO
		: RING_FALL;

	k_mutex_lock(&lock, K_FOREVER);
	if (r == RING_FALL) {
		tilt_data[log_data.total[r] % EV_FALL_LOG_LEN].valid = false;
	}
	*ring_slot(&log_data, &fall_data, &adl_data, r, log_data.total[r]) = (struct ev){
		.t_ms = t_ms,
		.boot = log_data.boot,
		.kind = kind,
		.std_mg = still_std_mg,
		.drop_cm = drop_cm,
		.max_drop_cm = max_drop_cm,
		.trig_ago_ms = trig_ago_ms,
		.score = score,
		.threshold = threshold,
		.f = {features[0], features[1], features[2]},
	};
	log_data.total[r]++;
	k_mutex_unlock(&lock);
	k_work_schedule(&save_work, K_MSEC(EV_SAVE_DELAY_MS));
}
