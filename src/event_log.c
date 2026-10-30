#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>

#include "event_log.h"

LOG_MODULE_REGISTER(evlog, LOG_LEVEL_INF);

struct ev {
	uint32_t t_ms;   /* uptime at the decision */
	uint16_t boot;   /* which power-up it happened in */
	uint8_t kind;    /* enum ev_kind */
	uint8_t rsv;
	uint16_t std_mg; /* stillness check: std of |a|, EV_NO_STD if not run */
	int16_t drop_cm; /* barometer drop, EV_NO_DROP if not measured */
	int16_t max_drop_cm;
	uint16_t rsv3;
	float score;
	float threshold;
	float f[3];      /* ga_C2, jerk_abs_mean, ga_parallel_peak */
};

struct log_blob {
	uint32_t total;  /* events ever logged; ring index = total % LEN */
	uint16_t boot;
	uint16_t rsv;
	uint32_t cause[16]; /* reset cause by boot % 16 */
	struct ev ring[EVENT_LOG_LEN];
};
static struct log_blob log_data;

static struct k_mutex lock;

static int log_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (strcmp(name, "data") == 0 && len == sizeof(log_data)) {
		return read_cb(cb_arg, &log_data, sizeof(log_data)) < 0 ? -EIO : 0;
	}
	return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(snlog, "snlog", NULL, log_set, NULL, NULL);

static void save_work_handler(struct k_work *work)
{
	static struct log_blob copy;

	k_mutex_lock(&lock, K_FOREVER);
	copy = log_data;
	k_mutex_unlock(&lock);

	int err = settings_save_one("snlog/data", &copy, sizeof(copy));

	if (err) {
		LOG_ERR("save: %d", err);
	}
}
static K_WORK_DEFINE(save_work, save_work_handler);

void event_log_dump(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	uint32_t n = MIN(log_data.total, EVENT_LOG_LEN);

	static const char *const kind_name[] = {"ADL", "FALL", "FALL_MOVING", "FALL_BUSY",
						    "FALL_NO_DROP", "IMU_MISSING"};

	LOG_INF("EVLOG begin: %u events stored (of %u ever), this is boot %u", n,
		log_data.total, log_data.boot);
	/* Reset causes (hwinfo RESET_*): 0 = power-on (nRF sets no flag: power was
	 * cut), 0x1 pin, 0x2 software (crash reboot or debugger reset), 0x4 brownout,
	 * 0x10 watchdog, 0x20 debug, 0x100 CPU lockup. */
	for (int b = MAX((int)log_data.boot - 15, 1); b <= log_data.boot; b++) {
		LOG_INF("EVLOG boot=%d reset_cause=0x%x", b, log_data.cause[b % 16]);
		k_msleep(15);
	}
	for (uint32_t i = log_data.total - n; i < log_data.total; i++) {
		const struct ev *e = &log_data.ring[i % EVENT_LOG_LEN];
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
			"still_mg=%s drop_cm=%s max_drop_cm=%s", i, e->boot, e->t_ms / 1000, e->t_ms % 1000,
			e->kind < ARRAY_SIZE(kind_name) ? kind_name[e->kind] : "?",
			(double)e->score, (double)e->threshold, (double)e->f[0],
			(double)e->f[1], (double)e->f[2], std, drop, max_drop);
		/* Deferred logging: one ~170-char line is ~15 ms on the 115200 UART;
		 * 15 ms here overran the log buffer and garbled the dump. */
		k_msleep(40);
	}
	LOG_INF("EVLOG end");
	k_mutex_unlock(&lock);
}

void event_log_init(uint32_t reset_cause)
{
	k_mutex_init(&lock);
	log_data.boot++;
	log_data.cause[log_data.boot % 16] = reset_cause;
	event_log_dump();
	k_work_submit(&save_work);
}

void event_log_add(enum ev_kind kind, float score, float threshold, const float features[3],
		   uint16_t still_std_mg, int16_t drop_cm, int16_t max_drop_cm)
{
	k_mutex_lock(&lock, K_FOREVER);
	log_data.ring[log_data.total % EVENT_LOG_LEN] = (struct ev){
		.t_ms = (uint32_t)k_uptime_get(),
		.boot = log_data.boot,
		.kind = kind,
		.std_mg = still_std_mg,
		.drop_cm = drop_cm,
		.max_drop_cm = max_drop_cm,
		.score = score,
		.threshold = threshold,
		.f = {features[0], features[1], features[2]},
	};
	log_data.total++;
	k_mutex_unlock(&lock);
	k_work_submit(&save_work);
}
