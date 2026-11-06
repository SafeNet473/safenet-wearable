#pragma once
/* The wearable's side of the voice link: one bidirectional CIS as peripheral,
 * through the Zephyr ISO API, carrying probes or encrypted LC3 frames.
 *
 * The wearable never connects out. An anchor connects after a VOICE_OPEN from
 * the root and the wearable answers, but only while sn_alarm.h has it
 * connectable. Nothing here can end a live call: only the root does that.
 *
 *   probing  sends sn_voice_probe_t once per frame, with counts of what it
 *            received. Mic and audio-frame encryption stay off. Incoming
 *            probes are counted, not played.
 *   live     mic -> LC3 encode -> encrypt -> SDU, and SDU -> decrypt -> LC3
 *            decode -> speaker. A missing or bad SDU is concealed (LC3 PLC). A
 *            probe received here plays as silence, because the root may go live
 *            a moment after the wearable.
 *
 * On a link loss the session and frame numbers carry on, so the Pi sees a gap,
 * not a new call. The state callback reports why the link ended.
 *
 * The board's audio hardware stays behind struct sn_call_io and is powered only
 * during an alarm. sn_clips.h shares it. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sn_txpower.h"

/* PCM is 16-bit mono at 16 kHz. */
struct sn_call_io {
	/* Start or stop the audio path (clocks, amp, mic). */
	int (*start)(uint32_t sample_rate_hz);
	void (*stop)(void);
	/* One frame of speaker audio. Must not block longer than a frame. */
	void (*play)(const int16_t *pcm, size_t samples);
	/* Fill one frame of mic audio. Returns the samples written; fewer than
	 * asked (or 0) is padded with silence. */
	size_t (*capture)(int16_t *pcm, size_t samples);
};

enum sn_call_state {
	SN_CALL_IDLE      = 0, /* no link */
	SN_CALL_PROBING   = 1, /* CIS up, carrying probes */
	SN_CALL_LIVE      = 2, /* CIS up, carrying audio */
	SN_CALL_LOST      = 3, /* link timed out or went silent: keep answering */
	SN_CALL_MOVING    = 4, /* the root is trying another anchor: keep answering */
	SN_CALL_ENDED     = 5, /* the root ended it: stop answering */
};

/* Called from the BT thread on every state change: don't block. */
typedef void (*sn_call_state_cb_t)(enum sn_call_state state);

/* Call after bt_enable() and before sn_beacon_start(). Returns 0 or a negative errno. */
int sn_call_init(const struct sn_call_io *io, sn_call_state_cb_t cb);

/* Open the mic and send audio, now or as soon as a CIS is up. One way only:
 * sn_call_reset() is the way back. */
void sn_call_go_live(void);

/* Drop any link and return to IDLE and probing (a cancel, or the alarm's end). */
void sn_call_reset(void);

enum sn_call_state sn_call_state(void);

/* TX power for the link (ACL and CIS), dBm. Applied now and to each new link. */
void sn_call_set_tx_power(int8_t dbm);

/* RSSI of the anchor's packets, the level the controller chose for us
 * (SN_TXP_NONE if not set) and the CIS's quality counters (zero without a
 * CIS). Returns the RSSI read's result. Sends HCI commands: call from a
 * thread, not a BT callback. */
int sn_call_link_info(int8_t *rssi, int8_t *conn_dbm, struct sn_iso_quality *q);

/* Test: drop the link as a radio loss would, so the anchor's retry runs. */
void sn_call_test_drop(void);

struct sn_call_stats {
	uint32_t rx_frames;   /* speaker SDUs decoded */
	uint32_t rx_plc;      /* speaker frames concealed (missing or bad SDU) */
	uint32_t tx_frames;   /* mic SDUs sent */
	uint32_t tx_dropped;  /* mic frames not sent in time */
	uint32_t relinks;     /* links re-established during this alarm */
};

void sn_call_stats(struct sn_call_stats *out);
