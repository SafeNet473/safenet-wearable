/* Battery level on the red and green LEDs: see sn_batt_led.h. */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

#include "sn_battery.h"
#include "sn_batt_led.h"
#include "sn_prov.h"

LOG_MODULE_REGISTER(batt_led, LOG_LEVEL_INF);

#define USER DT_PATH(zephyr_user)

#if defined(CONFIG_SN_BATT_LED) && DT_NODE_EXISTS(DT_NODELABEL(vbatt)) && \
	DT_NODE_HAS_PROP(USER, chg_stat_gpios) && DT_NODE_EXISTS(DT_ALIAS(led0)) && \
	DT_NODE_EXISTS(DT_ALIAS(led1))

static const struct gpio_dt_spec red = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec green = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);

#define FLASH_MS      60   /* on battery: how long each flash lasts */
#define FAULT_HALF_MS 250  /* charger fault: 2 Hz blink */
#define STEADY_MS     1000 /* how often a steady colour is re-checked */
#define SETUP_HALF_MS 500  /* not set up yet, on USB: red, green, red, ... */

enum look { LOOK_OFF, LOOK_YELLOW, LOOK_GREEN, LOOK_RED, LOOK_FAULT, LOOK_SETUP };

static enum look last = -1;
static bool phase;

static void leds(bool r, bool g)
{
	(void)gpio_pin_set_dt(&red, r);
	(void)gpio_pin_set_dt(&green, g);
}

static enum look look_now(void)
{
	sn_batt_t b;
	uint16_t mv;

	if (!sn_battery_get(&b, &mv)) {
		return LOOK_OFF; /* no reading yet */
	}
	switch (b.state) {
	case SN_BATT_ST_CHARGING:
	case SN_BATT_ST_FULL:
		/* On USB and never set up: ask to be set up from the hub. */
		if (!sn_prov_is_provisioned()) {
			return LOOK_SETUP;
		}
		return b.state == SN_BATT_ST_CHARGING ? LOOK_YELLOW : LOOK_GREEN;
	case SN_BATT_ST_FAULT:
		return LOOK_FAULT;
	case SN_BATT_ST_DISCHARGING:
		if (b.pct == SN_BATT_PCT_UNKNOWN) {
			return LOOK_OFF;
		}
		return b.pct <= CONFIG_SN_BATT_LED_LOW_PCT ? LOOK_RED : LOOK_GREEN;
	default:
		return LOOK_OFF;
	}
}

static void tick(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(led_work, tick);

static void tick(struct k_work *w)
{
	enum look l = look_now();
	sn_batt_t b;
	uint16_t mv;
	bool on_usb = sn_battery_get(&b, &mv) && b.state != SN_BATT_ST_DISCHARGING;
	uint32_t next_ms = STEADY_MS;

	if (l != last) {
		static const char *const name[] = {"off", "yellow (charging)", "green",
						   "red (low)", "red blinking (charger fault)",
						   "red/green alternating (not set up)"};

		LOG_INF("battery LED: %s", name[l]);
		last = l;
		phase = false;
	}

	if (l == LOOK_FAULT) {
		phase = !phase;
		leds(phase, false);
		next_ms = FAULT_HALF_MS;
	} else if (l == LOOK_SETUP) {
		phase = !phase;
		leds(phase, !phase);
		next_ms = SETUP_HALF_MS;
	} else if (l == LOOK_OFF) {
		leds(false, false);
	} else if (on_usb || CONFIG_SN_BATT_LED_BLINK_S == 0) {
		/* Powered from USB (or asked for steady): just show the colour. */
		leds(l == LOOK_YELLOW || l == LOOK_RED, l == LOOK_YELLOW || l == LOOK_GREEN);
	} else {
		/* On battery: a short flash, then dark until the next one. */
		phase = !phase;
		leds(phase && l == LOOK_RED, phase && l == LOOK_GREEN);
		next_ms = phase ? FLASH_MS : CONFIG_SN_BATT_LED_BLINK_S * 1000 - FLASH_MS;
	}
	k_work_reschedule(&led_work, K_MSEC(next_ms));
}

int sn_batt_led_init(void)
{
	if (!gpio_is_ready_dt(&red) || !gpio_is_ready_dt(&green)) {
		return -ENODEV;
	}
	(void)gpio_pin_configure_dt(&red, GPIO_OUTPUT_INACTIVE);
	(void)gpio_pin_configure_dt(&green, GPIO_OUTPUT_INACTIVE);
	k_work_reschedule(&led_work, K_NO_WAIT);
	return 0;
}

#else

int sn_batt_led_init(void)
{
	return -ENODEV;
}

#endif
