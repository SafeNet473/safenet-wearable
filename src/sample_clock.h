#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Bridge nominal 208000-tick time to FIFO-estimated measurement uptime.
 * input_ms is the later input bracketing an interpolated output, never its
 * processing time. Estimates retain batch/ODR and millisecond uncertainty.
 */
struct sample_clock {
	bool valid;
	int64_t last_ms;
};

int sample_clock_selftest(void);

static inline int64_t sample_clock_ms(struct sample_clock *clock, int64_t input_ms,
				     uint64_t logical_ticks, uint64_t bracket_ticks)
{
	/* Adapter guarantees bracket >= logical and difference <= one input period. */
	uint64_t behind_ticks = bracket_ticks - logical_ticks;
	int64_t estimate = input_ms - (int64_t)((behind_ticks + 207) / 208);
	if (estimate < 0) {
		estimate = 0;
	}
	/* Batch-estimate jitter must not reverse the confirmation/gravity timeline. */
	if (clock->valid && estimate < clock->last_ms) {
		estimate = clock->last_ms;
	}
	clock->valid = true;
	clock->last_ms = estimate;
	return estimate;
}
