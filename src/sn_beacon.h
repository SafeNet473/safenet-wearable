#pragma once
/* Wearable -> anchors: the SafeNet beacon.
 *
 * Advertises sn_adv_t {company, wearable ID (both from sn_prov), event_seq,
 * event_kind} as manufacturer data every SN_BEACON_INTERVAL_MS. Every anchor in
 * range hears each packet with its passive scan and reports RSSI sightings, so
 * the root locates the wearable without any connection.
 *
 * Non-connectable by default. sn_alarm.h makes it connectable only during an
 * alarm, so nothing can connect to a wearable that hasn't raised one. Reminders
 * from the root (sn_remind.h) need no connection: they arrive as anchor
 * advertisements, and the beacon's remind_ack says which one was played.
 *
 * While a link is up the beacon stops, to give the radio to the call: roaming
 * is not a goal, and sn_calls.h pins the anchor. An alert burst still running
 * when the link comes up finishes first, non-connectable, so every anchor in
 * range hears the new event_seq. It restarts fast the moment the link is lost,
 * which also tells the anchors where the wearable is.
 *
 * event_seq says "something happened": sn_beacon_event() bumps it and advertises
 * fast for SN_BEACON_BURST_MS so every anchor in range catches several copies;
 * the root de-duplicates on the seq. It is persisted (settings) so it never goes
 * backwards across a reboot.
 *
 * sn_adv_t's old conn_cnt is now remind_ack (and a reserved 0 byte). */
#include <stdbool.h>
#include <stdint.h>

#include "safenet_proto.h"

#define SN_BEACON_INTERVAL_MS 200
#define SN_BEACON_BURST_MS    2000
#define SN_BEACON_BURST_INT_MS 30

/* Call after bt_enable() and settings_load(). Returns 0 or a negative errno
 * from bt_le_adv_start(). */
int sn_beacon_start(void);
int sn_beacon_stop(void);

/* Bumps event_seq with this enum sn_event_kind, saves it and starts a fast
 * burst. Safe from any thread (the flash write and advertising update run in the
 * system work queue). Returns the new event_seq. */
uint16_t sn_beacon_event(uint8_t kind);

uint16_t sn_beacon_event_seq(void);

/* Advertise at SN_BEACON_BURST_INT_MS for ms from now, with no new event: at a
 * fall candidate, and while waiting for a lost link to come back. */
void sn_beacon_fast(uint32_t ms);

/* Whether an anchor may connect. Takes effect at once. */
void sn_beacon_set_connectable(bool connectable);

/* An anchor's link came up or went down (from sn_call's state changes). */
void sn_beacon_link(bool up);

/* Worn state from the touch sensor: sets SN_WEAR_F_TOUCH, and SN_WEAR_F_WORN
 * while touched, in the top bits of the advertised event_kind (safenet_proto.h).
 * Until the first call the flags stay 0: anchors and the dashboard show no worn info. */
void sn_beacon_set_worn(bool worn);

/* Battery reading (sn_battery.c): from the first call on, every advertisement
 * also carries it as Battery Service Data (safenet_proto.h, sn_batt_ad_t). */
void sn_beacon_set_battery(const sn_batt_t *b);

/* The seq of the reminder just played (sn_remind.h): advertised as
 * sn_adv_t.remind_ack from now on, until the next one. */
void sn_beacon_set_remind_ack(uint8_t seq);

/* Advertising TX power, dBm; the controller picks the nearest level. */
void sn_beacon_set_tx_power(int8_t dbm);
