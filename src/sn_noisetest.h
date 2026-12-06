#pragma once
/* Noise test hook (CONFIG_SN_NOISETEST, bench builds only): running statistics of
 * the raw accelerometer and barometer samples, read over SWD, for A/B tests of
 * supply noise (REG0/REG1 on DC/DC vs LDO) and anything else that might disturb
 * the sensors.
 *
 * Clear: bump .req over SWD. The acquisition thread clears every channel on its
 * next pass (within ~0.5 s) and sets .ack = .req; samples from then on count.
 * Read: .seq is odd while the thread is changing the block. Read .seq, the
 * block, then .seq again; retry unless both are equal and even.
 * Find the address with `nm zephyr.elf | grep sn_noisetest`.
 *
 * Per channel, with d = x - ref (ref = the first sample after a clear, so the
 * sums stay small and the variance doesn't cancel catastrophically):
 *   mean  = ref + sum / n
 *   var   = sumsq / n - (sum / n)^2              (includes slow drift)
 *   sigma = sqrt(dsumsq / (2 * (n - 1)))         (successive differences:
 *                                                 white noise, drift-immune)
 * Units: accelerometer raw LSB (+-16 g: 0.488 mg/LSB), pressure raw LSB
 * (4096 LSB/hPa, 1 LSB = 0.0244 Pa), temperature 0.01 degC (LPS28DFW, once per
 * barometer batch). */
#include <stdint.h>

#define SN_NOISETEST_MAGIC 0x5453534E /* "NSST" */

enum {
	SN_NT_AX,
	SN_NT_AY,
	SN_NT_AZ,
	SN_NT_PRESS,
	SN_NT_TEMP,
	SN_NT_NCH
};

struct sn_noise_ch {
	int64_t  sum;    /* of d */
	uint64_t sumsq;  /* of d^2 */
	uint64_t dsumsq; /* of (x - previous x)^2, n - 1 terms */
	int32_t  ref;
	int32_t  last;
	int32_t  min;
	int32_t  max;
	uint32_t n;
	uint32_t rsv;
}; /* 48 bytes */

struct sn_noisetest {
	uint32_t magic;
	uint32_t req; /* debugger: bump to clear */
	uint32_t ack; /* firmware: = req once cleared */
	uint32_t seq; /* odd while the block is being changed */
	struct sn_noise_ch ch[SN_NT_NCH];
}; /* 256 bytes, ch[] at offset 16 */

#if defined(CONFIG_SN_NOISETEST)
/* Both called from the IMU acquisition thread only (it also polls the barometer). */
void sn_noisetest_poll(void);
void sn_noisetest_add(int ch, int32_t x);
#else
static inline void sn_noisetest_poll(void)
{
}
static inline void sn_noisetest_add(int ch, int32_t x)
{
	(void)ch;
	(void)x;
}
#endif
