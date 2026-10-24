#pragma once
/* Wearable touch input: one AT42QT1010 capacitive key.
 *
 * The QT1010 measures the electrode's capacitance itself, tracks drift and
 * drives OUT high while the key is touched. This module turns that one GPIO
 * into debounced events for the application:
 *
 *   SN_TOUCH_PRESS    OUT went high (after debounce_ms)
 *   SN_TOUCH_HOLD     still touched hold_ms after the press (once per press)
 *   SN_TOUCH_RELEASE  OUT went low; held_ms says for how long
 *
 * The chip has a max on-duration: after ~60 s of continuous touch it
 * recalibrates and drops OUT although the finger is still there. A release
 * at or past max_on_ms is reported with recal = true so the app can tell
 * that from a real release.
 *
 * One struct sn_touch per key, like a class instance: the caller owns the
 * memory, sn_touch_init() fills it, and the fields are private. Events are
 * delivered from the system work queue, never from the GPIO interrupt, so
 * the callback may log, take mutexes and call sn_beacon_event().
 *
 * Wiring and devicetree: OUT goes to the GPIO named by the `touch0` alias
 * (push-pull, active high, no pull). nRF5340 DK: P1.04 (Arduino D2).
 * nice!nano (touch_test): P0.17. */
#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>

#define SN_TOUCH_DEBOUNCE_MS 10
#define SN_TOUCH_HOLD_MS     2000
#define SN_TOUCH_MAX_ON_MS   60000 /* QT1010 datasheet: max on-duration ~60 s */

enum sn_touch_event {
	SN_TOUCH_PRESS,
	SN_TOUCH_HOLD,
	SN_TOUCH_RELEASE,
};

struct sn_touch_evt {
	enum sn_touch_event type;
	uint32_t t_ms;    /* k_uptime_get_32() at the GPIO edge (PRESS/RELEASE) or at the HOLD */
	uint32_t held_ms; /* HOLD, RELEASE: time since the press; PRESS: 0 */
	bool recal;       /* RELEASE only: held >= max_on_ms, probably the chip recalibrating */
};

struct sn_touch;
typedef void (*sn_touch_cb_t)(struct sn_touch *t, const struct sn_touch_evt *evt,
			      void *user);

struct sn_touch_config {
	struct gpio_dt_spec out; /* GPIO_DT_SPEC_GET(DT_ALIAS(touch0), gpios) */
	uint16_t debounce_ms;    /* 0 -> SN_TOUCH_DEBOUNCE_MS */
	uint16_t hold_ms;        /* 0 -> SN_TOUCH_HOLD_MS */
	uint32_t max_on_ms;      /* 0 -> SN_TOUCH_MAX_ON_MS */
};

struct sn_touch_stats {
	uint32_t edges;    /* raw GPIO interrupts, before debounce */
	uint32_t presses;
	uint32_t holds;
	uint32_t recals;   /* releases flagged recal */
	uint32_t glitches; /* edges that settled back within debounce_ms */
};

/* Private: use the functions below. Defined here so callers can allocate it. */
struct sn_touch {
	struct sn_touch_config cfg;
	sn_touch_cb_t cb;
	void *user;
	struct gpio_callback gpio_cb;
	struct k_work_delayable settle_work;
	struct k_work_delayable hold_work;
	atomic_t edge_ms;  /* k_uptime_get_32() of the last raw edge, set in the ISR */
	uint32_t press_ms;
	bool touched;      /* debounced state */
	bool enabled;
	struct sn_touch_stats stats;
};

/* Configures the GPIO and reads the initial level (a key already touched at
 * init reports no PRESS; the QT1010 calibrates at power-up, so it should not
 * be). Interrupts stay off until sn_touch_enable(). cb may be NULL.
 * Returns 0, -ENODEV if the GPIO port is not ready, or a gpio errno. */
int sn_touch_init(struct sn_touch *t, const struct sn_touch_config *cfg,
		  sn_touch_cb_t cb, void *user);

/* Starts or stops event delivery. Stopping cancels a pending HOLD; a key held
 * across a stop/start gets no RELEASE for the old press. */
int sn_touch_enable(struct sn_touch *t, bool on);

/* Debounced state, as of the last delivered event. */
bool sn_touch_is_touched(const struct sn_touch *t);

/* Raw OUT level right now (1 touched, 0 not, negative errno). */
int sn_touch_read_raw(const struct sn_touch *t);

void sn_touch_get_stats(const struct sn_touch *t, struct sn_touch_stats *out);
