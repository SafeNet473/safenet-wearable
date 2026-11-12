#pragma once
/* Power test hook (CONFIG_SN_POWERTEST, bench builds only): sensor settings
 * changed at run time from a debugger, for A/B current measurements.
 *
 * Write the wanted settings into `sn_powertest` over SWD, then bump .req. The
 * IMU acquisition thread, which owns the I2C bus, applies them on its next
 * wake-up (every 0.5 s with INT1), reads the registers back into .rb_*, and
 * sets .done = .req (.err = 0 or a negative errno). Find the address with
 * `nm zephyr.elf | grep sn_powertest`. */
#include <stdint.h>

#define SN_POWERTEST_MAGIC 0x54535450 /* "PTST" */
#define SN_POWERTEST_KEEP  0xFF

struct sn_powertest {
	uint32_t magic;
	uint32_t req;       /* debugger: bump to apply */
	uint32_t done;      /* firmware: = req once applied */
	int32_t  err;
	uint8_t  imu_hm_off; /* 1: LSM6DSOX CTRL6_C XL_HM_MODE = 1 (high-performance off); 0: on; KEEP */
	uint8_t  baro_avg;   /* LPS28DFW CTRL_REG1 AVG code (0 = 4 ... 3 = 32 ... 7 = 512); KEEP */
	uint8_t  rb_ctrl6_c; /* read back after applying */
	uint8_t  rb_ctrl1_xl;
	uint8_t  rb_baro_ctrl1;
	uint8_t  rsv[3];
};

#if defined(CONFIG_SN_POWERTEST)
/* Called from the acquisition thread only. */
void sn_powertest_poll(void);
#else
static inline void sn_powertest_poll(void)
{
}
#endif
