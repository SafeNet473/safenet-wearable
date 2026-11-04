/* Startup regression checks for the sensor-time bridge, before acquisition. */
#include "sample_clock.h"
#include "timing_adapter.h"

struct clock_test {
	struct sample_clock clock;
	int64_t input_ms;
	unsigned outputs, errors;
};

static void check_output(void *ctx, AccelSample sample, uint64_t logical, uint64_t bracket)
{
	struct clock_test *test = ctx;
	(void)sample;
	int64_t mapped = sample_clock_ms(&test->clock, test->input_ms, logical, bracket);
	/* Independent reference: 200 Hz outputs are 5 ms apart. */
	int64_t expected = 10000 + (int64_t)test->outputs * 5;
	if (mapped > expected || mapped < expected - 1) {
		test->errors++;
	}
	test->outputs++;
}


int sample_clock_selftest(void)
{
	struct sample_clock clock = {0};
	if (sample_clock_ms(&clock, 1000, 1000, 1000) != 1000 ||
	    sample_clock_ms(&clock, 1005, 1040, 2000) != 1000 ||
	    sample_clock_ms(&clock, 1010, 2080, 3000) != 1005) {
		return 1;
	}
	/* A backward FIFO batch estimate cannot reverse the output timeline. */
	if (sample_clock_ms(&clock, 1004, 3120, 4000) != 1005) {
		return 2;
	}
	/* A new stream discards the old timestamp floor. */
	clock = (struct sample_clock){0};
	if (sample_clock_ms(&clock, 500, 0, 0) != 500) {
		return 3;
	}
	clock = (struct sample_clock){0};
	if (sample_clock_ms(&clock, 1, 0, 1000) != 0) {
		return 4;
	}
	/* Long-running nominal timestamps must not truncate to 32 bits. */
	clock = (struct sample_clock){0};
	uint64_t base = UINT64_C(1) << 40;
	if (sample_clock_ms(&clock, INT64_C(5000000000), base, base + 1000) !=
	    INT64_C(4999999995)) {
		return 5;
	}
	/* Exercise the real 208 -> 200 Hz adapter across FIFO batches. Arrival
	 * schedules do not enter this mapping; input timestamps represent sampling. */
	TimingAdapter adapter;
	struct clock_test test = {0};
	if (!timing_adapter_init(&adapter, 1040, 1500)) {
		return 6;
	}
	AccelSample sample = {.ax = 0, .ay = 0, .az = 1};
	for (unsigned i = 0; i <= 416; ++i) {
		test.input_ms = 10000 + (int64_t)((uint64_t)i * 1000 / 208);
		(void)timing_adapter_push(&adapter, sample, (uint64_t)i * 1000,
					  check_output, &test);
	}
	if (test.errors || test.outputs != 401) {
		return 7;
	}
	return 0;
}
