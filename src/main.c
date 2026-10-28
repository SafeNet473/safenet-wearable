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
 * nRF52840 DK LEDs (2, 3, 4 latch; Button 2 clears them):
 *   LED1  anchor connected
 *   LED2  IMU: the classifier said FALL
 *   LED3  alert: IMU AND stillness AND barometer (a real fall), or SOS
 *   LED4  barometer alone: dropped >= CONFIG_SN_FALL_BARO_MIN_DROP_CM
 * Pro Micro: onboard LED goes low on a fall alert; external LEDs on P0.20
 * (IMU fall candidate) and P0.17 (barometer drop) latch on their triggers. */
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#ifndef CONFIG_BOARD_PROMICRO_NRF52840
#include <dk_buttons_and_leds.h>
#endif

#include "safenet_proto.h"
#include "fall_task.h"
#include "event_log.h"

LOG_MODULE_REGISTER(wearable, LOG_LEVEL_INF);

#ifdef CONFIG_BOARD_PROMICRO_NRF52840
static const struct gpio_dt_spec alert_led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec baro_led = GPIO_DT_SPEC_GET(DT_ALIAS(baro_led), gpios);
static const struct gpio_dt_spec accel_led = GPIO_DT_SPEC_GET(DT_ALIAS(accel_led), gpios);
static bool alert_led_ready;
static bool baro_led_ready;
static bool accel_led_ready;

static void set_alert_led(bool on)
{
	if (!alert_led_ready) {
		return;
	}

	int err = gpio_pin_set_dt(&alert_led, on);

	if (err) {
		LOG_ERR("alert LED set: %d", err);
	}
}

static void set_baro_led(bool on)
{
	if (!baro_led_ready) {
		return;
	}

	int err = gpio_pin_set_dt(&baro_led, on);

	if (err) {
		LOG_ERR("barometer LED set: %d", err);
	}
}

static void set_accel_led(bool on)
{
	if (!accel_led_ready) {
		return;
	}

	int err = gpio_pin_set_dt(&accel_led, on);

	if (err) {
		LOG_ERR("accelerometer LED set: %d", err);
	}
}
#else
#define CONN_LED  DK_LED1
#define IMU_LED   DK_LED2
#define ALERT_LED DK_LED3
#define BARO_LED  DK_LED4
#define SOS_BTN   DK_BTN1_MSK
#define CLEAR_BTN DK_BTN2_MSK
#endif

static uint16_t conn_cnt;
static uint16_t event_seq;
static uint8_t event_kind;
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
	adv_mfg.conn_cnt = sys_cpu_to_le16(conn_cnt);
	adv_mfg.event_seq = sys_cpu_to_le16(event_seq);
	adv_mfg.event_kind = event_kind;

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
#ifdef CONFIG_BOARD_PROMICRO_NRF52840
	if (kind == SN_EVT_FALL) {
		set_alert_led(false);
	}
#else
	dk_set_led_on(ALERT_LED);
#endif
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
		adv_mfg.event_kind = event_kind;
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
#ifdef CONFIG_BOARD_PROMICRO_NRF52840
	LOG_INF("IMU fall candidate (score %.2f >= %.2f)", (double)score, (double)threshold);
	set_accel_led(true);
#else
	dk_set_led_on(IMU_LED);
#endif
}

static void on_baro_drop(int16_t drop_cm)
{
#ifdef CONFIG_BOARD_PROMICRO_NRF52840
	LOG_INF("barometer drop %d cm", drop_cm);
	set_baro_led(true);
#else
	dk_set_led_on(BARO_LED);
#endif
}

#ifndef CONFIG_BOARD_PROMICRO_NRF52840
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
#endif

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
#ifndef CONFIG_BOARD_PROMICRO_NRF52840
	dk_set_led_on(CONN_LED);
#endif
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("disconnected (reason 0x%02x)", reason);
	if (cur_conn) {
		bt_conn_unref(cur_conn);
		cur_conn = NULL;
	}
#ifndef CONFIG_BOARD_PROMICRO_NRF52840
	dk_set_led_off(CONN_LED);
#endif
}

/* Connection object freed: safe to advertise again (with the new conn_cnt). */
static void recycled(void)
{
	k_work_submit(&adv_work);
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
#ifdef CONFIG_BOARD_PROMICRO_NRF52840
	err = gpio_pin_configure_dt(&alert_led, GPIO_OUTPUT_ACTIVE);
	if (err) {
		LOG_ERR("alert LED init (P0.15): %d", err);
	} else {
		alert_led_ready = true;
	}
	err = gpio_pin_configure_dt(&baro_led, GPIO_OUTPUT_INACTIVE);
	if (err) {
		LOG_ERR("barometer LED init (P0.17): %d", err);
	} else {
		baro_led_ready = true;
	}
	err = gpio_pin_configure_dt(&accel_led, GPIO_OUTPUT_INACTIVE);
	if (err) {
		LOG_ERR("accelerometer LED init (P0.20): %d", err);
	} else {
		accel_led_ready = true;
	}
#else
	dk_leds_init();
	err = dk_buttons_init(button_changed);
	if (err) {
		LOG_ERR("buttons init: %d", err);
	}
#endif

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

	k_work_submit(&adv_work);

	/* After BT so a missing IMU never stops the beacon (SOS still works). */
	static const struct fall_task_cbs fall_cbs = {
		.fall = on_fall,
		.imu_fall = on_imu_fall,
		.baro_drop = on_baro_drop,
	};

	err = fall_task_start(&fall_cbs);
	if (err) {
		LOG_ERR("fall detection OFF (%d); Button 1 SOS still works", err);
	}
	return 0;
}
