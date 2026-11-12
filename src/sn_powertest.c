/* Power test hook: see sn_powertest.h. */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>

#include "sn_powertest.h"

LOG_MODULE_REGISTER(sn_powertest, LOG_LEVEL_INF);

#define LSM6_CTRL1_XL   0x10
#define LSM6_CTRL6_C    0x15
#define LSM6_XL_HM_MODE 0x10
#define BARO_WHO_AM_I   0x0f
#define BARO_CTRL_REG1  0x10
#define LPS28_ID        0xb4
#define LPS28_ODR_25HZ  0x20 /* ODR[6:3] = 0100, as sn_baro.c */

static const struct i2c_dt_spec imu = I2C_DT_SPEC_GET(DT_COMPAT_GET_ANY_STATUS_OKAY(st_lsm6dso));
static const struct i2c_dt_spec baro = I2C_DT_SPEC_GET(DT_NODELABEL(lps33));

volatile struct sn_powertest sn_powertest = {
	.magic = SN_POWERTEST_MAGIC,
	.imu_hm_off = SN_POWERTEST_KEEP,
	.baro_avg = SN_POWERTEST_KEEP,
};

static int apply(void)
{
	uint8_t v, id;
	int err = 0;

	if (sn_powertest.imu_hm_off != SN_POWERTEST_KEEP) {
		err = i2c_reg_update_byte_dt(&imu, LSM6_CTRL6_C, LSM6_XL_HM_MODE,
					     sn_powertest.imu_hm_off ? LSM6_XL_HM_MODE : 0);
		if (err) {
			return err;
		}
	}
	if (sn_powertest.baro_avg != SN_POWERTEST_KEEP) {
		err = i2c_reg_read_byte_dt(&baro, BARO_WHO_AM_I, &id);
		if (err) {
			return err;
		}
		if (id != LPS28_ID) {
			return -ENOTSUP; /* the LPS33 has no AVG field */
		}
		/* Power down, then 25 Hz with the new averaging (as at setup). */
		err = i2c_reg_write_byte_dt(&baro, BARO_CTRL_REG1, 0);
		if (!err) {
			err = i2c_reg_write_byte_dt(&baro, BARO_CTRL_REG1,
						    LPS28_ODR_25HZ | (sn_powertest.baro_avg & 0x07));
		}
		if (err) {
			return err;
		}
	}
	(void)i2c_reg_read_byte_dt(&imu, LSM6_CTRL6_C, &v);
	sn_powertest.rb_ctrl6_c = v;
	(void)i2c_reg_read_byte_dt(&imu, LSM6_CTRL1_XL, &v);
	sn_powertest.rb_ctrl1_xl = v;
	(void)i2c_reg_read_byte_dt(&baro, BARO_CTRL_REG1, &v);
	sn_powertest.rb_baro_ctrl1 = v;
	return 0;
}

void sn_powertest_poll(void)
{
	uint32_t req = sn_powertest.req;

	if (req == sn_powertest.done) {
		return;
	}
	sn_powertest.err = apply();
	sn_powertest.done = req;
	LOG_INF("powertest %u: imu_hm_off=%u baro_avg=%u -> CTRL6_C 0x%02x CTRL1_XL 0x%02x "
		"baro CTRL_REG1 0x%02x (%d)", req, sn_powertest.imu_hm_off, sn_powertest.baro_avg,
		sn_powertest.rb_ctrl6_c, sn_powertest.rb_ctrl1_xl, sn_powertest.rb_baro_ctrl1,
		sn_powertest.err);
}
