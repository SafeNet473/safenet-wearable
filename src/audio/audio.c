/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <hal/nrf_gpio.h>
#include <hal/nrf_pwm.h>
#include "i2s_mic.h"
#include "i2s_speaker.h"
#include "resample.h"

LOG_MODULE_REGISTER(duplex_audio, LOG_LEVEL_INF);
BUILD_ASSERT(!DT_NODE_HAS_STATUS(DT_NODELABEL(pwm1), okay));
#if defined(CONFIG_DUPLEX_DK_AUDIO_PINS)
#define BCLK_PIN 26
#define WS_PIN 27
#else
#define BCLK_PIN 20
#define WS_PIN 22
#endif
#define MIC_SAMPLES 125
#define BLOCK_BYTES (MIC_SAMPLES * sizeof(int32_t))
static uint16_t clocks[64][2] __aligned(4);
static const struct device *const i2s = DEVICE_DT_GET(DT_NODELABEL(i2s0));
K_MEM_SLAB_DEFINE_STATIC(rx_slab, BLOCK_BYTES, 8, 4);
K_MEM_SLAB_DEFINE_STATIC(tx_slab, BLOCK_BYTES, 8, 4);
K_MSGQ_DEFINE(mic_frames, 160 * sizeof(int16_t), 6, 4);
#define MIC_QUEUE_TARGET 3
/* 10 ms LC3 frames: prime at CONFIG_DUPLEX_SPEAKER_PREFILL, retain 200 ms capacity. */
#define SPEAKER_PREFILL_FRAMES CONFIG_DUPLEX_SPEAKER_PREFILL
K_MSGQ_DEFINE(speaker_frames, 160 * sizeof(int16_t), 20, 4);
static atomic_t mic_overruns, mic_underruns, speaker_overruns, speaker_underruns, i2s_restarts;
static atomic_t speaker_generation;
static bool initialized;

/* Suspend/resume (duplex_audio_suspend/resume): the audio thread itself stops
 * and restarts the I2S and its clocks, between two blocks, so it never races
 * its own i2s_read(). want_on is what the caller asked for; the thread
 * acknowledges each change on ack. */
static atomic_t want_on = ATOMIC_INIT(1);
static K_SEM_DEFINE(run_sem, 0, 1);
static K_SEM_DEFINE(ack_sem, 0, 1);
static struct onoff_client clock_client;
static atomic_t suspends;

/* The I2S clock and the BLE clock differ by some tens of ppm, so a queue between
 * them slowly fills or drains. Average its depth and, when it leaves the deadband,
 * repeat or skip one sample. At most one per 25 blocks (200 ms), about 300 ppm.
 */
#define TRIM_BLOCKS 25
#define TRIM_DEADBAND_X10 15

struct depth_trim {
	uint32_t sum;
	uint32_t count;
};
static atomic_t trim_repeated, trim_skipped;

/* Returns +1 to repeat a sample (queue low), -1 to skip one (queue high), or 0. */
static int depth_trim_update(struct depth_trim *t, uint32_t depth, uint32_t target)
{
	int avg_x10;

	t->sum += depth;
	if (++t->count < TRIM_BLOCKS) {
		return 0;
	}
	avg_x10 = (int)(t->sum * 10U / t->count);
	t->sum = 0U;
	t->count = 0U;
	if (avg_x10 < (int)target * 10 - TRIM_DEADBAND_X10) {
		atomic_inc(&trim_repeated);
		return 1;
	}
	if (avg_x10 > (int)target * 10 + TRIM_DEADBAND_X10) {
		atomic_inc(&trim_skipped);
		return -1;
	}
	return 0;
}

