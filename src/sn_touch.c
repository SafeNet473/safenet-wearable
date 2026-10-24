/* AT42QT1010 touch key: GPIO edge -> debounce -> PRESS / HOLD / RELEASE.
 * See sn_touch.h. */
#include "sn_touch.h"

#include <errno.h>

static void emit(struct sn_touch *t, enum sn_touch_event type, uint32_t t_ms,
		 uint32_t held_ms, bool recal)
{
	const struct sn_touch_evt evt = {
		.type = type, .t_ms = t_ms, .held_ms = held_ms, .recal = recal,
	};

	if (t->cb) {
		t->cb(t, &evt, t->user);
	}
}

/* ISR: only note the time and (re)start the settle timer. */
static void edge_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	struct sn_touch *t = CONTAINER_OF(cb, struct sn_touch, gpio_cb);

	t->stats.edges++;
	atomic_set(&t->edge_ms, (atomic_val_t)k_uptime_get_32());
	k_work_reschedule(&t->settle_work, K_MSEC(t->cfg.debounce_ms));
}

/* debounce_ms after the last edge: act on the level if it changed. */
static void settle_handler(struct k_work *work)
{
	struct sn_touch *t = CONTAINER_OF(k_work_delayable_from_work(work),
					  struct sn_touch, settle_work);
	int level = gpio_pin_get_dt(&t->cfg.out);
	uint32_t edge = (uint32_t)atomic_get(&t->edge_ms);

	if (level < 0 || !t->enabled) {
		return;
	}
	if ((bool)level == t->touched) {
		t->stats.glitches++;
		return;
	}

	t->touched = level;
	if (t->touched) {
		t->press_ms = edge;
		t->stats.presses++;
		k_work_reschedule(&t->hold_work, K_MSEC(t->cfg.hold_ms - t->cfg.debounce_ms));
		emit(t, SN_TOUCH_PRESS, edge, 0, false);
	} else {
		uint32_t held = edge - t->press_ms;
		bool recal = held >= t->cfg.max_on_ms;

		k_work_cancel_delayable(&t->hold_work);
		if (recal) {
			t->stats.recals++;
		}
		emit(t, SN_TOUCH_RELEASE, edge, held, recal);
	}
}

static void hold_handler(struct k_work *work)
{
	struct sn_touch *t = CONTAINER_OF(k_work_delayable_from_work(work),
					  struct sn_touch, hold_work);
	uint32_t now = k_uptime_get_32();

	if (!t->enabled || !t->touched) {
		return;
	}
	t->stats.holds++;
	emit(t, SN_TOUCH_HOLD, now, now - t->press_ms, false);
}

int sn_touch_init(struct sn_touch *t, const struct sn_touch_config *cfg,
		  sn_touch_cb_t cb, void *user)
{
	int err;

	*t = (struct sn_touch){ .cfg = *cfg, .cb = cb, .user = user };
	if (!t->cfg.debounce_ms) {
		t->cfg.debounce_ms = SN_TOUCH_DEBOUNCE_MS;
	}
	if (!t->cfg.hold_ms) {
		t->cfg.hold_ms = SN_TOUCH_HOLD_MS;
	}
	if (t->cfg.hold_ms <= t->cfg.debounce_ms) {
		return -EINVAL;
	}
	if (!t->cfg.max_on_ms) {
		t->cfg.max_on_ms = SN_TOUCH_MAX_ON_MS;
	}
	if (!gpio_is_ready_dt(&t->cfg.out)) {
		return -ENODEV;
	}

	err = gpio_pin_configure_dt(&t->cfg.out, GPIO_INPUT);
	if (err) {
		return err;
	}
	k_work_init_delayable(&t->settle_work, settle_handler);
	k_work_init_delayable(&t->hold_work, hold_handler);
	gpio_init_callback(&t->gpio_cb, edge_isr, BIT(t->cfg.out.pin));
	err = gpio_add_callback_dt(&t->cfg.out, &t->gpio_cb);
	if (err) {
		return err;
	}

	err = gpio_pin_get_dt(&t->cfg.out);
	if (err < 0) {
		return err;
	}
	t->touched = err;
	t->press_ms = k_uptime_get_32();
	return 0;
}

int sn_touch_enable(struct sn_touch *t, bool on)
{
	int err;

	if (on == t->enabled) {
		return 0;
	}
	if (on) {
		int level = gpio_pin_get_dt(&t->cfg.out);

		if (level < 0) {
			return level;
		}
		/* Start from the current level: no events for what happened while off. */
		t->touched = level;
		t->press_ms = k_uptime_get_32();
		t->enabled = true;
		return gpio_pin_interrupt_configure_dt(&t->cfg.out, GPIO_INT_EDGE_BOTH);
	}

	err = gpio_pin_interrupt_configure_dt(&t->cfg.out, GPIO_INT_DISABLE);
	t->enabled = false;
	k_work_cancel_delayable(&t->settle_work);
	k_work_cancel_delayable(&t->hold_work);
	return err;
}

bool sn_touch_is_touched(const struct sn_touch *t)
{
	return t->touched;
}

int sn_touch_read_raw(const struct sn_touch *t)
{
	return gpio_pin_get_dt(&t->cfg.out);
}

void sn_touch_get_stats(const struct sn_touch *t, struct sn_touch_stats *out)
{
	*out = t->stats;
}
