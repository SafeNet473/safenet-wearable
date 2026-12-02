#pragma once
/* Battery level on the wearable PCB's red and green LEDs (led0 / led1).
 *
 *   USB in, charging      red + green on (yellow on a two-colour LED)
 *   USB in, full          green on
 *   USB in, charger fault red blinking fast
 *   USB in, not set up    red and green alternating, 0.5 s each (sn_prov: the
 *                         hub hasn't given it an ID yet; overrides charging)
 *   on battery, ok        green flash every CONFIG_SN_BATT_LED_BLINK_S
 *   on battery, low       red flash every CONFIG_SN_BATT_LED_BLINK_S
 *                         (low: at or below CONFIG_SN_BATT_LED_LOW_PCT)
 *
 * On battery the LED only flashes, because a steady LED draws a few mA, several
 * times the wearable's idle current. Set CONFIG_SN_BATT_LED_BLINK_S=0 to keep it
 * lit instead. Reads sn_battery_get(), so it follows its SN_BATT_PERIOD_S
 * updates. Boards without a battery monitor or LEDs build it as a no-op. */

/* Starts the LED updates. Call after sn_battery_init(). Returns 0, or -ENODEV
 * on a board without a battery monitor or LEDs. */
int sn_batt_led_init(void);
