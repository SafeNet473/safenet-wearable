/* SafeNet wearable: fall detection (LSM6DSO + LPS33), the AT42QT1010 touch
 * sensor, and a voice call over CIS.
 *
 * A classifier FALL is a silent candidate; if its checks pass it starts the
 * alarm (SN_GRACE_FALL_MS), if not nothing happens. A missing IMU leaves fall
 * detection off and the rest running.
 *
 * Buttons (boards/<board>.overlay aliases sn-red, sn-green; to GND, pull-up):
 * a press after SN_BUTTON_DEBOUNCE_MS of steady low is the same as the keys.
 * Holding green SN_CALIBRATE_HOLD_MS with no alarm running calibrates "arm
 * hanging" for the fall checks (as the c key): wear it, let the arm hang still.
 * Three quick green taps (each let go within SN_TAP_MAX_MS, gaps under
 * SN_TAP_GAP_MS) with no alarm running recalibrate the touch (wear) sensor
 * (as the w key): tap, put the wearable down off the wrist, and 2 s later its
 * power is cycled so it learns "not worn" from what it senses then.
 * Console keys stand in for the buttons:
 *   r  red: SOS, call after SN_GRACE_SOS_MS
 *   g  green: cancel during the grace period
 *   s  status: alarm, call, RSSI of the anchor, TX power
 *   i  scan i2c1 (also once, 3 s after boot): expect 0x5c LPS33, 0x6a LSM6DSO
 *   v  flip P0.13 (the VCC switch) between low and high, to measure VCC
 *   m  read the IMU's key registers
 *   w  recalibrate the touch (wear) sensor: power-cycle it 2 s from now
 * Test keys:
 *   + / -  step this end's TX power (beacon and link) up or down
 *   =      back to the configured normal/alarm power
 *   x      drop the link as a radio loss would
 *   ] / [  speaker 1 dB louder / quieter (from SN_SPEAKER_ATTEN_DB, until
 *          reboot), then plays the fall prompt to listen
 *   h      speaker low-cut filter (SN_SPEAKER_HPF_HZ) off / on, to compare
 * Audio: INMP441 mic and MAX98357A amp as in LE_Audio's HARDWARE.md. */
#include <math.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/console/console.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>

#include "sn_crash.h"
#include "sn_prov.h"
#include "safenet_proto.h"
#include "sn_alarm.h"
#include "sn_beacon.h"
#include "sn_call.h"
#include "sn_txpower.h"
#include "sn_touch.h"
#include "sn_battery.h"
#include "sn_batt_led.h"
#include "sn_clips.h"
#include "sn_remind.h"
#include "fall_task.h"
#include "fall_task.h"
#include "event_log.h"
#include "i2s_mic.h"
#include "i2s_speaker.h"

LOG_MODULE_REGISTER(wearable, LOG_LEVEL_INF);

/* The audio path (I2S, its clocks, the HF clock and the amp) is on only while
 * someone uses it: a prompt (sn_clips) or a live call (sn_call). Counted, so a
 * prompt during a call doesn't cut the call. Off, the board saves about 2.2 mA
 * for the amp alone (2026-11-12, VBAT 4.2 V). */
#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), amp_sd_gpios)
static const struct gpio_dt_spec amp_sd = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), amp_sd_gpios);
#endif
static K_MUTEX_DEFINE(audio_lock);
static unsigned int audio_users;

static void amp_set(bool on)
{
#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), amp_sd_gpios)
	(void)gpio_pin_set_dt(&amp_sd, on);
#else
	ARG_UNUSED(on);
#endif
}

static int audio_start(uint32_t rate)
{
	int err = 0;

	ARG_UNUSED(rate);
	k_mutex_lock(&audio_lock, K_FOREVER);
	if (audio_users == 0) {
		err = duplex_audio_resume();
		if (!err) {
			amp_set(true); /* after the clocks: the MAX98357A wants BCLK first */
		}
	}
	if (!err) {
		audio_users++;
	}
	k_mutex_unlock(&audio_lock);
	if (err) {
		LOG_ERR("audio start: %d", err);
	}
	return err;
}

static void audio_stop(void)
{
	k_mutex_lock(&audio_lock, K_FOREVER);
	if (audio_users > 0 && --audio_users == 0) {
		amp_set(false); /* before the clocks stop */
		duplex_audio_suspend();
	}
	k_mutex_unlock(&audio_lock);
}

/* Speaker attenuation, dB: CONFIG_SN_SPEAKER_ATTEN_DB, changed live by the
 * ] / [ keys to find the loudest level that doesn't buzz. */
static atomic_t speaker_atten_db = ATOMIC_INIT(CONFIG_SN_SPEAKER_ATTEN_DB);
static atomic_t speaker_gain = ATOMIC_INIT(0);

/* Q15 gain for an attenuation, from 10^(-dB/20) in 1 dB steps. */
static int32_t speaker_gain_q15(int atten_db)
{
	int32_t g = 32768;

	for (int i = 0; i < atten_db; i++) {
		g = g * 29205 / 32768; /* -1 dB */
	}
	return g;
}

static void speaker_step(int delta_db)
{
	int db = CLAMP((int)atomic_get(&speaker_atten_db) + delta_db, 0, 40);

	atomic_set(&speaker_atten_db, db);
	atomic_set(&speaker_gain, speaker_gain_q15(db));
	LOG_WRN("speaker attenuation %d dB (configured %d)", db, CONFIG_SN_SPEAKER_ATTEN_DB);
}

