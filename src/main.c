/* SafeNet wearable: connectable advertiser carrying {wearable_id, conn_cnt}.
 *
 * conn_cnt orders attach announcements at the root. The advertisement shows
 * N; the anchor that connects reports N in its ATTACH; on connect we bump to
 * N+1 so the next anchor reports a higher value. The counter is persisted so
 * a reboot never makes it go backwards. */
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <dk_buttons_and_leds.h>

#include "safenet_proto.h"

LOG_MODULE_REGISTER(wearable, LOG_LEVEL_INF);

#define CONN_LED DK_LED1

static uint16_t conn_cnt;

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
}
static K_WORK_DEFINE(save_work, save_work_handler);

static void adv_work_handler(struct k_work *work)
{
	adv_mfg.conn_cnt = sys_cpu_to_le16(conn_cnt);

	int err = bt_le_adv_start(ADV_PARAM, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (err) {
		LOG_ERR("adv start: %d", err);
		return;
	}
	LOG_INF("advertising id=%d conn_cnt=%u", CONFIG_SN_WEARABLE_ID, conn_cnt);
}
static K_WORK_DEFINE(adv_work, adv_work_handler);

static void connected(struct bt_conn *conn, uint8_t err)
{
	char addr[BT_ADDR_LE_STR_LEN];

	if (err) {
		LOG_WRN("connect failed: 0x%02x", err);
		return;
	}
	bt_addr_le_to_str(bt_conn_get_dst(conn), addr, sizeof(addr));
	LOG_INF("connected to %s with conn_cnt=%u", addr, conn_cnt);

	conn_cnt++;
	k_work_submit(&save_work);
	dk_set_led_on(CONN_LED);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_INF("disconnected (reason 0x%02x)", reason);
	dk_set_led_off(CONN_LED);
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

	dk_leds_init();

	err = settings_subsys_init();
	if (err) {
		LOG_ERR("settings init: %d", err);
	}
	settings_load();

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
	return 0;
}
