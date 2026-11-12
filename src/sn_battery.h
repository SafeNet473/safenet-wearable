#pragma once
/* Wearable battery monitor: VBAT and charger state into the beacon.
 *
 * Needs the board's `vbatt` voltage divider (DT) and the BQ25185's STAT1/STAT2
 * as zephyr,user chg-stat-gpios (the safenet_wearable PCB). Boards without them
 * (the breadboard Pro Micro) build it as a no-op, and their beacon carries no
 * battery data.
 *
 * Every SN_BATT_PERIOD_S it reads VBAT (median of a few samples, smoothed) and
 * the charger state, and hands an sn_batt_t to sn_beacon_set_battery(). The
 * charger state comes from USB VBUS (nRF POWER) and the STAT pins:
 *   no VBUS          discharging
 *   VBUS, STAT H/L   charging
 *   VBUS, STAT H/H   full (charge complete)
 *   VBUS, STAT L/x   fault (TS hot/cold, OVP, safety timer...)
 *
 * The percentage is the Li-ion resting-voltage curve, so it reads high while
 * charging and low under load (speaker): capped at 99 % while charging, 100 %
 * only when the charger says full. */
#include <stdbool.h>
#include <stdint.h>

#include "safenet_proto.h"

#define SN_BATT_PERIOD_S 10

/* Starts the periodic reading. Call after sn_beacon_start(). Returns 0, or
 * -ENODEV on a board without a battery monitor. */
int sn_battery_init(void);

/* Latest reading; false before the first one or on a board without one. */
bool sn_battery_get(sn_batt_t *out, uint16_t *mv);

const char *sn_battery_state_str(uint8_t state);