/* Low-cut (2nd-order Butterworth high-pass, RBJ biquad) at SN_SPEAKER_HPF_HZ.
 * The speaker is rated from 600 Hz; bass below that only makes it buzz, so
 * cutting it leaves room to play louder (2026-11-23: buzz from 4-5 dB
 * attenuation without the filter). audio_play runs on one thread only. */
#define SPEAKER_RATE_HZ 16000
static atomic_t speaker_hpf_on = ATOMIC_INIT(CONFIG_SN_SPEAKER_HPF_HZ > 0);

static float speaker_hpf(float x)
{
	static bool init;
	static float b0, b1, b2, a1, a2, x1, x2, y1, y2;

	if (!init) {
		float w0 = 2.0f * 3.14159265f * MAX(CONFIG_SN_SPEAKER_HPF_HZ, 1) / SPEAKER_RATE_HZ;
		float c = cosf(w0), alpha = sinf(w0) / (2.0f * 0.70710678f), a0 = 1.0f + alpha;

		b0 = (1.0f + c) / 2.0f / a0;
		b1 = -(1.0f + c) / a0;
		b2 = b0;
		a1 = -2.0f * c / a0;
		a2 = (1.0f - alpha) / a0;
		init = true;
	}
	float y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;

	x2 = x1;
	x1 = x;
	y2 = y1;
	y1 = y;
	return y;
}

static void audio_play(const int16_t *pcm, size_t n)
{
	int16_t out[160];
	int32_t gain = atomic_get(&speaker_gain);
	bool hpf = CONFIG_SN_SPEAKER_HPF_HZ > 0 && atomic_get(&speaker_hpf_on);

	if (!gain) {
		gain = speaker_gain_q15(atomic_get(&speaker_atten_db));
		atomic_set(&speaker_gain, gain);
	}
	n = MIN(n, ARRAY_SIZE(out));
	for (size_t i = 0; i < n; i++) {
		float x = pcm[i];

		if (hpf) {
			x = speaker_hpf(x);
		}
		float y = x * (float)gain / 32768.0f;

		out[i] = (int16_t)CLAMP(y, -32768.0f, 32767.0f);
	}
	i2s_speaker_frame(out);
}

static size_t audio_capture(int16_t *pcm, size_t n)
{
	i2s_mic_frame(pcm);
	return n;
}

/* ---- Sensor power -------------------------------------------------------- */

#if defined(CONFIG_BOARD_PROMICRO_NRF52840)
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>

/* Pro Micro: the VCC pin goes through a switch controlled by P0.13. On the bench
 * wearable it is on while P0.13 is HIGH (CONFIG_SN_VCC_ON_HIGH); touch_test's
 * note says low for a nice!nano. With it low or floating, VCC measured 0.9-2.2 V
 * (leakage through the sensors from driven pins), too low for the I2C lines to
 * read high at the nRF's 3.3 V, so the sensors seemed to vanish (2026-11-06).
 * The IMU, barometer, touch sensor and mic all run from VCC. Before any sensor
 * starts. */
static int vcc_level; /* P0.13 as driven */

static void vcc_set(int level)
{
	vcc_level = level;
	gpio_pin_configure(DEVICE_DT_GET(DT_NODELABEL(gpio0)), 13,
			   level ? GPIO_OUTPUT_HIGH : GPIO_OUTPUT_LOW);
}

static int vcc_on(void)
{
	const struct device *gpio0 = DEVICE_DT_GET(DT_NODELABEL(gpio0));

	if (!device_is_ready(gpio0)) {
		return -ENODEV;
	}
	vcc_set(IS_ENABLED(CONFIG_SN_VCC_ON_HIGH));
	k_busy_wait(20000); /* let the sensors power up */
	return 0;
}
/* After the GPIO driver, before I2C and the sensors. */
#define VCC_ON_PRIORITY 45
BUILD_ASSERT(VCC_ON_PRIORITY > CONFIG_GPIO_INIT_PRIORITY &&
	     VCC_ON_PRIORITY < CONFIG_I2C_INIT_PRIORITY &&
	     VCC_ON_PRIORITY < CONFIG_SENSOR_INIT_PRIORITY);
SYS_INIT(vcc_on, POST_KERNEL, VCC_ON_PRIORITY);
#endif

#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), sense_pwr_gpios)
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>

/* SafeNet PCB: VCC (IMU, barometer, mic) is always on, but the touch IC runs
 * from SENSE_PWR, and the MAX98357A stays in shutdown until SD_MODE is driven
 * high (left channel). Both on from boot, before the touch sensor starts. The
 * amp idles at a few mA with no I2S clocks; gating it with audio is for later. */
static int board_outputs_on(void)
{
	const struct gpio_dt_spec sense = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), sense_pwr_gpios);
	int err = gpio_pin_configure_dt(&sense, GPIO_OUTPUT_ACTIVE);

#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), amp_sd_gpios)
	const struct gpio_dt_spec amp = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), amp_sd_gpios);

	/* Off until audio_start(): it draws about 2.2 mA while enabled. */
	err = err ? err : gpio_pin_configure_dt(&amp, GPIO_OUTPUT_INACTIVE);
#endif
	return err;
}
/* After the GPIO driver (CONFIG_GPIO_INIT_PRIORITY). */
SYS_INIT(board_outputs_on, POST_KERNEL, 45);
#endif

