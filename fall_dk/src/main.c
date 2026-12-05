/* SafeNet wearable: connectable advertiser carrying {wearable_id, conn_cnt}.
 *
 * conn_cnt orders attach announcements at the root. The advertisement shows
 * N; the anchor that connects reports N in its ATTACH; on connect we bump to
 * N+1 so the next anchor reports a higher value. The counter is persisted so
 * a reboot never makes it go backwards.
 *
 * Alerts: a fall (fall_task.c) or Button 1 (SOS) bumps the persisted
 * event_seq carried in the advertisement. An anchor only scans while not
 * connected, so we drop the connection; the anchor rescans, sees the new
 * event_seq, sends SN_T_ALERT to the root and reconnects.
 *
 * Worn: on boards with a `touch0` alias (AT42QT1010), touched = worn. The
 * state rides in the top bits of the advertisement's event_kind
 * (SN_WEAR_F_TOUCH | SN_WEAR_F_WORN), updated on every press and release.
 *
 * LEDs (2, 3, 4 latch; Button 2 clears them):
 *   LED1  anchor connected
 *   LED2  IMU: the classifier said FALL
 *   LED3  alert: IMU AND stillness AND barometer (a real fall), or SOS
 *   LED4  barometer alone: dropped >= CONFIG_SN_FALL_BARO_MIN_DROP_CM */
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <dk_buttons_and_leds.h>

#include "safenet_proto.h"
#include "fall_task.h"
#include "event_log.h"
#include "sn_touch.h"

#define HAS_TOUCH DT_NODE_EXISTS(DT_ALIAS(touch0))

LOG_MODULE_REGISTER(wearable, LOG_LEVEL_INF);

#define CONN_LED  DK_LED1
#define IMU_LED   DK_LED2
#define ALERT_LED DK_LED3
#define BARO_LED  DK_LED4
#define SOS_BTN   DK_BTN1_MSK
#define CLEAR_BTN DK_BTN2_MSK

static uint16_t conn_cnt;
static uint16_t event_seq;
static uint8_t event_kind;
static uint8_t wear_flags; /* SN_WEAR_F_*; 0 without a touch sensor */
static struct bt_conn *cur_conn;

static sn_adv_t adv_mfg = {
	.company = sys_cpu_to_le16(SN_COMPANY_ID),
	.wearable_id = CONFIG_SN_WEARABLE_ID,
};

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
	BT_DATA(BT_DATA_MANUFACTURER_DATA, &adv_mfg, sizeof(adv_mfg)),
};

/* Name in the scan response only, for nRF Connect debugging. */
static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

/* 100-150 ms: quick to find for the bench test. Raise for battery life. */
#define ADV_PARAM BT_LE_ADV_PARAM(BT_LE_ADV_OPT_CONN, BT_GAP_ADV_FAST_INT_MIN_2, \
				  BT_GAP_ADV_FAST_INT_MAX_2, NULL)

static int cnt_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (strcmp(name, "conn_cnt") == 0 && len == sizeof(conn_cnt)) {
		return read_cb(cb_arg, &conn_cnt, sizeof(conn_cnt)) < 0 ? -EIO : 0;
	}
	if (strcmp(name, "event_seq") == 0 && len == sizeof(event_seq)) {
		return read_cb(cb_arg, &event_seq, sizeof(event_seq)) < 0 ? -EIO : 0;
	}
	return -ENOENT;
}

SETTINGS_STATIC_HANDLER_DEFINE(sn, "sn", NULL, cnt_set, NULL, NULL);

/* Flash writes stay out of the BT callbacks. */
static void save_work_handler(struct k_work *work)
{
	int err = settings_save_one("sn/conn_cnt", &conn_cnt, sizeof(conn_cnt));

	if (err) {
		LOG_ERR("save conn_cnt: %d", err);
	}
	err = settings_save_one("sn/event_seq", &event_seq, sizeof(event_seq));
	if (err) {
		LOG_ERR("save event_seq: %d", err);
	}
}
static K_WORK_DEFINE(save_work, save_work_handler);

