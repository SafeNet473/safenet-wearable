/* SPDX-License-Identifier: Apache-2.0 */
/* Microphone test: every 10 ms mic frame (160 samples, 16 kHz, 16-bit LE mono)
 * goes out RTT up-channel 1. Channel 0 has a once-a-second text line with the
 * peak level, so you can see the mic moving without recording anything. */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/gpio.h>
#include <SEGGER_RTT.h>
#include <stdlib.h>
#include "i2s_mic.h"

LOG_MODULE_REGISTER(mic_test, LOG_LEVEL_INF);

#define FRAME_BYTES (160 * sizeof(int16_t))
static uint8_t rtt_buf[8192];
static const struct gpio_dt_spec amp_sd = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), amp_sd_gpios);

int main(void)
{
	int16_t pcm[160];
	uint32_t frames = 0, dropped = 0, timeouts = 0, peak = 0;
	int64_t next_report = k_uptime_get() + 1000;
	int err;

	/* Keep the speaker amp in shutdown. */
	if (gpio_is_ready_dt(&amp_sd)) {
		gpio_pin_configure_dt(&amp_sd, GPIO_OUTPUT_INACTIVE);
	}
	/* Skip, never block, when the host isn't reading: the app must not stall. */
	SEGGER_RTT_ConfigUpBuffer(1, "mic", rtt_buf, sizeof(rtt_buf), SEGGER_RTT_MODE_NO_BLOCK_SKIP);

	err = duplex_audio_resume();
	LOG_INF("mic test: audio start %d", err);
	while (err == 0) {
		if (!i2s_mic_frame_wait(pcm, 100)) {
			timeouts++;
		} else {
			frames++;
			for (int i = 0; i < 160; i++) {
				uint32_t a = abs(pcm[i]);

				peak = MAX(peak, a);
			}
			/* Whole frames only, so the stream stays sample aligned. */
			if (SEGGER_RTT_GetAvailWriteSpace(1) >= FRAME_BYTES) {
				SEGGER_RTT_Write(1, pcm, FRAME_BYTES);
			} else {
				dropped++;
			}
		}
		if (k_uptime_get() >= next_report) {
			next_report += 1000;
			LOG_INF("frames=%u dropped=%u timeouts=%u peak=%u/32767", frames, dropped,
				timeouts, peak);
			peak = 0;
		}
	}
	return 0;
}
