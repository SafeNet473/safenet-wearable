/* See sn_crash.h. Three ways down: a CPU fault, k_oops or failed assert (all end
 * in k_sys_fatal_error_handler), and asserts inside Nordic's SoftDevice
 * Controller and MPSL, whose file and line say far more than the oops after them. */
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>

#include "sn_crash.h"

LOG_MODULE_REGISTER(sn_crash, LOG_LEVEL_INF);

struct crash {
	uint32_t magic;
	uint32_t reason, uptime_ms;
	uint32_t pc, lr, xpsr, r0, r1, r2, r3, cfsr, hfsr, bfar;
	uint32_t line;     /* controller assert, else 0 */
	char file[24], thread[24];
	/* The stall that was on when it crashed, if any: see below. */
	uint32_t stall_ms, irqs;
	char running[4][10];     /* running thread, sampled 500 ms apart */
	uint32_t where[3][9];    /* sysworkq, MPSL Work, BT RX WQ */
	uint32_t crc;
};
#define MAGIC 0x53434e53

/* The last 512 bytes of RAM: above the image's and MCUboot's own data, and
 * neither clears it. */
#define REC ((volatile struct crash *)(DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + \
				       DT_REG_SIZE(DT_CHOSEN(zephyr_sram)) - 512))
BUILD_ASSERT(sizeof(struct crash) <= 512);

static struct crash live_stall; /* only its stall fields are used */

static struct crash last; /* the previous boot's, copied before anything can crash */
static char a_file[24];
static uint32_t a_line;

static uint32_t crc_of(const struct crash *c)
{
	return crc32_ieee((const uint8_t *)c, offsetof(struct crash, crc));
}

static void ctlr_assert(const char *file, uint32_t line)
{
	strncpy(a_file, file ? file : "?", sizeof(a_file) - 1);
	a_line = line;
	k_oops();
}

void bt_ctlr_assert_handle(char *file, uint32_t line)
{
	ctlr_assert(file, line);
}

void mpsl_assert_handle(char *file, uint32_t line)
{
	ctlr_assert(file, line);
}

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	struct crash c = {.magic = MAGIC, .reason = reason, .uptime_ms = k_uptime_get_32(),
			  .line = a_line, .cfsr = SCB->CFSR, .hfsr = SCB->HFSR, .bfar = SCB->BFAR};
	const char *name = k_thread_name_get(k_current_get());

	if (esf) {
		c.pc = esf->basic.pc;
		c.lr = esf->basic.lr;
		c.xpsr = esf->basic.xpsr;
		c.r0 = esf->basic.a1;
		c.r1 = esf->basic.a2;
		c.r2 = esf->basic.a3;
		c.r3 = esf->basic.a4;
	}
	c.stall_ms = live_stall.stall_ms;
	memcpy(c.running, live_stall.running, sizeof(c.running));
	memcpy(c.where, live_stall.where, sizeof(c.where));
	memcpy(c.file, a_file, sizeof(c.file));
	strncpy(c.thread, name ? name : "?", sizeof(c.thread) - 1);
	c.crc = crc_of(&c);
	memcpy((void *)REC, &c, sizeof(c));
	LOG_PANIC();
	sys_reboot(SYS_REBOOT_WARM);
	CODE_UNREACHABLE;
}

void sn_crash_print(void)
{
	if (last.magic != MAGIC) {
		LOG_INF("CRASH none recorded before this boot");
		return;
	}
	LOG_ERR("CRASH reason=%u uptime=%u ms thread=%s assert=%s:%u", last.reason, last.uptime_ms,
		last.thread, last.line ? last.file : "-", last.line);
	LOG_ERR("CRASH pc=%08x lr=%08x xpsr=%08x r0=%08x r1=%08x r2=%08x r3=%08x", last.pc, last.lr,
		last.xpsr, last.r0, last.r1, last.r2, last.r3);
	if (last.stall_ms) {
		LOG_ERR("CRASH stalled since %u ms, running: %s, %s, %s, %s", last.stall_ms,
			last.running[0], last.running[1], last.running[2], last.running[3]);
		for (int i = 0; i < 3; i++) {
			const uint32_t *a = last.where[i];

			LOG_ERR("CRASH at%d st=00 %x %x %x %x %x %x %x %x %x", i, a[0], a[1], a[2],
				a[3], a[4], a[5], a[6], a[7], a[8]);
		}
	}
	LOG_ERR("CRASH cfsr=%08x hfsr=%08x bfar=%08x", last.cfsr, last.hfsr, last.bfar);
}

