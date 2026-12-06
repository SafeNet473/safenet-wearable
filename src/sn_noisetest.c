/* Noise test hook: see sn_noisetest.h. */
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "sn_noisetest.h"

LOG_MODULE_REGISTER(sn_noisetest, LOG_LEVEL_INF);

BUILD_ASSERT(sizeof(struct sn_noise_ch) == 48, "sn_noise_ch layout is read over SWD");
BUILD_ASSERT(sizeof(struct sn_noisetest) == 256, "sn_noisetest layout is read over SWD");

/* Volatile: written by the debugger, read and written by the acquisition thread. */
volatile struct sn_noisetest sn_noisetest = {.magic = SN_NOISETEST_MAGIC};

void sn_noisetest_poll(void)
{
	uint32_t req = sn_noisetest.req;

	if (req == sn_noisetest.ack) {
		return;
	}
	sn_noisetest.seq++;
	for (int i = 0; i < SN_NT_NCH; i++) {
		volatile struct sn_noise_ch *c = &sn_noisetest.ch[i];

		c->sum = 0;
		c->sumsq = 0;
		c->dsumsq = 0;
		c->ref = 0;
		c->last = 0;
		c->min = 0;
		c->max = 0;
		c->n = 0;
	}
	sn_noisetest.seq++;
	sn_noisetest.ack = req;
	LOG_INF("cleared (req %u)", req);
}

void sn_noisetest_add(int ch, int32_t x)
{
	if (ch < 0 || ch >= SN_NT_NCH) {
		return;
	}
	volatile struct sn_noise_ch *c = &sn_noisetest.ch[ch];

	sn_noisetest.seq++;
	if (c->n == 0) {
		c->ref = x;
		c->last = x;
		c->min = x;
		c->max = x;
	}
	int64_t d = (int64_t)x - c->ref;
	int64_t dd = (int64_t)x - c->last;

	c->sum += d;
	c->sumsq += (uint64_t)(d * d);
	if (c->n) {
		c->dsumsq += (uint64_t)(dd * dd);
	}
	if (x < c->min) {
		c->min = x;
	}
	if (x > c->max) {
		c->max = x;
	}
	c->last = x;
	c->n++;
	sn_noisetest.seq++;
}
