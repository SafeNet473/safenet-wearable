#pragma once
/* The wearable's side of a voice call: speaker and microphone over LE Audio.
 *
 * The wearable never starts a call. It is a BAP unicast server that exposes a
 * sink (speaker) and a source (mic) and auto-answers: an anchor connects
 * (after a VOICE_OPEN from the root), configures and enables the ASEs, and
 * audio starts. Calls come from outside, or are the root's answer to an SOS
 * raised with sn_beacon_event(). Answering is always automatic (the person
 * may be unable to press anything) and the wearable cannot hang up: only the
 * root ends a call, with VOICE_CLOSE.
 *
 *   speaker  CIS SDU -> LC3 decode -> io->play(); a missing or bad SDU is
 *            concealed by the decoder (LC3 PLC).
 *   mic      io->capture() -> LC3 encode -> CIS SDU, one per frame interval.
 *
 * Only SafeNet anchors may connect; the policy is decided at implementation
 * time (e.g. bonding or an allow-list), not in this interface.
 *
 * The board's audio hardware stays behind struct sn_call_io, so this module
 * does not care whether it is I2S to a codec or PDM/PWM. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* PCM is 16-bit mono at the rate the anchor configured (16 kHz). */
struct sn_call_io {
	/* Start or stop the audio path (codec power, I2S clocks). */
	int (*start)(uint32_t sample_rate_hz);
	void (*stop)(void);
	/* One frame of decoded speaker audio. Called every frame interval from
	 * the audio thread; must not block longer than a frame. */
	void (*play)(const int16_t *pcm, size_t samples);
	/* Fill one frame of mic audio. Returns the samples written; fewer than
	 * asked (or 0) is padded with silence. */
	size_t (*capture)(int16_t *pcm, size_t samples);
};

enum sn_call_state {
	SN_CALL_IDLE      = 0,
	SN_CALL_CONNECTED = 1, /* an anchor is connected, ASEs not streaming yet */
	SN_CALL_ACTIVE    = 2, /* streaming in at least one direction */
};

/* Called from the BT thread on every state change: don't block. Good place
 * for a ring tone or a haptic buzz when a call goes ACTIVE. */
typedef void (*sn_call_state_cb_t)(enum sn_call_state state);

/* Registers PACS/ASCS (sink + source, LC3 16 kHz / 10 ms). Call after
 * bt_enable() and before sn_beacon_start(). Returns 0 or a negative errno. */
int sn_call_init(const struct sn_call_io *io, sn_call_state_cb_t cb);

enum sn_call_state sn_call_state(void);

/* Speaker and mic directions currently streaming (SN_VOICE_DIR_*). */
uint8_t sn_call_dirs(void);

struct sn_call_stats {
	uint32_t rx_frames;   /* speaker SDUs decoded */
	uint32_t rx_plc;      /* speaker frames concealed (missing or bad SDU) */
	uint32_t tx_frames;   /* mic SDUs sent */
	uint32_t tx_dropped;  /* mic frames not sent in time */
};

void sn_call_stats(struct sn_call_stats *out);
