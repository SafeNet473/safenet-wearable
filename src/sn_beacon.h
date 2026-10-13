#pragma once
/* Wearable -> anchors: the SafeNet beacon.
 *
 * Advertises sn_adv_t {SN_COMPANY_ID, CONFIG_SN_WEARABLE_ID, event_seq} as
 * manufacturer data every SN_BEACON_INTERVAL_MS. Every anchor in range hears
 * each packet with its passive scan and reports RSSI sightings, so the root
 * locates the wearable without any connection.
 *
 * The advertising is connectable (ADV_IND) only so that an anchor can connect
 * on demand for a voice stream; a passive scan reads ADV_IND the same as a
 * non-connectable packet. While connected the beacon keeps advertising,
 * non-connectable (one connection slot), so location keeps working during a
 * call.
 *
 * event_seq says "something happened": sn_beacon_event() bumps it (fall,
 * SOS button) and advertises fast for SN_BEACON_BURST_MS so every anchor in
 * range catches several copies; the root de-duplicates on the seq. It is
 * persisted (settings) so it never goes backwards across a reboot.
 *
 * sn_adv_t still names the field conn_cnt; it becomes event_seq when this is
 * implemented. */
#include <stdbool.h>
#include <stdint.h>

#define SN_BEACON_INTERVAL_MS 200
#define SN_BEACON_BURST_MS    2000
#define SN_BEACON_BURST_INT_MS 30

/* Call after bt_enable() and settings_load(). Returns 0 or a negative errno
 * from bt_le_adv_start(). */
int sn_beacon_start(void);
int sn_beacon_stop(void);

/* Bumps event_seq, saves it and starts a fast burst. Safe from any thread
 * (the flash write and advertising update run in the system work queue).
 * Returns the new event_seq. */
uint16_t sn_beacon_event(void);

uint16_t sn_beacon_event_seq(void);

/* True while an anchor is connected (voice); the beacon still advertises. */
bool sn_beacon_connected(void);