/* ---- Fall detection ---------------------------------------------------- */

static void on_fall(float score, float threshold)
{
	LOG_WRN("FALL confirmed (score %.2f >= %.2f)", (double)score, (double)threshold);
	sn_alarm_fall_confirmed();
}

static void on_imu_fall(float score, float threshold)
{
	LOG_INF("fall candidate (score %.2f), checking", (double)score);
	sn_alarm_fall_candidate();
}

static void on_rejected(void)
{
	LOG_INF("fall candidate rejected");
	sn_alarm_fall_rejected();
}

/* The LSM6DSO driver is deferred (fall_sensors.overlay): wait until the chip
 * answers, then start it, as in wearable/src/main.c. */
#define LSM6DSO_WHO_AM_I 0x0F
#define LSM6DSO_ID       0x6C

static int imu_init(void)
{
	const struct device *imu = DEVICE_DT_GET_ONE(st_lsm6dso);
	const struct i2c_dt_spec bus = I2C_DT_SPEC_GET(DT_INST(0, st_lsm6dso));
	uint8_t id = 0;

	/* A sensor left mid-transfer (a reset, a power dip) can hold SDA low until
	 * it sees clocks: on 2026-11-06 the IMU failed this check at every boot,
	 * then answered a bus scan seconds later. Clock the bus free first, and
	 * again halfway. */
	for (int i = 1; i <= 30; i++) {
		if (i == 1 || i == 15) {
			int rerr = i2c_recover_bus(bus.bus);

			if (rerr && rerr != -ENOSYS) {
				LOG_WRN("i2c bus recovery: %d", rerr);
			}
		}
		if (i2c_reg_read_byte_dt(&bus, LSM6DSO_WHO_AM_I, &id) == 0 && id == LSM6DSO_ID) {
			int err = device_init(imu);

			LOG_INF("IMU answered on try %d, driver init %d", i, err);
			return err == -EALREADY ? 0 : err; /* started on an earlier retry */
		}
		k_sleep(K_MSEC(100));
	}
	LOG_ERR("IMU not answering after 3 s (last WHO_AM_I 0x%02x)", id);
	return -ENODEV;
}

/* Every address on the fall sensors' bus that acknowledges a 1-byte read. */
static void i2c_scan(void)
{
	const struct device *bus = DEVICE_DT_GET(DT_BUS(DT_INST(0, st_lsm6dso)));
	char found[96] = "";
	size_t len = 0;
	int n = 0;

	if (!device_is_ready(bus)) {
		LOG_ERR("i2c scan: bus not ready");
		return;
	}
	for (uint8_t a = 0x08; a <= 0x77; a++) {
		uint8_t b;

		if (i2c_read(bus, &b, 1, a) == 0) {
			n++;
			len += snprintk(found + len, sizeof(found) - len, " 0x%02x", a);
		}
	}
	LOG_WRN("i2c scan: %d device(s):%s (expect 0x5c barometer, 0x6a IMU)", n,
		n ? found : " none");
}

/* Console 'k': fall sensors' bus 100 <-> 400 kHz, for comparing. It only
 * rewrites TWIM FREQUENCY; if that lands mid-transfer, that one transfer may
 * fail and imu_fifo.c retries it. */
static unsigned int i2c_khz = DT_PROP(DT_BUS(DT_INST(0, st_lsm6dso)), clock_frequency) / 1000;

static void i2c_speed_toggle(void)
{
	const struct device *bus = DEVICE_DT_GET(DT_BUS(DT_INST(0, st_lsm6dso)));
	unsigned int khz = i2c_khz == 400 ? 100 : 400;
	int err = i2c_configure(bus, I2C_MODE_CONTROLLER |
				I2C_SPEED_SET(khz == 400 ? I2C_SPEED_FAST : I2C_SPEED_STANDARD));

	if (!err) {
		i2c_khz = khz;
	}
	LOG_WRN("i2c1 now %u kHz (%d)", i2c_khz, err);
}


static void scan_handler(struct k_work *w)
{
	i2c_scan();
}
static K_WORK_DELAYABLE_DEFINE(scan_work, scan_handler);

/* The IMU missed the boot check: keep trying in the background, so a slow or
 * flaky start doesn't leave fall detection off until the next reboot. */
#define IMU_RETRY_S 5

static const struct fall_task_cbs fall_cbs = {
	.fall = on_fall,
	.imu_fall = on_imu_fall,
	.rejected = on_rejected,
};

