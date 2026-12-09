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
	/* Texts: tools/make_clips.py. */
	SN_CLIP_FALL_PROMPT = 0,   /* "It looks like you fell. If you're okay, press the green button." */
	SN_CLIP_SOS_PROMPT  = 1,   /* "Calling for help. Press green to cancel." */
	SN_CLIP_CANCELLED   = 2,   /* "Okay, cancelled." */
	SN_CLIP_NOT_WORN    = 3,   /* "Please put on your wearable." */
	SN_CLIP_CALIBRATED  = 4,   /* arm-hanging calibration saved */
	SN_CLIP_CALIB_FAILED = 5,  /* "Hold still with your arm down, then try again." */
	SN_CLIP_FALL_REMIND = 6,   /* halfway through a fall's grace */
	SN_CLIP_CALLING     = 7,   /* grace over, the call opens */
	SN_CLIP_NO_VOICE    = 8,   /* alert sent but no voice link (root's reminder id 16) */
	SN_CLIP_REMIND_MEDS = 9,   /* reminder id 1 */
	SN_CLIP_REMIND_PHONE = 10, /* reminder id 2 */
	SN_CLIP_REMIND_STATION = 11, /* reminder id 3 */
	SN_CLIP_REMIND_OK   = 12,  /* "Thank you.": green confirmed a reminder */
	SN_CLIP_REMIND_WATER = 13, /* reminder id 4 */
	SN_CLIP_NO_ANCHOR   = 14,  /* "I couldn't call for help. Sending a message through your phone." */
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
