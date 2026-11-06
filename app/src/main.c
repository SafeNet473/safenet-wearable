/* SafeNet wearable, voice build with no fall sensors.
 *
 * Console keys stand in for the buttons:
 *   r  red: SOS, call after SN_GRACE_SOS_MS
 *   g  green: cancel during the grace period
 *   s  status: alarm, call, RSSI of the anchor, TX power
 * Test keys:
 *   + / -  step this end's TX power (beacon and link) up or down
 *   =      back to the configured normal/alarm power
 *   x      drop the link as a radio loss would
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
#include "sn_txpower.h"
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
		case 's': {
			int8_t rssi, cdbm;
			struct sn_iso_quality q;
			int rerr;

			sn_call_stats(&st);
			rerr = sn_call_link_info(&rssi, &cdbm, &q);
			LOG_INF("alarm=%d call=%d event_seq=%u tx=%u txdrop=%u rx=%u plc=%u",
				sn_alarm_state(), sn_call_state(), sn_beacon_event_seq(),
				st.tx_frames, st.tx_dropped, st.rx_frames, st.rx_plc);
			LOG_INF("link: anchor rssi=%d dBm (%d), our tx %d dBm (want %d)", rssi, rerr,
				cdbm, sn_alarm_tx_dbm());
			LOG_INF("cis: tx_unacked=%u flushed=%u last_sub=%u retx=%u crc=%u "
				"rx_unreceived=%u dup=%u", q.tx_unacked, q.tx_flushed, q.tx_last_sub,
				q.retransmitted, q.crc_error, q.rx_unreceived, q.duplicate);
			break;
		}
		case '+':
		case '-': {
			int8_t d = sn_txp_step(sn_alarm_tx_dbm(), c == '+' ? 1 : -1);

			LOG_WRN("TX power override %d dBm", d);
			sn_alarm_set_tx_override(d);
			break;
		}
		case '=':
			LOG_WRN("TX power back to configured levels");
			sn_alarm_set_tx_override(INT8_MIN);
			break;
		case 'x':
			LOG_WRN("dropping the link (test)");
			sn_call_test_drop();
			break;
		default:
			break;
		}
	}
}