static void imu_retry_handler(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(imu_retry_work, imu_retry_handler);

static void imu_retry_handler(struct k_work *w)
{
	int err = imu_init();

	if (!err) {
		err = fall_task_start(&fall_cbs);
	}
	if (err) {
		k_work_reschedule(&imu_retry_work, K_SECONDS(IMU_RETRY_S));
		return;
	}
	LOG_WRN("fall detection on (IMU answered after boot)");
}

/* ---- Red and green buttons ---------------------------------------------- */

#define SN_BUTTON_DEBOUNCE_MS 30
#define SN_CALIBRATE_HOLD_MS  5000
#define SN_TAP_MAX_MS         600  /* a tap is let go within this */
#define SN_TAP_GAP_MS         500  /* taps closer than this are one sequence */
#define SN_TAP_AFTER_ALARM_MS 3000 /* no counting this long after a press in an alarm */

static void touch_recalibrate(void);

/* Arm-hanging calibration (fall_task.h), spoken: the wearer can't see a log. */
static void calibrate_hang(void)
{
	int16_t mg[3];
	int err;

	if (sn_alarm_state() != SN_ALARM_IDLE) {
		return;
	}
	err = fall_task_calibrate_hang(mg);
	if (err == -EAGAIN || err == -ERANGE) {
		LOG_WRN("calibration: not held still (%d)", err);
		(void)sn_clips_play(SN_CLIP_CALIB_FAILED);
		return;
	}
	LOG_WRN("calibration: arm hanging = [%d %d %d] mg%s", mg[0], mg[1], mg[2],
		err ? " (not saved)" : ", saved");
	(void)sn_clips_play(SN_CLIP_CALIBRATED);
}

#if DT_NODE_EXISTS(DT_ALIAS(sn_red)) && DT_NODE_EXISTS(DT_ALIAS(sn_green))
struct sn_button {
	struct gpio_dt_spec pin;
	struct gpio_callback cb;
	struct k_work_delayable debounce;
	struct k_work_delayable hold;
	bool down; /* the last debounced state */
	const char *name;
	void (*pressed)(void);
	void (*held)(void); /* still down hold_ms after the press; NULL = none */
	uint32_t hold_ms;
	void (*released)(uint32_t down_ms); /* let go after down_ms; NULL = none */
	uint32_t down_at;
};

static void button_held(struct k_work *w)
{
	struct sn_button *b = CONTAINER_OF(k_work_delayable_from_work(w), struct sn_button, hold);

	if (b->down && gpio_pin_get_dt(&b->pin) == 1) {
		LOG_WRN("%s button held %u ms", b->name, b->hold_ms);
		b->held();
	}
}

static void button_debounced(struct k_work *w)
{
	struct sn_button *b = CONTAINER_OF(k_work_delayable_from_work(w), struct sn_button,
					   debounce);
	bool down = gpio_pin_get_dt(&b->pin) == 1;

	if (down == b->down) {
		return;
	}
	b->down = down;
	if (down) {
		LOG_WRN("%s button", b->name);
		b->down_at = k_uptime_get_32();
		b->pressed();
		if (b->held) {
			k_work_reschedule(&b->hold, K_MSEC(b->hold_ms));
		}
	} else {
		k_work_cancel_delayable(&b->hold);
		if (b->released) {
			b->released(k_uptime_get_32() - b->down_at);
		}
	}
}

/* Green: cancels at once in an alarm (never waits for more taps). With no
 * alarm, quick taps are counted on release; SN_TAP_GAP_MS after the last one
 * the count picks a command. Exactly 3 = recalibrate the wear sensor. A long
 * press or a hold breaks the sequence, so a hold can't also count as taps. */
static uint8_t green_taps;
static uint32_t green_alarm_at; /* last green press during an alarm */
static bool green_alarm_seen;

static void green_taps_done(struct k_work *w)
{
	uint8_t n = green_taps;

	green_taps = 0;
	if (n > 1) {
		LOG_WRN("green tapped %u times", n);
	}
	if (n == 3) {
		touch_recalibrate();
	}
}
static K_WORK_DELAYABLE_DEFINE(green_taps_work, green_taps_done);

static void green_pressed(void)
{
	if (sn_alarm_state() != SN_ALARM_IDLE) {
		green_alarm_at = k_uptime_get_32();
		green_alarm_seen = true;
		green_taps = 0;
		k_work_cancel_delayable(&green_taps_work);
	} else {
		/* a tap is only counted at release: hold the sequence open until then */
		k_work_cancel_delayable(&green_taps_work);
		/* A repeating reminder: green confirms it (taps still count). */
		(void)sn_remind_confirm();
	}
	sn_alarm_green_pressed();
}

static void green_released(uint32_t down_ms)
{
	bool after_alarm = green_alarm_seen &&
			   k_uptime_get_32() - green_alarm_at < SN_TAP_AFTER_ALARM_MS;

	if (after_alarm || down_ms > SN_TAP_MAX_MS || sn_alarm_state() != SN_ALARM_IDLE) {
		green_taps = 0; /* cancel presses, long presses and holds aren't taps */
		k_work_cancel_delayable(&green_taps_work);
		return;
	}
	green_taps++;
	k_work_reschedule(&green_taps_work, K_MSEC(SN_TAP_GAP_MS));
}

static void button_edge(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct sn_button *b = CONTAINER_OF(cb, struct sn_button, cb);

	k_work_reschedule(&b->debounce, K_MSEC(SN_BUTTON_DEBOUNCE_MS));
}

static struct sn_button buttons[] = {
	{.pin = GPIO_DT_SPEC_GET(DT_ALIAS(sn_red), gpios), .name = "RED",
	 .pressed = sn_alarm_red_pressed},
	{.pin = GPIO_DT_SPEC_GET(DT_ALIAS(sn_green), gpios), .name = "GREEN",
	 .pressed = green_pressed, .held = calibrate_hang,
	 .hold_ms = SN_CALIBRATE_HOLD_MS, .released = green_released},
};

static void buttons_init(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(buttons); i++) {
		struct sn_button *b = &buttons[i];
		int err = gpio_is_ready_dt(&b->pin) ? 0 : -ENODEV;

		k_work_init_delayable(&b->debounce, button_debounced);
		k_work_init_delayable(&b->hold, button_held);
		if (!err) {
			err = gpio_pin_configure_dt(&b->pin, GPIO_INPUT);
		}
		if (!err) {
			err = gpio_pin_interrupt_configure_dt(&b->pin, GPIO_INT_EDGE_BOTH);
		}
		if (!err) {
			gpio_init_callback(&b->cb, button_edge, BIT(b->pin.pin));
			err = gpio_add_callback_dt(&b->pin, &b->cb);
		}
		/* Held at boot: not a press until it's let go and pressed again. */
		b->down = !err && gpio_pin_get_dt(&b->pin) == 1;
		if (err) {
			LOG_ERR("%s button: %d", b->name, err);
		}
	}
	LOG_INF("buttons: red P%d.%02d, green P%d.%02d (to GND)",
		buttons[0].pin.port == DEVICE_DT_GET(DT_NODELABEL(gpio1)), buttons[0].pin.pin,
		buttons[1].pin.port == DEVICE_DT_GET(DT_NODELABEL(gpio1)), buttons[1].pin.pin);
}
#else
static void buttons_init(void)
{
}
#endif