static int crash_load(void)
{
	memcpy(&last, (const void *)REC, sizeof(last));
	if (last.magic != MAGIC || last.crc != crc_of(&last)) {
		memset(&last, 0, sizeof(last));
	}
	((struct crash *)REC)->magic = 0;
	return 0;
}
SYS_INIT(crash_load, PRE_KERNEL_1, 0);

/* ---- Stalls -------------------------------------------------------------
 * A timer pings the system work queue; if it hasn't run for STALL_MS, log where
 * it and the Bluetooth threads are: code addresses found on their stacks. */
#define PING_MS  50
#define STALL_MS 250
#define WORDS    14

extern char __text_region_start[], __text_region_end[];
static const char *const watched[] = {"sysworkq", "MPSL Work", "BT RX WQ", "BT_LW_WQ", "voice_enc"};
static const struct k_thread *thr[ARRAY_SIZE(watched)];
static volatile uint32_t pinged_ms;
static bool stalled;

static void ping_handler(struct k_work *w)
{
	pinged_ms = k_uptime_get_32();
}
static K_WORK_DEFINE(ping_work, ping_handler);

static void find(const struct k_thread *t, void *user)
{
	const char *n = k_thread_name_get((k_tid_t)t);

	for (size_t i = 0; i < ARRAY_SIZE(watched); i++) {
		if (n && strncmp(n, watched[i], 8) == 0) {
			thr[i] = t;
		}
	}
}

static void stall_timer(struct k_timer *tm)
{
	uint32_t now = k_uptime_get_32(), quiet = now - pinged_ms;

	(void)k_work_submit(&ping_work);
	if (quiet < STALL_MS) {
		if (stalled) {
			stalled = false;
			live_stall.stall_ms = 0;
			LOG_ERR("STALL over");
		}
		return;
	}
	if (stalled) {
		int k = quiet / 500;

		if (k < 4 && live_stall.running[k][0] == 0) {
			strncpy(live_stall.running[k], k_thread_name_get(_current), 9);
		}
		return;
	}
	stalled = true;
	memset(&live_stall, 0, sizeof(live_stall));
	live_stall.stall_ms = pinged_ms;
	strncpy(live_stall.running[0], k_thread_name_get(_current), 9);
	LOG_ERR("STALL work queue quiet %u ms, running: %s", quiet,
		k_thread_name_get(_current) ? k_thread_name_get(_current) : "?");
	for (size_t i = 0; i < ARRAY_SIZE(thr); i++) {
		uint32_t a[WORDS] = {0};
		size_t n = 0;

		if (!thr[i]) {
			continue;
		}
		const uint32_t *sp = (const uint32_t *)thr[i]->callee_saved.psp;
		const uint32_t *end = (const uint32_t *)(thr[i]->stack_info.start +
							 thr[i]->stack_info.size);

		for (; sp < end && n < WORDS; sp++) {
			if ((*sp & 1) && *sp > (uint32_t)__text_region_start &&
			    *sp < (uint32_t)__text_region_end) {
				a[n++] = *sp;
			}
		}
		if (i < 3) {
			memcpy(live_stall.where[i], a, sizeof(live_stall.where[i]));
		}
		LOG_ERR("STALL %s st=%02x %x %x %x %x %x %x %x", watched[i],
			thr[i]->base.thread_state, a[0], a[1], a[2], a[3], a[4], a[5], a[6]);
		LOG_ERR("STALL  .. %x %x %x %x %x %x %x", a[7], a[8], a[9], a[10], a[11], a[12],
			a[13]);
	}
}
static K_TIMER_DEFINE(stall_tm, stall_timer, NULL);

static void stall_start(struct k_work *w)
{
	k_thread_foreach_unlocked(find, NULL);
	pinged_ms = k_uptime_get_32();
	k_timer_start(&stall_tm, K_MSEC(PING_MS), K_MSEC(PING_MS));
}
static K_WORK_DELAYABLE_DEFINE(stall_work, stall_start);

static int stall_init(void)
{
	k_work_schedule(&stall_work, K_SECONDS(5));
	return 0;
}
SYS_INIT(stall_init, APPLICATION, 99);
