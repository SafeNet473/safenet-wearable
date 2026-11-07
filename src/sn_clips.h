#pragma once
/* Recorded messages: LC3 frames in flash, decoded through struct sn_call_io.
 * Numbered clips, so new messages (low battery, reminders) are a new entry. One
 * plays at a time and a new clip replaces the current one, so callers decide
 * priority: alarms always win.
 *
 * 40-byte frames take 4 kB of flash per second of speech. Clips can use a lower
 * bitrate, because the decoder reads each clip's frame size. */
#include <stdbool.h>
#include <stdint.h>

#include "sn_call.h"

enum sn_clip {
	SN_CLIP_FALL_PROMPT = 0, /* "you seem to have fallen, press green to cancel"; 12 s at most */
	SN_CLIP_SOS_PROMPT  = 1, /* "calling for help, press green to cancel"; 3 s at most */
	SN_CLIP_CANCELLED   = 2, /* "cancelled" */
	SN_CLIP_NOT_WORN    = 3, /* "please put on your wearable" */
	SN_CLIP_CALIBRATED  = 4, /* arm-hanging calibration saved */
	SN_CLIP_CALIB_FAILED = 5, /* "hold still with your arm down, then try again" */
	SN_CLIP_COUNT,
};

/* One clip's LC3 frames, back to back (sn_clips_data.c, from tools/make_clips.py). */
struct sn_clip_data {
	const uint8_t *frames; /* NULL: not stored */
	uint16_t n_frames;     /* 10 ms each */
	uint8_t octets;        /* bytes per frame */
};

extern const struct sn_clip_data sn_clip_data[SN_CLIP_COUNT];

int sn_clips_init(const struct sn_call_io *io);

/* Starts at once and returns. Returns 0, or -ENOENT if the clip isn't stored. */
int sn_clips_play(enum sn_clip clip);
void sn_clips_stop(void);
bool sn_clips_playing(void);