/* ---- Touch -------------------------------------------------------------- */

static struct sn_touch touch;

/* Off the skin for CONFIG_SN_NOT_WORN_PROMPT_S: "please put on your wearable".
 * Not over an alarm: tried again a little later instead. */
static void not_worn_handler(struct k_work *w)
{
	if (sn_alarm_state() != SN_ALARM_IDLE || sn_clips_playing()) {
		k_work_reschedule(k_work_delayable_from_work(w), K_SECONDS(10));
		return;
	}
	LOG_WRN("not worn for %d s: prompting", CONFIG_SN_NOT_WORN_PROMPT_S);
	(void)sn_clips_play(SN_CLIP_NOT_WORN);
	if (CONFIG_SN_NOT_WORN_REPEAT_S > 0) {
		k_work_reschedule(k_work_delayable_from_work(w),
				  K_SECONDS(CONFIG_SN_NOT_WORN_REPEAT_S));
	}
}
static K_WORK_DELAYABLE_DEFINE(not_worn_work, not_worn_handler);

static void worn_changed(bool worn)
{
	sn_beacon_set_worn(worn);
	if (worn) {
		k_work_cancel_delayable(&not_worn_work);
		if (sn_alarm_state() == SN_ALARM_IDLE) {
			sn_clips_stop(); /* put back on mid-prompt */
		}
	} else if (CONFIG_SN_NOT_WORN_PROMPT_S > 0) {
		k_work_reschedule(&not_worn_work, K_SECONDS(CONFIG_SN_NOT_WORN_PROMPT_S));
	}
}

/* Worn = touch, with the IMU as a backup (CONFIG_SN_WEAR_STILL_S): touch makes
 * it worn at once, but it goes not worn only when touch says so AND the IMU
 * has been still that long. On a still table the touch IC is then
 * power-cycled once, quietly, to relearn "not worn". All on the system work
 * queue (touch events, the 1 s tick, the recalibration). */
static bool touch_on;   /* the touch IC's output */
static bool worn_state; /* what the beacon and the prompt use */
static bool wear_recal_done; /* quiet recalibration done in this still period */
static void touch_recal_quiet(void);

static uint32_t still_ms(void)
{
	uint32_t m = fall_task_last_motion_ms();

	return m ? k_uptime_get_32() - m : k_uptime_get_32();
}

static const float ev_none[3];

static void wear_log(enum ev_kind kind, float score, float thr, uint16_t std)
{
	event_log_add(kind, score, thr, ev_none, std, EV_NO_DROP, EV_NO_DROP, 0);
}

static void wear_set(bool worn, const char *why)
{
	if (worn == worn_state) {
		return;
	}
	worn_state = worn;
	LOG_WRN("wear: %s (%s)", worn ? "worn" : "NOT worn", why);
	wear_log(worn ? EV_WORN : EV_NOT_WORN, 0, 0, (uint16_t)MIN(still_ms() / 1000, 65000));
	worn_changed(worn);
}

/* Every 5 min: how still it got, as EV_MOTION. */
static void motion_log(struct k_work *w)
{
	uint16_t stillest, max;
	uint8_t pct;

	fall_task_motion_take(&stillest, &max, &pct);
	event_log_add(EV_MOTION, touch_on, worn_state, ev_none, stillest, (int16_t)MIN(max, 32000),
		      pct, 0);
	k_work_reschedule(k_work_delayable_from_work(w), K_MINUTES(5));
}
static K_WORK_DELAYABLE_DEFINE(motion_log_work, motion_log);

static void wear_update(void)
{
	if (touch_on) {
		wear_recal_done = false;
		wear_set(true, "touch");
		return;
	}
	if (CONFIG_SN_WEAR_STILL_S == 0) {
		wear_set(false, "touch");
		return;
	}
	uint32_t still = still_ms();

	if (still < CONFIG_SN_WEAR_STILL_S * 1000U) {
		wear_recal_done = false;
		return; /* touch off but still moving: keep what we had */
	}
	wear_set(false, "no touch, IMU still");
	if (!wear_recal_done) {
		wear_recal_done = true;
		touch_recal_quiet();
	}
}

