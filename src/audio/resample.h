/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BAP_PCM_RESAMPLE_H
#define BAP_PCM_RESAMPLE_H
#include <stdint.h>
#include <stddef.h>

/* Streaming linear interpolation. Rates are reduced by their common factor:
 * microphone 125 -> 128, speaker 128 -> 125. State spans LC3 frames.
 */
struct pcm_resampler {
	int32_t previous;
	uint32_t phase;
};

static inline size_t pcm_resample(struct pcm_resampler *s, const int16_t *input,
				 size_t count, int16_t *output, uint32_t in_rate,
				 uint32_t out_rate)
{
	size_t n = 0;

	for (size_t i = 0; i < count; i++) {
		while (s->phase < out_rate) {
			output[n++] = s->previous +
				((int32_t)input[i] - s->previous) * (int32_t)s->phase /
				(int32_t)out_rate;
			s->phase += in_rate;
		}
		s->phase -= out_rate;
		s->previous = input[i];
	}
	return n;
}
#endif
