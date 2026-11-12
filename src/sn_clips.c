/* Recorded messages: see sn_clips.h. One thread decodes the playing clip's LC3
 * frames and hands them to io->play() at the speaker's pace: CLIP_LEAD frames
 * ahead (the speaker starts at CONFIG_DUPLEX_SPEAKER_PREFILL), then one per
 * 10 ms. Each clip powers the audio path for itself (io->start/stop, counted
 * in the app); the call's decoder only plays once a call is live, so clips own
 * the speaker otherwise. */
#include <errno.h>
#include <lc3.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

#include "sn_clips.h"

LOG_MODULE_REGISTER(sn_clips, LOG_LEVEL_INF);

#define FRAME_US  10000
#define RATE_HZ   16000
#define PCM_N     160
#define CLIP_LEAD 6
#define NONE      (-1)

static const struct sn_call_io *io;
static atomic_t want = ATOMIC_INIT(NONE);    /* clip to start, or NONE */
static atomic_t stop_gen;                    /* bumped by stop and by every play */
static atomic_t playing;
static K_SEM_DEFINE(kick, 0, 1);

static void clip_thread(void *a, void *b, void *c)
{
	static lc3_decoder_mem_16k_t mem;
	static int16_t pcm[PCM_N];

	while (1) {
		k_sem_take(&kick, K_FOREVER);

		int id = (int)atomic_set(&want, NONE);

		if (id == NONE || !io) {
			continue;
		}

		const struct sn_clip_data *d = &sn_clip_data[id];
		atomic_val_t gen = atomic_get(&stop_gen);
		lc3_decoder_t dec = lc3_setup_decoder(FRAME_US, RATE_HZ, 0, &mem);
		int64_t next = k_uptime_get();

		atomic_set(&playing, 1);
		/* Power the speaker path for this clip only (io->start is counted). */
		int err = io->start(RATE_HZ);

		if (err) {
			LOG_ERR("clip %d: no audio (%d)", id, err);
			atomic_set(&playing, 0);
			continue;
		}
		next = k_uptime_get();
		LOG_INF("clip %d: %u ms", id, d->n_frames * 10U);
		for (uint16_t i = 0; i < d->n_frames && atomic_get(&stop_gen) == gen; i++) {
			lc3_decode(dec, d->frames + (size_t)i * d->octets, d->octets,
				   LC3_PCM_FORMAT_S16, pcm, 1);
			io->play(pcm, PCM_N);
			if (i >= CLIP_LEAD) {
				next += FRAME_US / 1000;
				k_sleep(K_TIMEOUT_ABS_MS(next));
			}
		}
		/* Let the queued lead frames and the speaker prefill play out before
		 * the path powers down; a stop cuts it short anyway. */
		if (atomic_get(&stop_gen) == gen) {
			k_msleep((CLIP_LEAD + CONFIG_DUPLEX_SPEAKER_PREFILL + 4) * FRAME_US / 1000);
		}
		io->stop();
		atomic_set(&playing, 0);
	}
}
K_THREAD_DEFINE(sn_clips_tid, 6144, clip_thread, NULL, NULL, NULL, 6, 0, 0);

int sn_clips_init(const struct sn_call_io *call_io)
{
	io = call_io;
	return 0;
}

int sn_clips_play(enum sn_clip clip)
{
	if (clip >= SN_CLIP_COUNT || !sn_clip_data[clip].frames) {
		return -ENOENT;
	}
	atomic_inc(&stop_gen); /* a new clip replaces the current one */
	atomic_set(&want, clip);
	k_sem_give(&kick);
	return 0;
}

void sn_clips_stop(void)
{
	atomic_set(&want, NONE);
	atomic_inc(&stop_gen);
}

bool sn_clips_playing(void)
{
	return atomic_get(&playing) || atomic_get(&want) != NONE;
}