static void clock_start(void)
{
	for (size_t i = 0; i < 64; i++) {
		/* Rising polarity: low at period start, high at count 8.
		 * WS changes at the falling BCLK edge, with 500 ns setup.
		 */
		clocks[i][0] = 0x8000 | 8;
		clocks[i][1] = 0x8000 | (i < 32 ? 16 : 0);
	}
	nrf_gpio_cfg(BCLK_PIN, NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_CONNECT,
		     NRF_GPIO_PIN_NOPULL, NRF_GPIO_PIN_H0H1, NRF_GPIO_PIN_NOSENSE);
	nrf_gpio_cfg(WS_PIN, NRF_GPIO_PIN_DIR_OUTPUT, NRF_GPIO_PIN_INPUT_CONNECT,
		     NRF_GPIO_PIN_NOPULL, NRF_GPIO_PIN_H0H1, NRF_GPIO_PIN_NOSENSE);
	NRF_PWM1->PSEL.OUT[0] = BCLK_PIN;
	NRF_PWM1->PSEL.OUT[1] = 0xffffffff;
	NRF_PWM1->PSEL.OUT[2] = WS_PIN;
	NRF_PWM1->PSEL.OUT[3] = 0xffffffff;
	NRF_PWM1->PRESCALER = PWM_PRESCALER_PRESCALER_DIV_1;
	NRF_PWM1->MODE = PWM_MODE_UPDOWN_Up;
	NRF_PWM1->COUNTERTOP = 16;
	NRF_PWM1->DECODER = PWM_DECODER_LOAD_Grouped;
	for (size_t i = 0; i < 2; i++) {
		NRF_PWM1->SEQ[i].PTR = (uint32_t)clocks;
		NRF_PWM1->SEQ[i].CNT = ARRAY_SIZE(clocks) * 2;
		NRF_PWM1->SEQ[i].REFRESH = 0;
		NRF_PWM1->SEQ[i].ENDDELAY = 0;
	}
	NRF_PWM1->LOOP = 1;
	NRF_PWM1->SHORTS = PWM_SHORTS_LOOPSDONE_SEQSTART0_Msk;
	NRF_PWM1->ENABLE = 1;
	NRF_PWM1->TASKS_SEQSTART[0] = 1;
}

/* Stop BCLK/WS and hold both pins low, so the amp and mic see no clock. */
static void clock_stop(void)
{
	NRF_PWM1->SHORTS = 0;
	NRF_PWM1->EVENTS_STOPPED = 0;
	NRF_PWM1->TASKS_STOP = 1;
	for (int i = 0; i < 1000 && !NRF_PWM1->EVENTS_STOPPED; i++) {
		k_busy_wait(1);
	}
	NRF_PWM1->ENABLE = 0;
	nrf_gpio_pin_clear(BCLK_PIN);
	nrf_gpio_pin_clear(WS_PIN);
}

/* HF clock (HFXO) through the onoff manager, shared with Bluetooth and USB. */
static int hf_clock_request(void)
{
	struct onoff_manager *mgr = z_nrf_clock_control_get_onoff(CLOCK_CONTROL_NRF_SUBSYS_HF);
	int result;
	int err;

	if (mgr == NULL) {
		return -ENODEV;
	}
	sys_notify_init_spinwait(&clock_client.notify);
	err = onoff_request(mgr, &clock_client);
	if (err < 0) {
		return err;
	}
	int64_t deadline = k_uptime_get() + 500;

	while (sys_notify_fetch_result(&clock_client.notify, &result) == -EAGAIN) {
		if (k_uptime_get() >= deadline) {
			onoff_cancel_or_release(mgr, &clock_client);
			return -ETIMEDOUT;
		}
		k_sleep(K_MSEC(1));
	}
	if (result < 0) {
		onoff_cancel_or_release(mgr, &clock_client);
	}
	return result < 0 ? result : 0;
}

static void hf_clock_release(void)
{
	(void)onoff_release(z_nrf_clock_control_get_onoff(CLOCK_CONTROL_NRF_SUBSYS_HF));
}


static void put_frame(struct k_msgq *queue, const int16_t *pcm, atomic_t *overruns)
{
	int16_t discard[160];

	if (k_msgq_put(queue, pcm, K_NO_WAIT)) {
		(void)k_msgq_get(queue, discard, K_NO_WAIT);
		(void)k_msgq_put(queue, pcm, K_NO_WAIT);
		atomic_inc(overruns);
	}
}

