/* Wearable beacon: see sn_beacon.h. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

#include "safenet_proto.h"
#include "sn_beacon.h"
#include "sn_txpower.h"
#include "sn_prov.h"

LOG_MODULE_REGISTER(sn_beacon, LOG_LEVEL_INF);

#define MS_TO_ADV(ms) ((ms) * 8 / 5) /* units of 0.625 ms */
#define RETRY_MS      50

static sn_adv_t adv = {
	.company = sys_cpu_to_le16(SN_COMPANY_ID),
	.wearable_id = CONFIG_SN_WEARABLE_ID,
};
static sn_batt_ad_t batt_ad = {.uuid = sys_cpu_to_le16(SN_BATT_UUID16)};
/* The battery Service Data goes last: it's sent only once sn_beacon_set_battery()
 * has a reading (n_ad = 3), and old anchors stop parsing at sn_adv_t anyway.
 * 3 + 10 + 7 = 20 of the 31 bytes. */
static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
	BT_DATA(BT_DATA_MANUFACTURER_DATA, &adv, sizeof(adv)),
	BT_DATA(BT_DATA_SVC_DATA16, &batt_ad, sizeof(batt_ad)),
};
static size_t n_ad = ARRAY_SIZE(ad) - 1;

static K_MUTEX_DEFINE(lock);
static uint16_t event_seq;
static uint8_t event_kind;
static uint8_t wear_flags; /* SN_WEAR_F_*, 0 until sn_beacon_set_worn() */
static bool running, connectable, link;
static int8_t adv_dbm = 0;
static int64_t fast_until;

static int seq_set(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	if (strcmp(name, "event_seq") == 0 && len == sizeof(event_seq)) {
		return read_cb(cb_arg, &event_seq, sizeof(event_seq)) < 0 ? -EIO : 0;
	}
	return -ENOENT;
}
SETTINGS_STATIC_HANDLER_DEFINE(sn_beacon, "sn", NULL, seq_set, NULL, NULL);

static void save_handler(struct k_work *w)
{
	int err = settings_save_one("sn/event_seq", &event_seq, sizeof(event_seq));

	if (err) {
		LOG_ERR("save event_seq: %d", err);
	}
}
static K_WORK_DEFINE(save_work, save_handler);

static void adv_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(adv_work, adv_handler);

/* Restarts advertising with the current settings. Runs on the system work queue. */
static void adv_handler(struct k_work *w)
{
	k_mutex_lock(&lock, K_FOREVER);

	int64_t now = k_uptime_get();
	bool fast = now < fast_until;
	uint32_t ms = fast ? SN_BEACON_BURST_INT_MS : SN_BEACON_INTERVAL_MS;
	/* Identity address in both modes: anchors connect to the address they
	 * heard, and a non-connectable advertiser would otherwise rotate it. No
	 * scan response either, which would make it scannable (ADV_SCAN_IND), a
	 * type anchors ignore. */
	/* With a link up, finish the alert burst non-connectable so every anchor
	 * in range still hears the new event_seq, then go quiet for the call. */
	bool conn_ok = connectable && !link;
	bool on = running && (!link || fast);
	struct bt_le_adv_param param = BT_LE_ADV_PARAM_INIT(
		BT_LE_ADV_OPT_USE_IDENTITY | (conn_ok ? BT_LE_ADV_OPT_CONN : 0),
		MS_TO_ADV(ms), MS_TO_ADV(ms) + 16, NULL);
	int err = 0;
	int8_t sel = 0;

	adv.event_seq = sys_cpu_to_le16(event_seq);
	adv.event_kind = event_kind | wear_flags;
	(void)bt_le_adv_stop();
	if (on) {
		err = bt_le_adv_start(&param, ad, n_ad, NULL, 0);
		if (err && conn_ok) {
			/* The one connection slot is taken (a link nobody uses, review
			 * F-29): stay heard, so a new alert still gets out. A freed
			 * connection re-arms the connectable advert (recycled()). */
			param.options &= ~BT_LE_ADV_OPT_CONN;
			conn_ok = false;
			err = bt_le_adv_start(&param, ad, n_ad, NULL, 0);
		}
		if (err) {
			/* Typically the last connection isn't freed yet. */
			k_work_reschedule(&adv_work, K_MSEC(RETRY_MS));
		} else {
			(void)sn_txp_adv(adv_dbm, &sel);
			if (fast) {
				k_work_reschedule(&adv_work, K_MSEC(fast_until - now + 1));
			}
		}
	}
	k_mutex_unlock(&lock);
	if (!err && on) {
		LOG_INF("beacon %s, %s, %d dBm, event_seq=%u",
			conn_ok ? "connectable" : "not connectable", fast ? "fast" : "slow", sel,
			event_seq);
	}
}

