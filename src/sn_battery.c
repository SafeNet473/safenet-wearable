/* Wearable battery monitor: see sn_battery.h. */
#include <errno.h>
#include <stdlib.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include "sn_battery.h"
#include "sn_beacon.h"

LOG_MODULE_REGISTER(sn_battery, LOG_LEVEL_INF);

const char *sn_battery_state_str(uint8_t state)
{
	static const char *const names[] = {"unknown", "discharging", "charging", "full", "fault"};

	return state < ARRAY_SIZE(names) ? names[state] : "unknown";
}

#define USER DT_PATH(zephyr_user)

#if DT_NODE_EXISTS(DT_NODELABEL(vbatt)) && DT_NODE_HAS_PROP(USER, chg_stat_gpios)

#include <hal/nrf_power.h>

#define SAMPLES 5

static const struct device *const vbatt = DEVICE_DT_GET(DT_NODELABEL(vbatt));
static const struct gpio_dt_spec stat1 = GPIO_DT_SPEC_GET_BY_IDX(USER, chg_stat_gpios, 0);
static const struct gpio_dt_spec stat2 = GPIO_DT_SPEC_GET_BY_IDX(USER, chg_stat_gpios, 1);

static K_MUTEX_DEFINE(lock);
static sn_batt_t latest;
static uint16_t latest_mv;
static bool have;
static int32_t mv_filt; /* smoothed, 0 = restart the filter */

/* Resting voltage vs charge left for the wearable's 320 mAh 402535 LiPo,
 * measured October 2026 (battery-characterizer: 16 mAh steps at a 68 Ohm
 * load, 30 min rests; the mean of the two completed low-current runs, which
 * agree within about 2 %). At about 1 mA the wearable sees close to the
 * resting voltage. 0 % is the rested voltage after a 3.0 V loaded cutoff
 * (3.33 V). The BQ25185 cuts SYS at about 3.0 V, so a small reserve remains
 * below 0 %. The top few percent are the least certain: the tests started
 * 60 s after charging. */
static const struct {
	uint16_t mv;
	uint8_t pct;
} curve[] = {
	{4150, 100}, {4100, 97}, {4050, 93}, {4000, 89}, {3950, 84}, {3900, 80},
	{3850, 75},  {3800, 69}, {3750, 64}, {3700, 58}, {3650, 50}, {3620, 44},
	{3600, 37},  {3580, 30}, {3550, 22}, {3520, 18}, {3500, 15}, {3470, 10},
	{3450, 8},   {3420, 4},  {3400, 3},  {3330, 0},
};

static uint8_t mv_to_pct(int32_t mv)
{
	if (mv >= curve[0].mv) {
		return 100;
	}
	for (size_t i = 1; i < ARRAY_SIZE(curve); i++) {
		if (mv >= curve[i].mv) {
			int32_t hi = curve[i - 1].mv, lo = curve[i].mv;

			return curve[i].pct + (curve[i - 1].pct - curve[i].pct) * (mv - lo) / (hi - lo);
		}
	}
	return 0;
}

static int cmp_i32(const void *a, const void *b)
{
	int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;

	return (x > y) - (x < y);
}

/* Median of SAMPLES reads in mV, or a negative errno. */
static int32_t read_mv(void)
{
	int32_t v[SAMPLES];

	for (int i = 0; i < SAMPLES; i++) {
		struct sensor_value val;
		int err = sensor_sample_fetch_chan(vbatt, SENSOR_CHAN_VOLTAGE);

		if (!err) {
			err = sensor_channel_get(vbatt, SENSOR_CHAN_VOLTAGE, &val);
		}
		if (err) {
			return err;
		}
		v[i] = val.val1 * 1000 + val.val2 / 1000;
	}
	qsort(v, SAMPLES, sizeof(v[0]), cmp_i32);
	return v[SAMPLES / 2];
}

static uint8_t read_state(void)
{
	if (!nrf_power_usbregstatus_vbusdet_get(NRF_POWER)) {
		return SN_BATT_ST_DISCHARGING;
	}

	int s1 = gpio_pin_get_dt(&stat1), s2 = gpio_pin_get_dt(&stat2);

	if (s1 < 0 || s2 < 0) {
		return SN_BATT_ST_UNKNOWN;
	}
	if (!s1) {
		return SN_BATT_ST_FAULT;
	}
	return s2 ? SN_BATT_ST_FULL : SN_BATT_ST_CHARGING;
}

static void batt_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(batt_work, batt_handler);

static void batt_handler(struct k_work *w)
{
	int32_t mv = read_mv();
	uint8_t state = read_state();

	k_work_reschedule(&batt_work, K_SECONDS(SN_BATT_PERIOD_S));
	if (mv < 0) {
		LOG_WRN("VBAT read failed: %d", mv);
		return;
	}

	k_mutex_lock(&lock, K_FOREVER);
	bool state_changed = !have || state != latest.state;

	/* Plugging or unplugging USB steps the voltage (charge current through
	 * the cell's resistance): start the smoothing over. */
	if (state_changed || mv_filt == 0) {
		mv_filt = mv;
	} else {
		mv_filt = (3 * mv_filt + mv) / 4;
	}

	uint8_t pct = mv_to_pct(mv_filt);

	if (state == SN_BATT_ST_FULL) {
		pct = 100;
	} else if (state == SN_BATT_ST_CHARGING) {
		pct = MIN(pct, 99);
	}

	sn_batt_t b = {
		.pct = pct,
		.state = state,
		.vbat20 = (uint8_t)CLAMP((mv_filt + 10) / 20, 1, 255),
	};

	latest = b;
	latest_mv = (uint16_t)mv_filt;
	have = true;
	k_mutex_unlock(&lock);

	if (state_changed) {
		LOG_INF("battery %d mV, %u %%, %s", mv_filt, pct, sn_battery_state_str(state));
	}
	sn_beacon_set_battery(&b);
}

int sn_battery_init(void)
{
	if (!device_is_ready(vbatt) || !gpio_is_ready_dt(&stat1) || !gpio_is_ready_dt(&stat2)) {
		LOG_ERR("battery monitor not ready");
		return -ENODEV;
	}
	/* Open drain with 20 kOhm pull-ups to VCC on the board. */
	(void)gpio_pin_configure_dt(&stat1, GPIO_INPUT);
	(void)gpio_pin_configure_dt(&stat2, GPIO_INPUT);
	k_work_schedule(&batt_work, K_NO_WAIT);
	return 0;
}

bool sn_battery_get(sn_batt_t *out, uint16_t *mv)
{
	k_mutex_lock(&lock, K_FOREVER);
	bool ok = have;

	if (ok) {
		*out = latest;
		*mv = latest_mv;
	}
	k_mutex_unlock(&lock);
	return ok;
}

#else /* no battery monitor on this board */

int sn_battery_init(void)
{
	return -ENODEV;
}

bool sn_battery_get(sn_batt_t *out, uint16_t *mv)
{
	return false;
}

#endif