static void wear_tick(struct k_work *w)
{
	wear_update();
	k_work_reschedule(k_work_delayable_from_work(w), K_SECONDS(1));
}
static K_WORK_DELAYABLE_DEFINE(wear_tick_work, wear_tick);

static void on_touch(struct sn_touch *t, const struct sn_touch_evt *evt, void *user)
{
	static const char *const names[] = {"PRESS", "HOLD", "RELEASE"};
	static uint32_t window_ms, in_window, suppressed;
	uint32_t now = k_uptime_get_32();

	if (evt->type != SN_TOUCH_HOLD) {
		static uint32_t off_at, ev_window_ms, ev_in_window;

		touch_on = evt->type == SN_TOUCH_PRESS;
		/* Into the event log, at most 6 a minute so chatter can't flush it. */
		if (now - ev_window_ms >= 60000) {
			ev_window_ms = now;
			ev_in_window = 0;
		}
		if (++ev_in_window <= 6) {
			wear_log(touch_on ? EV_TOUCH_ON : EV_TOUCH_OFF,
				 touch_on ? (now - off_at) / 1000.0f : evt->held_ms / 1000.0f, 0,
				 EV_NO_STD);
		}
		if (!touch_on) {
			off_at = now;
		}
		wear_update();
	}
	/* A floating or faulty sensor can toggle dozens of times a second: log at
	 * most 10 events per second so it can't swamp the console. */
	if (now - window_ms >= 1000) {
		if (suppressed) {
			LOG_WRN("touch: %u events not logged in the last second (sensor "
				"chattering? check its power)", suppressed);
		}
		window_ms = now;
		in_window = suppressed = 0;
	}
	if (++in_window > 10) {
		suppressed++;
		return;
	}
	LOG_INF("touch %s held=%u ms%s", names[evt->type], evt->held_ms,
		evt->recal ? " (recalibration)" : "");
}

/* Wear-sensor recalibration. The AT42QT1011 learns its "not touched" level at
 * power-up, so cutting SENSE_PWR and turning it back on makes it relearn from
 * whatever it senses then: do it off the wrist. Steps, on the system work
 * queue: wait 2 s (hands off), power off for 200 ms (its supply cap drains;
 * OUT has a pull-down, so nothing back-powers it), power on, wait 500 ms for
 * its calibration, then read the level and say "calibrated". */
#if DT_NODE_HAS_PROP(DT_PATH(zephyr_user), sense_pwr_gpios)
#define TOUCH_RECAL_WAIT_MS 2000
#define TOUCH_RECAL_OFF_MS  200
#define TOUCH_RECAL_CAL_MS  500

static int touch_recal_step;
static bool touch_recal_silent; /* the wear check's own: no clip, no worn override */

static void touch_recal_handler(struct k_work *w)
{
	const struct gpio_dt_spec sense = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), sense_pwr_gpios);
	struct k_work_delayable *dw = k_work_delayable_from_work(w);

	switch (touch_recal_step++) {
	case 0:
		(void)sn_touch_enable(&touch, false);
		(void)gpio_pin_set_dt(&sense, 0);
		k_work_reschedule(dw, K_MSEC(TOUCH_RECAL_OFF_MS));
		break;
	case 1:
		(void)gpio_pin_set_dt(&sense, 1);
		k_work_reschedule(dw, K_MSEC(TOUCH_RECAL_CAL_MS));
		break;
	default: {
		int err = sn_touch_enable(&touch, true);
		bool worn = sn_touch_is_touched(&touch);

		touch_recal_step = 0;
		LOG_WRN("touch recalibrated (%d%s): %s", err, touch_recal_silent ? ", quiet" : "",
			worn ? "touched" : "not touched");
		touch_on = worn;
		wear_log(EV_WEAR_RECAL, touch_recal_silent, worn, EV_NO_STD);
		if (touch_recal_silent) {
			touch_recal_silent = false;
			wear_update();
			break;
		}
		/* Asked for (3 taps / w): it is off the wrist, believe the sensor now. */
		wear_set(worn, "recalibrated");
		if (sn_alarm_state() == SN_ALARM_IDLE) {
			(void)sn_clips_play(err ? SN_CLIP_CALIB_FAILED : SN_CLIP_CALIBRATED);
		}
		break;
	}
	}
}
static K_WORK_DELAYABLE_DEFINE(touch_recal_work, touch_recal_handler);

static void touch_recalibrate(void)
{
	if (touch_recal_step != 0) {
		return; /* already running */
	}
	LOG_WRN("touch recalibration in %d s: take it off the wrist", TOUCH_RECAL_WAIT_MS / 1000);
	touch_recal_silent = false;
	k_work_reschedule(&touch_recal_work, K_MSEC(TOUCH_RECAL_WAIT_MS));
}

static void touch_recal_quiet(void)
{
	if (touch_recal_step != 0) {
		return;
	}
	LOG_INF("wear: still and not touched, relearning \"not worn\"");
	touch_recal_silent = true;
	k_work_reschedule(&touch_recal_work, K_NO_WAIT);
}
#else
static void touch_recalibrate(void)
{
	LOG_WRN("touch recalibration: no SENSE_PWR on this board");
}

static void touch_recal_quiet(void)
{
}
#endif

/* ---- USB only while VBUS is present -------------------------------------- */

#if defined(CONFIG_USB_DEVICE_STACK_NEXT) && !defined(CONFIG_CDC_ACM_SERIAL_ENABLE_AT_BOOT)
#include <zephyr/usb/usbd.h>
#include <hal/nrf_power.h>