static void update(void)
{
	k_work_reschedule(&adv_work, K_NO_WAIT);
}

/* A connection stops a connectable advertiser, and nothing else restarted it
 * for a link the alarm didn't ask for. Re-plan on every connection, and again
 * once its object is freed and connectable adverts can start. */
static void beacon_connected(struct bt_conn *conn, uint8_t err)
{
	update();
}

static void beacon_recycled(void)
{
	update();
}

BT_CONN_CB_DEFINE(beacon_conn_cbs) = {
	.connected = beacon_connected,
	.recycled = beacon_recycled,
};

int sn_beacon_start(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	/* Provisioned company and wearable ID (sn_prov), else the build's. */
	adv.company = sys_cpu_to_le16(sn_prov_company());
	adv.wearable_id = sn_prov_device_id();
	running = true;
	k_mutex_unlock(&lock);
	update();
	return 0;
}

int sn_beacon_stop(void)
{
	k_mutex_lock(&lock, K_FOREVER);
	running = false;
	k_mutex_unlock(&lock);
	k_work_cancel_delayable(&adv_work);
	return bt_le_adv_stop();
}

uint16_t sn_beacon_event(uint8_t kind)
{
	k_mutex_lock(&lock, K_FOREVER);
	event_seq++;
	event_kind = kind;
	fast_until = k_uptime_get() + SN_BEACON_BURST_MS;

	uint16_t seq = event_seq;

	k_mutex_unlock(&lock);
	k_work_submit(&save_work);
	update();
	return seq;
}

uint16_t sn_beacon_event_seq(void)
{
	return event_seq;
}

void sn_beacon_fast(uint32_t ms)
{
	k_mutex_lock(&lock, K_FOREVER);
	fast_until = MAX(fast_until, k_uptime_get() + ms);
	k_mutex_unlock(&lock);
	update();
}

void sn_beacon_link(bool up)
{
	k_mutex_lock(&lock, K_FOREVER);
	link = up;
	k_mutex_unlock(&lock);
	update();
}

void sn_beacon_set_worn(bool worn)
{
	uint8_t f = SN_WEAR_F_TOUCH | (worn ? SN_WEAR_F_WORN : 0);

	k_mutex_lock(&lock, K_FOREVER);
	bool changed = wear_flags != f;

	wear_flags = f;
	k_mutex_unlock(&lock);
	if (changed) {
		update();
	}
}

void sn_beacon_set_tx_power(int8_t dbm)
{
	k_mutex_lock(&lock, K_FOREVER);
	bool changed = adv_dbm != dbm;

	adv_dbm = dbm;
	k_mutex_unlock(&lock);
	if (changed) {
		update();
	}
}

void sn_beacon_set_connectable(bool c)
{
	k_mutex_lock(&lock, K_FOREVER);
	bool changed = connectable != c;

	connectable = c;
	k_mutex_unlock(&lock);
	if (changed) {
		update();
	}
}

void sn_beacon_set_battery(const sn_batt_t *b)
{
	k_mutex_lock(&lock, K_FOREVER);
	/* Restarting advertising for 20 mV of noise isn't worth it: a new
	 * percentage or state, or a 40 mV move, is. */
	bool changed = n_ad != ARRAY_SIZE(ad) || b->pct != batt_ad.batt.pct ||
		       b->state != batt_ad.batt.state ||
		       abs((int)b->vbat20 - (int)batt_ad.batt.vbat20) >= 2;

	if (changed) {
		batt_ad.batt = *b;
		n_ad = ARRAY_SIZE(ad);
	}
	k_mutex_unlock(&lock);
	if (changed) {
		update();
	}
}
