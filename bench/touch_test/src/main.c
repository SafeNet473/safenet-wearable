/*
 * AT42QT1010 bench test for sn_touch (wearable/src/sn_touch.h), on a nice!nano
 * or the nRF5340 DK (pins in boards/<board>.overlay).
 *
 * The QT1010 does the capacitance measurement itself and only reports
 * touched / not touched on OUT. Printed on the USB console:
 *   EV t=<ms> ev=<PRESS|HOLD|RELEASE> held=<ms> recal=<0|1>   sn_touch events
 *   S t=<ms> out=<0|1> touched=<0|1> edges=<n> glitches=<n>   20 Hz samples
 * tools/touch_view.py draws both.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <stdio.h>

#include "sn_touch.h"

#define SAMPLE_MS 50

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

#ifdef CONFIG_BOARD_PROMICRO_NRF52840
/* nice!nano / Pro Micro: P0.13 low switches the VCC pin on (same as ZMK's
 * ext-power default). The sensor is powered from VCC. On the 5340 DK P0.13
 * is QSPI flash, so leave it alone there. */
#define VCC_CTRL_PIN 13
#endif

static struct sn_touch touch;

static void on_touch(struct sn_touch *t, const struct sn_touch_evt *evt, void *user)
{
	static const char *const names[] = {
		[SN_TOUCH_PRESS] = "PRESS", [SN_TOUCH_HOLD] = "HOLD", [SN_TOUCH_RELEASE] = "RELEASE",
	};

	printf("EV t=%u ev=%s held=%u recal=%d\n", evt->t_ms, names[evt->type], evt->held_ms,
	       evt->recal);
}

int main(void)
{
	const struct sn_touch_config cfg = {
		.out = GPIO_DT_SPEC_GET(DT_ALIAS(touch0), gpios),
	};
	int err;

#ifdef VCC_CTRL_PIN
	gpio_pin_configure(DEVICE_DT_GET(DT_NODELABEL(gpio0)), VCC_CTRL_PIN, GPIO_OUTPUT_LOW);
#endif
	gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

	/* Give the host time to open the CDC port (and the QT1010 to calibrate). */
	k_msleep(1000);
	err = sn_touch_init(&touch, &cfg, on_touch, NULL);
	if (!err) {
		err = sn_touch_enable(&touch, true);
	}
	if (err) {
		printf("sn_touch: %d\n", err);
		return 0;
	}
	printf("touch_test: AT42QT1010 OUT on %s pin %u, sample %u ms\n", cfg.out.port->name,
	       cfg.out.pin, SAMPLE_MS);

	int64_t next = k_uptime_get();

	while (true) {
		struct sn_touch_stats st;

		sn_touch_get_stats(&touch, &st);
		/* The red LED mirrors the debounced state so you can test without the PC. */
		gpio_pin_set_dt(&led, sn_touch_is_touched(&touch));
		printf("S t=%u out=%d touched=%d edges=%u glitches=%u\n", k_uptime_get_32(),
		       sn_touch_read_raw(&touch), sn_touch_is_touched(&touch), st.edges,
		       st.glitches);

		next += SAMPLE_MS;
		k_sleep(K_TIMEOUT_ABS_MS(next));
	}
	return 0;
}