/* The CDC ACM console's USB device, enabled only while VBUS is present. Enabled
 * without a cable, USBD kept the HF crystal running: the floor was 1.62 mA
 * instead of 0.50 mA on VBAT (wearable #1, 2026-11-12). The device context is
 * created by Zephyr's cdc_acm_serial helper; it is the only one. */
static struct usbd_context *usb_ctx;

static void usb_msg(struct usbd_context *const ctx, const struct usbd_msg *msg)
{
	int err = 0;

	if (msg->type == USBD_MSG_VBUS_READY) {
		err = usbd_enable(ctx);
		err = err == -EALREADY ? 0 : err;
	} else if (msg->type == USBD_MSG_VBUS_REMOVED) {
		err = usbd_disable(ctx);
		err = err == -EALREADY ? 0 : err;
	}
	if (err) {
		LOG_ERR("USB %s: %d", msg->type == USBD_MSG_VBUS_READY ? "enable" : "disable", err);
	}
}

static void usb_follow_vbus(void)
{
	STRUCT_SECTION_FOREACH(usbd_context, ctx) {
		usb_ctx = ctx;
	}
	if (!usb_ctx || usbd_msg_register_cb(usb_ctx, usb_msg)) {
		LOG_ERR("USB: no device context");
		return;
	}
	/* A cable present at boot: VBUS_READY may have come before the callback. */
	if (nrf_power_usbregstatus_vbusdet_get(NRF_POWER)) {
		int err = usbd_enable(usb_ctx);

		if (err && err != -EALREADY) {
			LOG_ERR("USB enable: %d", err);
		}
	}
}
#else
static void usb_follow_vbus(void)
{
}
#endif

static const struct sn_call_io io = {
	.start = audio_start,
	.stop = audio_stop,
	.play = audio_play,
	.capture = audio_capture,
};

/* Test keys count only when they come alone. A host that opens the port with
 * echo on (the Linux default after each plug-in) sends our own log back, and its
 * letters then ran a test fall and overwrote the arm-hanging calibration
 * (2026-12-21). A reader thread feeds the queue, so the gap can be timed. */
#define KEY_ALONE_MS 60
K_MSGQ_DEFINE(key_q, sizeof(char), 64, 1);

static void key_reader(void *a, void *b, void *c)
{
	while (1) {
		char ch = console_getchar();

		(void)k_msgq_put(&key_q, &ch, K_FOREVER);
	}
}
K_THREAD_DEFINE(key_rx, 1024, key_reader, NULL, NULL, NULL, 10, 0, K_TICKS_FOREVER);

static int lone_key(void)
{
	char c, next;

	while (1) {
		bool alone = true;

		k_msgq_get(&key_q, &c, K_FOREVER);
		if (sn_prov_console_char(c)) {
			continue; /* an "SN ..." provisioning line, not a test key */
		}
		while (k_msgq_get(&key_q, &next, K_MSEC(KEY_ALONE_MS)) == 0) {
			if (!sn_prov_console_char(next) && next != '\r' && next != '\n') {
				alone = false;
			}
		}
		if (alone) {
			return c;
		}
	}
}