static void adv_work_handler(struct k_work *work)
{
	/* sn_adv_t no longer carries conn_cnt (remind_ack since 2026-12-05);
	 * today's scan-only anchors never read it. Left at 0. */
	adv_mfg.event_seq = sys_cpu_to_le16(event_seq);
	adv_mfg.event_kind = event_kind | wear_flags;

	int err = bt_le_adv_start(ADV_PARAM, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (err) {
		LOG_ERR("adv start: %d", err);
		return;
	}
	LOG_INF("advertising id=%d conn_cnt=%u event_seq=%u", CONFIG_SN_WEARABLE_ID, conn_cnt,
		event_seq);
}
static K_WORK_DEFINE(adv_work, adv_work_handler);

/* ---- Alerts ------------------------------------------------------------- */

static atomic_t pending_kind;

/* Runs on the system work queue, like adv_work and save_work, so the
 * counters are only touched from one thread. */
static void alert_work_handler(struct k_work *work)
{
	uint8_t kind = (uint8_t)atomic_set(&pending_kind, SN_EVT_NONE);

	if (kind == SN_EVT_NONE) {
		return;
	}
	event_seq++;
	event_kind = kind;
	k_work_submit(&save_work);
	dk_set_led_on(ALERT_LED);
	LOG_WRN("ALERT %s event_seq=%u", kind == SN_EVT_FALL ? "FALL" : "SOS", event_seq);

	if (cur_conn) {
		/* recycled() re-advertises with the new event_seq. */
		bt_conn_disconnect(cur_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	} else {
		/* Still advertising: change the data in place. Stop + start here
		 * failed with -EALREADY (2026-10-24), leaving the old event_seq
		 * on air. If not advertising, start (already on the system work
		 * queue, so call the handler directly). */
		adv_mfg.event_seq = sys_cpu_to_le16(event_seq);
		adv_mfg.event_kind = event_kind | wear_flags;
		int err = bt_le_adv_update_data(ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

		if (err) {
			LOG_INF("adv update: %d, restarting", err);
			adv_work_handler(NULL);
		} else {
			LOG_INF("advertising event_seq=%u", event_seq);
		}
	}
}
static K_WORK_DEFINE(alert_work, alert_work_handler);

/* ---- Worn (touch sensor) ---------------------------------------------- */

#if HAS_TOUCH
static struct sn_touch touch;

/* System work queue, like adv_work and alert_work. */
static void on_touch(struct sn_touch *t, const struct sn_touch_evt *evt, void *user)
{
	if (evt->type == SN_TOUCH_HOLD) {
		return;
	}
	bool worn = evt->type == SN_TOUCH_PRESS;

	wear_flags = SN_WEAR_F_TOUCH | (worn ? SN_WEAR_F_WORN : 0);
	adv_mfg.event_kind = event_kind | wear_flags;
	/* Fails while not advertising; adv_work_handler then picks it up. */
	int err = bt_le_adv_update_data(ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	LOG_INF("touch: %s (held %u ms%s), adv update %d", worn ? "worn" : "NOT worn",
		evt->held_ms, evt->recal ? ", recal" : "", err);
}

static void touch_init(void)
{
	static const struct sn_touch_config cfg = {
		.out = GPIO_DT_SPEC_GET(DT_ALIAS(touch0), gpios),
	};
	int err = sn_touch_init(&touch, &cfg, on_touch, NULL);

	if (err) {
		LOG_ERR("touch init: %d (worn not reported)", err);
		return;
	}
	bool worn = sn_touch_is_touched(&touch);

	wear_flags = SN_WEAR_F_TOUCH | (worn ? SN_WEAR_F_WORN : 0);
	sn_touch_enable(&touch, true);
	LOG_INF("touch: %s at boot", worn ? "worn" : "NOT worn");
}
#endif

static void raise_alert(uint8_t kind)
{
	atomic_set(&pending_kind, kind);
	k_work_submit(&alert_work);
}

/* Called from the fall detector thread. */
static void on_fall(float score, float threshold)
{
	LOG_WRN("fall detected (score %.2f >= %.2f)", (double)score, (double)threshold);
	raise_alert(SN_EVT_FALL);
}

static void on_imu_fall(float score, float threshold)
{
	dk_set_led_on(IMU_LED);
}

static void on_baro_drop(int16_t drop_cm)
{
	dk_set_led_on(BARO_LED);
}

static void button_changed(uint32_t state, uint32_t has_changed)
{
	uint32_t pressed = state & has_changed;

	if (pressed & SOS_BTN) {
		raise_alert(SN_EVT_SOS);
	}
	if (pressed & CLEAR_BTN) {
		dk_set_leds_state(0, DK_LED2_MSK | DK_LED3_MSK | DK_LED4_MSK);
	}
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (err) {
		LOG_WRN("connect failed: 0x%02x", err);
		return;
	}
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	LOG_INF("connected to %s with conn_cnt=%u", addr, conn_cnt);
	cur_conn = bt_conn_ref(conn);

	conn_cnt++;
	k_work_submit(&save_work);
	dk_set_led_on(CONN_LED);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("disconnected (reason 0x%02x)", reason);
	if (cur_conn) {
		bt_conn_unref(cur_conn);
		cur_conn = NULL;
	}
	dk_set_led_off(CONN_LED);
}

/* Connection object freed: safe to advertise again (with the new conn_cnt). */
static void recycled(void)
{
	k_work_submit(&adv_work);
}

/* The LSM6DSO driver is deferred (fall_sensors.overlay): wait until the chip
 * answers, then start it. A driver init that runs too early fails for good. */
#define LSM6DSO_WHO_AM_I     0x0F
#define LSM6DSO_ID           0x6C
#define IMU_WAIT_TRIES       30
#define IMU_WAIT_INTERVAL_MS 100

static int imu_init(void)
{
	const struct device *imu = DEVICE_DT_GET_ONE(st_lsm6dso);
	const struct i2c_dt_spec bus = I2C_DT_SPEC_GET(DT_INST(0, st_lsm6dso));
	uint8_t id = 0;

	for (int i = 1; i <= IMU_WAIT_TRIES; i++) {
		if (i2c_reg_read_byte_dt(&bus, LSM6DSO_WHO_AM_I, &id) == 0 && id == LSM6DSO_ID) {
			int err = device_init(imu);

			LOG_INF("IMU answered on try %d, driver init %d", i, err);
			return err;
		}
		k_sleep(K_MSEC(IMU_WAIT_INTERVAL_MS));
	}
	LOG_ERR("IMU not answering after %d ms (last WHO_AM_I 0x%02x)",
		IMU_WAIT_TRIES * IMU_WAIT_INTERVAL_MS, id);
	return -ENODEV;
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

int main(void)
{
	int err;

	/* Why did we (re)boot? Power-on/brownout = power; lockup/soft/watchdog = crash. */
	uint32_t cause = 0;

	if (hwinfo_get_reset_cause(&cause) == 0) {
		LOG_WRN("reset cause 0x%08x:%s%s%s%s%s%s", cause,
			cause & RESET_POR ? " power-on" : "",
			cause & RESET_BROWNOUT ? " BROWNOUT" : "",
			cause & RESET_PIN ? " reset-pin" : "",
			cause & RESET_SOFTWARE ? " SOFTWARE(crash/reboot)" : "",
			cause & RESET_CPU_LOCKUP ? " LOCKUP(crash)" : "",
			cause & RESET_WATCHDOG ? " WATCHDOG" : "");
		hwinfo_clear_reset_cause();
	}
	dk_leds_init();
	err = dk_buttons_init(button_changed);
	if (err) {
		LOG_ERR("buttons init: %d", err);
	}

	err = settings_subsys_init();
	if (err) {
		LOG_ERR("settings init: %d", err);
	}
	settings_load();
	event_log_init(cause);

	/* A power cut between connect and save could replay the last value;
	 * bumping on every boot rules that out. */
	conn_cnt++;
	k_work_submit(&save_work);

	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable: %d", err);
		return 0;
	}

#if HAS_TOUCH
	/* Before the first advertisement, so it already carries the flags. */
	touch_init();
#endif
	k_work_submit(&adv_work);

	/* After BT so a missing IMU never stops the beacon (SOS still works). */
	static const struct fall_task_cbs fall_cbs = {
		.fall = on_fall,
		.imu_fall = on_imu_fall,
		.baro_drop = on_baro_drop,
	};

	err = imu_init();
	if (!err) {
		err = fall_task_start(&fall_cbs);
	}
	if (err) {
		static const float none[3];

		LOG_ERR("fall detection OFF (%d); Button 1 SOS still works", err);
		/* No USB during a test: keep it in the flash log, and LED1 stays on. */
		event_log_add(EV_IMU_MISSING, 0, 0, none, EV_NO_STD, EV_NO_DROP, EV_NO_DROP, 0);
		dk_set_led_on(CONN_LED);
	}
	return 0;
}
