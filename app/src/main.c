/* SafeNet wearable, voice build with no fall sensors.
 *
 * Console keys stand in for the buttons:
 *   r  red: SOS, call after SN_GRACE_SOS_MS
 *   g  green: cancel during the grace period
 *   s  status
 * Audio: INMP441 mic and MAX98357A amp as in LE_Audio's HARDWARE.md. */
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/console/console.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>

#include "safenet_proto.h"
#include "sn_alarm.h"
#include "sn_beacon.h"
#include "sn_call.h"
#include "i2s_mic.h"
#include "i2s_speaker.h"

LOG_MODULE_REGISTER(wearable, LOG_LEVEL_INF);

static int audio_start(uint32_t rate)
{
	ARG_UNUSED(rate);
	return i2s_mic_init();
}

static void audio_stop(void)
{
}

/* Q15 gain for CONFIG_SN_SPEAKER_ATTEN_DB, from 10^(-dB/20) in 1 dB steps. */
static int32_t speaker_gain_q15(void)
{
	int32_t g = 32768;

	for (int i = 0; i < CONFIG_SN_SPEAKER_ATTEN_DB; i++) {
		g = g * 29205 / 32768; /* -1 dB */
	}
	return g;
}

static void audio_play(const int16_t *pcm, size_t n)
{
	static int32_t gain;
	int16_t out[160];

	if (!gain) {
		gain = speaker_gain_q15();
	}
	n = MIN(n, ARRAY_SIZE(out));
	for (size_t i = 0; i < n; i++) {
		out[i] = (int16_t)(((int32_t)pcm[i] * gain) >> 15);
	}
	i2s_speaker_frame(out);
}

static size_t audio_capture(int16_t *pcm, size_t n)
{
	i2s_mic_frame(pcm);
	return n;
}

static const struct sn_call_io io = {
	.start = audio_start,
	.stop = audio_stop,
	.play = audio_play,
	.capture = audio_capture,
};

int main(void)
{
	int err;

	settings_subsys_init();
	settings_load();
	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable: %d", err);
		return 0;
	}
	sn_alarm_init();
	err = sn_call_init(&io, sn_alarm_call_state_cb());
	if (err) {
		LOG_ERR("voice link unavailable: %d", err);
	}
	sn_beacon_start();
	LOG_INF("SafeNet wearable %d (voice, buttons only): r = red, g = green, s = status",
		CONFIG_SN_WEARABLE_ID);

	console_init();
	while (1) {
		int c = console_getchar();
		struct sn_call_stats st;

		switch (c) {
		case 'r':
			LOG_WRN("RED pressed");
			sn_alarm_red_pressed();
			break;
		case 'g':
			LOG_WRN("GREEN pressed");
			sn_alarm_green_pressed();
			break;
		case 's':
			sn_call_stats(&st);
			LOG_INF("alarm=%d call=%d event_seq=%u tx=%u txdrop=%u rx=%u plc=%u",
				sn_alarm_state(), sn_call_state(), sn_beacon_event_seq(),
				st.tx_frames, st.tx_dropped, st.rx_frames, st.rx_plc);
			break;
		default:
			break;
		}
	}
}