int main(void)
{
	int err;
	uint32_t cause = 0;

	if (hwinfo_get_reset_cause(&cause) == 0) {
		hwinfo_clear_reset_cause();
	}
	usb_follow_vbus(); /* first: the console needs USB when a cable is in */
	settings_subsys_init();
	settings_load();
	sn_prov_load(); /* company, wearable ID and voice key, if the totem set them */
	event_log_init(cause);
	err = bt_enable(NULL);
	if (err) {
		LOG_ERR("bt_enable: %d", err);
		return 0;
	}
	sn_alarm_init();
	err = sn_call_init(&io, sn_alarm_call_state_cb());
	if (err) {
		LOG_ERR("voice link unavailable: %d", err);
	}
	sn_clips_init(&io);
	sn_beacon_start();
	err = sn_remind_init(); /* after the beacon: the scan shares the radio with it */
	if (err) {
		LOG_ERR("reminders: %d", err);
	}
	(void)sn_battery_init(); /* -ENODEV on the breadboard: no battery data */
	(void)sn_batt_led_init(); /* battery level on the LEDs; -ENODEV without them */
	buttons_init();

	const struct sn_touch_config tcfg = {.out = GPIO_DT_SPEC_GET(DT_ALIAS(touch0), gpios)};

	err = sn_touch_init(&touch, &tcfg, on_touch, NULL);
	if (!err) {
		err = sn_touch_enable(&touch, true);
	}
	if (err) {
		LOG_ERR("touch sensor: %d", err);
	} else {
		touch_on = sn_touch_is_touched(&touch);
		worn_state = touch_on;
		worn_changed(worn_state);
		k_work_reschedule(&wear_tick_work, K_SECONDS(1));
		k_work_reschedule(&motion_log_work, K_MINUTES(5));
	}

	/* After Bluetooth, so a missing IMU never stops the beacon or SOS. */
	err = imu_init();
	if (!err) {
		err = fall_task_start(&fall_cbs);
	}
	if (err) {
		static const float none[3];

		LOG_ERR("fall detection OFF (%d) for now: retrying every %d s; red still works",
			err, IMU_RETRY_S);
		event_log_add(EV_IMU_MISSING, 0, 0, none, EV_NO_STD, EV_NO_DROP, EV_NO_DROP, 0);
		k_work_reschedule(&imu_retry_work, K_SECONDS(IMU_RETRY_S));
	} else {
		LOG_INF("fall detection on");
	}
	LOG_INF("SafeNet wearable %d: r = red, g = green, s = status, i = i2c scan, "
		"f = test fall, n = not-worn prompt, c = calibrate arm hanging, "
		"w = recalibrate touch, "
		"k = i2c 100/400 kHz",
		sn_prov_device_id());
	{
		int16_t ref[3];
		bool cal;

		fall_task_hang_ref(ref, &cal);
		LOG_INF("arm hanging: [%d %d %d] mg, %s", ref[0], ref[1], ref[2],
			cal ? "calibrated" : "NOT calibrated: arm checks off until it is "
			"(hold green 5 s, arm hanging)");
	}
	k_work_schedule(&scan_work, K_SECONDS(3)); /* after the USB console is up */

	console_init();
	k_thread_start(key_rx);
	while (1) {
		int c = lone_key();
		struct sn_call_stats st;

		switch (c) {
		case 'r':
			LOG_WRN("RED pressed");
			sn_alarm_red_pressed();
			break;
		case 'g':
			LOG_WRN("GREEN pressed");
			sn_alarm_green_pressed();
			break;
		case 's': {
#if defined(CONFIG_SN_CRASH_RECORD)
			sn_crash_print();
#endif
			int8_t rssi, cdbm;
			struct sn_iso_quality q;
			int rerr;

			sn_call_stats(&st);
			rerr = sn_call_link_info(&rssi, &cdbm, &q);
			LOG_INF("alarm=%d call=%d event_seq=%u tx=%u txdrop=%u rx=%u plc=%u",
				sn_alarm_state(), sn_call_state(), sn_beacon_event_seq(),
				st.tx_frames, st.tx_dropped, st.rx_frames, st.rx_plc);
			LOG_INF("link: anchor rssi=%d dBm (%d), our tx %d dBm (want %d)", rssi, rerr,
				cdbm, sn_alarm_tx_dbm());
			LOG_INF("touch: %s, worn: %s, IMU still %u s (not worn after %d s)",
				sn_touch_is_touched(&touch) ? "touched" : "not touched",
				worn_state ? "yes" : "no", still_ms() / 1000, CONFIG_SN_WEAR_STILL_S);
			LOG_INF("audio: %s (users %u, suspended %u times)",
				audio_users ? "on" : "off", audio_users, duplex_audio_suspends());
			{
				sn_batt_t b;
				uint16_t mv;

				if (sn_battery_get(&b, &mv)) {
					LOG_INF("battery: %u mV, %u %%, %s", mv, b.pct,
						sn_battery_state_str(b.state));
				}
			}
			LOG_INF("cis: tx_unacked=%u flushed=%u last_sub=%u retx=%u crc=%u "
				"rx_unreceived=%u dup=%u", q.tx_unacked, q.tx_flushed, q.tx_last_sub,
				q.retransmitted, q.crc_error, q.rx_unreceived, q.duplicate);
			break;
		}
		case '+':
		case '-': {
			int8_t d = sn_txp_step(sn_alarm_tx_dbm(), c == '+' ? 1 : -1);

			LOG_WRN("TX power override %d dBm", d);
			sn_alarm_set_tx_override(d);
			break;
		}
		case '=':
			LOG_WRN("TX power back to configured levels");
			sn_alarm_set_tx_override(INT8_MIN);
			break;
		case 'i':
			i2c_scan();
			break;
		case 'k':
			i2c_speed_toggle();
			break;
		case 'm':
			fall_task_imu_dump();
			break;
#if defined(CONFIG_BOARD_PROMICRO_NRF52840)
		case 'v':
			vcc_set(!vcc_level);
			LOG_WRN("P0.13 (VCC switch) now %s: measure VCC", vcc_level ? "HIGH" : "LOW");
			break;
#endif
		case 'x':
			LOG_WRN("dropping the link (test)");
			sn_call_test_drop();
			break;
		case 'f':
			/* As if the fall checks confirmed one: prompt, grace, call. */
			LOG_WRN("test fall");
			sn_alarm_fall_confirmed();
			break;
		case 'w':
			touch_recalibrate();
			break;
		case 'c':
			calibrate_hang();
			break;
		case 'n':
			LOG_WRN("not-worn prompt (test): %d", sn_clips_play(SN_CLIP_NOT_WORN));
			break;
		case 'h':
			atomic_set(&speaker_hpf_on, !atomic_get(&speaker_hpf_on));
			LOG_WRN("speaker low-cut %d Hz: %s", CONFIG_SN_SPEAKER_HPF_HZ,
				CONFIG_SN_SPEAKER_HPF_HZ > 0 && atomic_get(&speaker_hpf_on) ? "on" : "off");
			if (sn_alarm_state() == SN_ALARM_IDLE) {
				(void)sn_clips_play(SN_CLIP_FALL_PROMPT);
			}
			break;
		case ']':
		case '[':
			speaker_step(c == ']' ? -1 : 1);
			if (sn_alarm_state() == SN_ALARM_IDLE) {
				(void)sn_clips_play(SN_CLIP_FALL_PROMPT);
			}
			break;
		default:
			break;
		}
	}
}