/* Four initial silent blocks give the audio thread time to supply TX while
 * receiving RX. One thread owns BOTH directions, including error recovery.
 */
static int start_audio(void)
{
	for (unsigned int i = 0; i < 4; i++) {
		void *block;
		int err = k_mem_slab_alloc(&tx_slab, &block, K_MSEC(100));

		if (err) {
			return err;
		}
		memset(block, 0, BLOCK_BYTES);
		err = i2s_write(i2s, block, BLOCK_BYTES);
		if (err) {
			k_mem_slab_free(&tx_slab, block);
			return err;
		}
	}
	return i2s_trigger(i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
}

struct playback {
	struct pcm_resampler resampler;
	int16_t frame[160];
	size_t cursor;
	bool primed;
	atomic_val_t generation;
	struct depth_trim trim;
	int16_t last;
};

static void playback_block(struct playback *p, int32_t *output)
{
	int16_t input[128], converted[125];
	atomic_val_t generation = atomic_get(&speaker_generation);

	if (p->generation != generation) {
		*p = (struct playback){.cursor = 160, .generation = generation};
	}
	if (!p->primed && k_msgq_num_used_get(&speaker_frames) >= SPEAKER_PREFILL_FRAMES) {
		p->primed = true;
	}
	int adjust = p->primed ? depth_trim_update(&p->trim, k_msgq_num_used_get(&speaker_frames),
						   SPEAKER_PREFILL_FRAMES) : 0;
	for (size_t i = 0; i < ARRAY_SIZE(input); i++) {
		input[i] = 0;
		if (!p->primed) {
			continue;
		}
		if (adjust > 0) {
			adjust = 0;
			input[i] = p->last;
			continue;
		}
		if (adjust < 0 && p->cursor < 160) {
			adjust = 0;
			p->cursor++;
		}
		if (p->cursor == 160) {
			if (k_msgq_get(&speaker_frames, p->frame, K_NO_WAIT)) {
				p->primed = false;
				atomic_inc(&speaker_underruns);
				continue;
			}
			p->cursor = 0;
		}
		input[i] = p->frame[p->cursor++];
		p->last = input[i];
	}
	/* 128 samples at 16 kHz -> exactly 125 at 15.625 kHz, every 8 ms. */
	size_t count = pcm_resample(&p->resampler, input, ARRAY_SIZE(input),
				    converted, 128, 125);

	__ASSERT_NO_MSG(count == MIC_SAMPLES);
	for (size_t i = 0; i < count; i++) {
		/* nRF 24-bit DMA samples are right aligned. Amplifier selects LEFT. */
		output[i] = (int32_t)converted[i] * 256;
	}
}

static void audio_thread(void *a, void *b, void *c)
{
	struct pcm_resampler capture = {0};
	struct playback playback = {.cursor = 160};
	int16_t mono[125], converted[128], frame[160];
	size_t used = 0;
	uint32_t blocks = 0;
	unsigned int warmup = 32;
	struct depth_trim mic_trim = {0};

	while (true) {
		void *rx, *tx;
		size_t bytes;
		int err;

		if (!atomic_get(&want_on)) {
			/* Stop: I2S first (it is a target, so it just stops seeing
			 * clocks), then the clocks, then the HF clock request. */
			i2s_trigger(i2s, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
			clock_stop();
			hf_clock_release();
			atomic_inc(&suspends);
			k_sem_give(&ack_sem);
			while (!atomic_get(&want_on)) {
				k_sem_take(&run_sem, K_FOREVER);
			}
			/* Resume: as at init. Stale frames go: a new prompt or
			 * call starts clean. */
			used = 0;
			warmup = 32;
			mic_trim = (struct depth_trim){0};
			capture = (struct pcm_resampler){0};
			playback = (struct playback){.cursor = 160};
			k_msgq_purge(&mic_frames);
			k_msgq_purge(&speaker_frames);
			atomic_inc(&speaker_generation);
			err = hf_clock_request();
			if (!err) {
				err = start_audio();
			}
			if (err) {
				LOG_ERR("audio resume failed: %d", err);
				i2s_trigger(i2s, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
				hf_clock_release();
				atomic_set(&want_on, 0); /* stay off; the next resume tries again */
				k_sem_give(&ack_sem);
				continue;
			}
			clock_start();
			k_sem_give(&ack_sem);
			continue;
		}
		err = i2s_read(i2s, &rx, &bytes);

		if (err) {
			goto restart;
		}
		if (bytes != BLOCK_BYTES) {
			k_mem_slab_free(&rx_slab, rx);
			err = -EMSGSIZE;
			goto restart;
		}
		for (size_t i = 0; i < MIC_SAMPLES; i++) {
			int32_t sample = (((int32_t *)rx)[i] >> 8) * CONFIG_I2S_MIC_GAIN;

			mono[i] = CLAMP(sample, INT16_MIN, INT16_MAX);
		}
		k_mem_slab_free(&rx_slab, rx);

		/* Refill TX before processing the capture frame. */
		err = k_mem_slab_alloc(&tx_slab, &tx, K_MSEC(20));
		if (err) {
			goto restart;
		}
		playback_block(&playback, tx);
		err = i2s_write(i2s, tx, BLOCK_BYTES);
		if (err) {
			k_mem_slab_free(&tx_slab, tx);
			goto restart;
		}
		if (warmup) {
			warmup--;
			continue;
		}
		size_t n = pcm_resample(&capture, mono, MIC_SAMPLES, converted, 125, 128);
		size_t first = 0;
		int adjust = depth_trim_update(&mic_trim, k_msgq_num_used_get(&mic_frames),
					       MIC_QUEUE_TARGET);

		if (adjust < 0) {
			first = 1;
		} else if (adjust > 0) {
			/* used < 160 always holds here: a full frame is flushed below */
			frame[used++] = converted[0];
			if (used == 160) {
				put_frame(&mic_frames, frame, &mic_overruns);
				used = 0;
			}
		}
		for (size_t i = first; i < n; i++) {
			frame[used++] = converted[i];
			if (used == 160) {
				put_frame(&mic_frames, frame, &mic_overruns);
				used = 0;
			}
		}
		if (++blocks % 1250 == 0) {
			LOG_INF("Trim: repeated=%ld skipped=%ld", (long)atomic_get(&trim_repeated),
				(long)atomic_get(&trim_skipped));
			LOG_INF("Mic q=%u under=%ld over=%ld; speaker q=%u under=%u over=%ld; restarts=%u",
				k_msgq_num_used_get(&mic_frames), (long)atomic_get(&mic_underruns),
				(long)atomic_get(&mic_overruns), k_msgq_num_used_get(&speaker_frames),
				(unsigned int)atomic_get(&speaker_underruns),
				(long)atomic_get(&speaker_overruns),
				(unsigned int)atomic_get(&i2s_restarts));
		}
		continue;
restart:
		LOG_ERR("Duplex I2S restart: %d", err);
		atomic_inc(&i2s_restarts);
		used = 0;
		capture = (struct pcm_resampler){0};
		playback = (struct playback){.cursor = 160};
		k_msgq_purge(&mic_frames);
		k_msgq_purge(&speaker_frames);
		do {
			i2s_trigger(i2s, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
			k_sleep(K_MSEC(20));
			err = atomic_get(&want_on) ? start_audio() : 0; /* suspending: stop at the top */
		} while (err);
	}
}
K_THREAD_DEFINE(audio_worker, 4096, audio_thread, NULL, NULL, NULL, 4, 0, -1);

int i2s_mic_init(void)
{
	struct i2s_config cfg = {
		.word_size = 24, .channels = 1, .format = I2S_FMT_DATA_FORMAT_I2S,
		.options = I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET,
		.frame_clk_freq = 15625, .mem_slab = &rx_slab,
		.block_size = BLOCK_BYTES, .timeout = 1000,
	};
	int err;

	if (!device_is_ready(i2s)) {
		LOG_ERR("Microphone I2S device unavailable");
		return -ENODEV;
	}
	/* Share the HF clock with USB/I2S users. The direct clock API returns
	 * -EPERM when the onoff manager already owns the clock.
	 */
	err = hf_clock_request();
	if (err) {
		LOG_ERR("Microphone HF clock: %d", err);
		return err;
	}
	LOG_INF("Microphone HF clock ready");

	err = i2s_configure(i2s, I2S_DIR_RX, &cfg);
	if (err) {
		goto fail;
	}
	cfg.mem_slab = &tx_slab;
	err = i2s_configure(i2s, I2S_DIR_TX, &cfg);
	if (err) {
		goto fail;
	}
	err = start_audio();
	if (err) {
		i2s_trigger(i2s, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
		goto fail;
	}
	clock_start();
	initialized = true;
	k_thread_start(audio_worker);
#if defined(CONFIG_DUPLEX_DK_AUDIO_PINS)
	LOG_INF("Duplex I2S: P0.26 BCLK, P0.27 WS, P0.04 mic SD, P1.08 amp DIN");
#else
	LOG_INF("Duplex I2S: P0.20 BCLK, P0.22 WS, P0.24 mic SD, P1.00 amp DIN");
#endif
	return 0;
fail:
	LOG_ERR("Duplex I2S init failed: %d", err);
	hf_clock_release();
	return err;
}

int duplex_audio_resume(void)
{
	if (!initialized) {
		atomic_set(&want_on, 1);
		return i2s_mic_init();
	}
	if (atomic_get(&want_on)) {
		return 0;
	}
	k_sem_reset(&ack_sem);
	atomic_set(&want_on, 1);
	k_sem_give(&run_sem);
	if (k_sem_take(&ack_sem, K_MSEC(1000))) {
		return -ETIMEDOUT;
	}
	return atomic_get(&want_on) ? 0 : -EIO;
}

void duplex_audio_suspend(void)
{
	if (!initialized || !atomic_get(&want_on)) {
		return;
	}
	k_sem_reset(&ack_sem);
	atomic_set(&want_on, 0);
	/* The thread notices within one 8 ms block (i2s_read times out at 1 s). */
	if (k_sem_take(&ack_sem, K_MSEC(1500))) {
		LOG_WRN("audio suspend: no acknowledgement");
	}
}

unsigned int duplex_audio_suspends(void)
{
	return (unsigned int)atomic_get(&suspends);
}

void i2s_mic_frame(int16_t pcm[160])
{
	if (k_msgq_get(&mic_frames, pcm, K_NO_WAIT)) {
		memset(pcm, 0, 160 * sizeof(*pcm));
		atomic_inc(&mic_underruns);
	}
}

/* Blocking variant for the mic test (bench/mic_test): false on timeout. */
bool i2s_mic_frame_wait(int16_t pcm[160], uint32_t timeout_ms)
{
	return k_msgq_get(&mic_frames, pcm, K_MSEC(timeout_ms)) == 0;
}

int i2s_speaker_init(void)
{
	return initialized ? 0 : -ENODEV;
}

void i2s_speaker_frame(const int16_t pcm[160])
{
	put_frame(&speaker_frames, pcm, &speaker_overruns);
}

void duplex_audio_stats(unsigned int *queued, unsigned int *underruns, unsigned int *overruns,
			unsigned int *restarts)
{
	*queued = k_msgq_num_used_get(&speaker_frames);
	*underruns = atomic_get(&speaker_underruns);
	*overruns = atomic_get(&speaker_overruns);
	*restarts = atomic_get(&i2s_restarts);
}

/* Drop stale capture so a new call starts with fresh audio. */
void i2s_mic_clear(void)
{
	k_msgq_purge(&mic_frames);
}

void i2s_speaker_clear(void)
{
	k_msgq_purge(&speaker_frames);
	atomic_inc(&speaker_generation);
}
