/* SPDX-License-Identifier: Apache-2.0 */
/* SafeNet copy of fall_algo/src/imu_fifo.c (Nordic_Algo cb24a42), built instead
 * of it (wearable/CMakeLists.txt). Only change: with irq-gpios in the devicetree
 * the FIFO is drained on the INT1 FIFO-threshold interrupt instead of every
 * FIFO_POLL_MS (see FIFO_WATERMARK, setup_int1(), acquisition_thread()), plus
 * imu_fifo_get_irq_stats() in imu_fifo_irq.h; and the FIFO is read in bursts of
 * up to FIFO_BURST_MAX entries per I2C transfer. fall_algo itself is unchanged. */
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include "barometer.h"
#include "imu_fifo.h"
#include "sn_powertest.h"
#include "sn_noisetest.h"

#define FIFO_POLL_MS 10
#define BAROMETER_POLL_MS 20
#define FIFO_ACCEL_TAG 2
#define FIFO_CTRL1 0x07
#define FIFO_CTRL2 0x08
#define FIFO_CTRL3 0x09
#define FIFO_STATUS1 0x3a
#define FIFO_DATA_TAG 0x78
#define FIFO_CTRL4 0x0a
#define FIFO_CONTINUOUS 0x06
#define CTRL1_XL 0x10
#define CTRL2_G 0x11
#define CTRL3_C 0x12
#define INT1_CTRL 0x0d
#define INT2_CTRL 0x0e
#define BLOCK_UPDATE_AND_INCREMENT 0x44
#define FIFO_OVERRUN_FLAGS 0x48
#define FIFO_COUNT_HIGH_MASK 0x03
#define ACCEL_BATCH_208HZ 0x05
#define ACCEL_208HZ_16G 0x54
/* FIFO threshold on INT1: drain every FIFO_WATERMARK samples (500 ms at
 * 208 Hz; 26 / 125 ms until 2026-11-12) instead of every FIFO_POLL_MS. INT1
 * stays high while the FIFO holds at least that many entries.
 * IRQ_FALLBACK_MS drains anyway if no interrupt arrives (loose INT1 wire):
 * late samples, never lost ones. Keep a batch well under fall_task.c's 1 s
 * SAMPLE_TIMEOUT_MS, which treats a longer silence as a stalled IMU. */
#define FIFO_WATERMARK 104
#define INT1_FIFO_TH 0x08
#define IRQ_FALLBACK_MS 1000
#define FIFO_CTRL2_WTM8 0x01
/* The acquisition thread (priority 5) queues a whole drain before the fall
 * thread (6) runs, and a drain after a stall (a flash save) holds more than
 * the watermark: room for two batches. */
#define SAMPLE_QUEUE_DEPTH (2 * FIFO_WATERMARK + 64)
/* Entries per I2C transfer. With IF_INC the LSM6DSOX address wraps from
 * FIFO_DATA_OUT_Z_H (7Eh) back to the tag (78h), so one burst pops several
 * entries in order (checked on the PCB: bad_tags 0, 2026-11-12). */
#define FIFO_BURST_MAX 128
BUILD_ASSERT(FIFO_WATERMARK < 512, "FIFO_CTRL1/2 hold a 9-bit watermark");

#define IMU_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(st_lsm6dso)

static const struct i2c_dt_spec imu_bus = I2C_DT_SPEC_GET(IMU_NODE);

#if DT_NODE_HAS_PROP(IMU_NODE, irq_gpios)
static const struct gpio_dt_spec imu_int1 = GPIO_DT_SPEC_GET(IMU_NODE, irq_gpios);
#define HAVE_IMU_INT1 1
#else
#define HAVE_IMU_INT1 0
#endif
static bool use_irq; /* INT1 configured; otherwise poll every FIFO_POLL_MS */
static K_SEM_DEFINE(fifo_irq, 0, 1);
static atomic_t irq_wakeups;
static atomic_t irq_timeouts;
static atomic_t irq_stale; /* INT1 events that arrived during a drain, dropped */

K_MSGQ_DEFINE(sample_queue, sizeof(ImuFifoSample), SAMPLE_QUEUE_DEPTH, 4);
static atomic_t fifo_reads;
static atomic_t bus_errors;
static atomic_t fifo_overruns;
static atomic_t queue_drops;
static atomic_t bad_tags;
static atomic_t fifo_peak;
static atomic_t worker_cycles;
static atomic_t recovery_attempts;
static atomic_t last_error;
static atomic_t diagnostic_requested;
static int64_t next_error_report_ms;
static uint32_t producer_stream;
static uint32_t producer_sequence;
static bool barometer_ready;
static int64_t next_barometer_poll;

static void record_bus_error(const char *operation, int error)
{
    atomic_set(&last_error, error);
    int64_t now = k_uptime_get();
    if (now >= next_error_report_ms) {
        printk("IMU I2C failure: %s error=%d\n", operation, error);
        next_error_report_ms = now + 1000;
    }
}

static void report_requested_diagnostics(void)
{
    if (!atomic_cas(&diagnostic_requested, 1, 0)) {
        return;
    }
    const uint8_t registers[] = {CTRL1_XL, FIFO_CTRL3, FIFO_CTRL4, FIFO_STATUS1};
    const char *const names[] = {"CTRL1_XL", "FIFO_CTRL3", "FIFO_CTRL4", "FIFO_STATUS1/2"};

    printk("IMU readback (expected CTRL1_XL=0x54 FIFO_CTRL3=0x05 FIFO_CTRL4=0x06):\n");
    for (size_t i = 0; i < ARRAY_SIZE(registers); ++i) {
        uint8_t value[2];
        size_t length = registers[i] == FIFO_STATUS1 ? 2 : 1;
        int error = i2c_burst_read_dt(&imu_bus, registers[i], value, length);
        if (error != 0) {
            printk("  %s read_error=%d\n", names[i], error);
        } else if (length == 2) {
            unsigned entries = value[0] | ((value[1] & FIFO_COUNT_HIGH_MASK) << 8);
            printk("  %s=0x%02x/0x%02x entries=%u\n",
                   names[i], value[0], value[1], entries);
        } else {
            printk("  %s=0x%02x\n", names[i], value[0]);
        }
    }
}

/* Only the acquisition thread accesses sensor registers after setup.
 * No Zephyr sample_fetch/trigger operations may run alongside FIFO access.
 */
static int restart_fifo(void)
{
    int ret = i2c_reg_write_byte_dt(&imu_bus, FIFO_CTRL4, 0);
    ++producer_stream;
    producer_sequence = 0;
    if (ret == 0) {
        ret = i2c_reg_write_byte_dt(&imu_bus, FIFO_CTRL4, FIFO_CONTINUOUS);
        if (ret != 0) {
            record_bus_error("FIFO continuous write", ret);
        }
    } else {
        record_bus_error("FIFO bypass write", ret);
    }
    return ret;
}

static int configure_fifo(void)
{
    uint8_t ctrl3;
    uint8_t verify[2];
    int ret;
    /* Accel-only acquisition: this classifier does not use gyroscope data. */
    /* With INT1: FIFO threshold (FIFO_CTRL1 = WTM[7:0], WTM8 = 0) on INT1. */
    const uint8_t setup[][2] = {
        {CTRL1_XL, 0}, {CTRL2_G, 0},
        {INT1_CTRL, use_irq ? INT1_FIFO_TH : 0}, {INT2_CTRL, 0},
        {FIFO_CTRL4, 0}, {FIFO_CTRL1, use_irq ? (FIFO_WATERMARK & 0xff) : 0},
        {FIFO_CTRL2, use_irq && (FIFO_WATERMARK & 0x100) ? FIFO_CTRL2_WTM8 : 0},
        /* FIFO_CTRL3: gyro batching off; accel batching at 208 Hz. */
        {FIFO_CTRL3, ACCEL_BATCH_208HZ},
    };
    for (size_t i = 0; i < ARRAY_SIZE(setup); ++i) {
        ret = i2c_reg_write_byte_dt(&imu_bus, setup[i][0], setup[i][1]);
        if (ret != 0) {
            return ret;
        }
    }
    ret = i2c_reg_read_byte_dt(&imu_bus, CTRL3_C, &ctrl3);
    if (ret == 0) {
        /* BDU and automatic register address increment. */
        ret = i2c_reg_write_byte_dt(&imu_bus, CTRL3_C,
                                  ctrl3 | BLOCK_UPDATE_AND_INCREMENT);
    }
    if (ret == 0) {
        ret = restart_fifo();
    }
    if (ret == 0) {
        ret = i2c_reg_write_byte_dt(&imu_bus, CTRL1_XL, ACCEL_208HZ_16G);
    }
    if (ret == 0) {
        ret = i2c_burst_read_dt(&imu_bus, CTRL1_XL, verify, sizeof(verify));
    }
    if (ret != 0) {
        return ret;
    }
    printk("Hardware CTRL1_XL=0x%02x CTRL2_G=0x%02x\n", verify[0], verify[1]);
    if (verify[0] != ACCEL_208HZ_16G || verify[1] != 0) {
        return -EIO;
    }
    ret = i2c_reg_read_byte_dt(&imu_bus, FIFO_CTRL3, &verify[0]);
    if (ret == 0) {
        ret = i2c_reg_read_byte_dt(&imu_bus, FIFO_CTRL4, &verify[1]);
    }
    if (ret != 0) {
        return ret;
    }
    printk("FIFO_CTRL3=0x%02x FIFO_CTRL4=0x%02x\n", verify[0], verify[1]);
    if (verify[0] != ACCEL_BATCH_208HZ || verify[1] != FIFO_CONTINUOUS) {
        return -EIO;
    }
    return 0;
}

static int drain_fifo(void)
{
    uint8_t status[2];
    int ret = i2c_burst_read_dt(&imu_bus, FIFO_STATUS1, status, sizeof(status));
    if (ret != 0) {
        record_bus_error("FIFO status read", ret);
        return ret;
    }
    /* Check both current overrun and overrun-latched bits. */
    if (status[1] & FIFO_OVERRUN_FLAGS) {
        atomic_inc(&fifo_overruns);
        return restart_fifo();
    }
    unsigned count = status[0] | ((status[1] & FIFO_COUNT_HIGH_MASK) << 8);
    int64_t batch_time_ms = k_uptime_get();
    if (count > (unsigned)atomic_get(&fifo_peak)) {
        atomic_set(&fifo_peak, count);
    }
    /* One FIFO entry is a tag plus six little-endian data bytes. Reading all
     * seven pops exactly one entry, in chronological order; a burst of n * 7
     * pops n (see FIFO_BURST_MAX). Static: EasyDMA reads into RAM, and only
     * this thread drains. */
    static uint8_t burst[FIFO_BURST_MAX][7];
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = burst[i % FIFO_BURST_MAX];
        ImuFifoSample sample;
        if (i % FIFO_BURST_MAX == 0) {
            unsigned n = MIN(count - i, FIFO_BURST_MAX);
            ret = i2c_burst_read_dt(&imu_bus, FIFO_DATA_TAG, &burst[0][0], n * 7);
            if (ret != 0) {
                record_bus_error("FIFO entry read", ret);
                return ret;
            }
        }
        if ((entry[0] >> 3) != FIFO_ACCEL_TAG) {
            atomic_inc(&bad_tags);
            return restart_fifo();
        }
        sample.stream = producer_stream;
        sample.sequence = producer_sequence++;
        sample.measurement_time_ms = batch_time_ms
            - (int64_t)((count - i - 1) * 1000ULL / 208);
        /* Preserve the FIFO's raw representation until acquisition converts it. */
        for (int axis = 0; axis < 3; ++axis) {
            sample.xyz[axis] = (int16_t)sys_get_le16(&entry[1 + axis * 2]);
            sn_noisetest_add(SN_NT_AX + axis, sample.xyz[axis]); /* bench builds only */
        }
        atomic_inc(&fifo_reads);
        if (k_msgq_put(&sample_queue, &sample, K_NO_WAIT) != 0) {
            /* Sequence advances even on loss, so the detector resets. */
            atomic_inc(&queue_drops);
        }
    }
    return 0;
}

static void acquisition_thread(void *p1, void *p2, void *p3)
{
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);
    bool fifo_due = true;
    int64_t fifo_deadline = 0;

    while (1) {
        atomic_inc(&worker_cycles);
        report_requested_diagnostics();
        int64_t now = k_uptime_get();
        if (!IS_ENABLED(CONFIG_SN_BARO_FIFO) && barometer_ready && now >= next_barometer_poll) {
            next_barometer_poll = now + BAROMETER_POLL_MS;
            barometer_poll();
        }
        if (use_irq && !fifo_due) {
            /* Woken only for the barometer: leave the FIFO filling, or it
             * would never reach the threshold and INT1 would never fire. */
            int64_t wake = fifo_deadline;
            if (!IS_ENABLED(CONFIG_SN_BARO_FIFO) && barometer_ready && next_barometer_poll < wake) {
                wake = next_barometer_poll;
            }
            if (k_sem_take(&fifo_irq, K_TIMEOUT_ABS_MS(wake)) == 0) {
                atomic_inc(&irq_wakeups);
                fifo_due = true;
            } else if (k_uptime_get() >= fifo_deadline) {
                atomic_inc(&irq_timeouts);
                fifo_due = true;
            }
            continue;
        }
        fifo_due = false;
        fifo_deadline = k_uptime_get() + IRQ_FALLBACK_MS;
        if (IS_ENABLED(CONFIG_SN_BARO_FIFO) && barometer_ready) {
            /* Fill pressure history before releasing IMU samples to the
             * detector. Same owner for both sensors; no additional wire. */
            barometer_poll();
        }
        sn_powertest_poll(); /* bench builds only: this thread owns the I2C bus */
        sn_noisetest_poll(); /* bench builds only: clear request, before this batch */
        int drain_err = drain_fifo();
        if (use_irq && k_sem_count_get(&fifo_irq) > 0) {
            /* INT1 fired again while the drain ran (one long burst plus the
             * barometer: 104 entries take ~19 ms, a new sample comes every
             * 4.8 ms). The FIFO is now far below the watermark, so that
             * event is stale: without this, every batch woke the thread a
             * second time for 0-4 samples (2026-11-12). */
            k_sem_reset(&fifo_irq);
            atomic_inc(&irq_stale);
        }
        if (drain_err != 0) {
            atomic_inc(&bus_errors);
            /* An incomplete read makes stream continuity uncertain. */
            while (1) {
                atomic_inc(&recovery_attempts);
                report_requested_diagnostics();
                if (restart_fifo() == 0) {
                    break;
                }
                atomic_inc(&bus_errors);
                k_sleep(K_MSEC(100));
            }
        }
        if (!use_irq) {
            k_sleep(K_MSEC(FIFO_POLL_MS));
        }
    }
}

#if HAVE_IMU_INT1
static struct gpio_callback int1_cb;

static void int1_isr(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
    ARG_UNUSED(port);
    ARG_UNUSED(cb);
    ARG_UNUSED(pins);
    k_sem_give(&fifo_irq);
}

/* Before configure_fifo(), which routes the threshold to INT1 only if this
 * succeeded. Any failure leaves polling, which works without the wire. */
static void setup_int1(void)
{
    if (!gpio_is_ready_dt(&imu_int1) || gpio_pin_configure_dt(&imu_int1, GPIO_INPUT) != 0) {
        printk("IMU INT1 GPIO unavailable: polling the FIFO every %d ms\n", FIFO_POLL_MS);
        return;
    }
    gpio_init_callback(&int1_cb, int1_isr, BIT(imu_int1.pin));
    if (gpio_add_callback(imu_int1.port, &int1_cb) != 0 ||
        gpio_pin_interrupt_configure_dt(&imu_int1, GPIO_INT_EDGE_TO_ACTIVE) != 0) {
        printk("IMU INT1 interrupt setup failed: polling the FIFO every %d ms\n",
               FIFO_POLL_MS);
        return;
    }
    use_irq = true;
    printk("IMU INT1 on pin %u: FIFO drained every %d samples (fallback %d ms)\n",
           imu_int1.pin, FIFO_WATERMARK, IRQ_FALLBACK_MS);
}
#endif
K_THREAD_STACK_DEFINE(acquisition_stack, 2048);
static struct k_thread acquisition_task;

int imu_fifo_start(void)
{
    const struct device *sensor = DEVICE_DT_GET_ONE(st_lsm6dso);

    if (!device_is_ready(sensor) || !i2c_is_ready_dt(&imu_bus)) {
        return -ENODEV;
    }
    int barometer_error = BAROMETER_ENABLED ? barometer_init() : -ENODEV;
    if (barometer_error != 0) {
        printk("Barometer output disabled: %d\n", barometer_error);
    } else {
        barometer_ready = true;
    }

#if HAVE_IMU_INT1
    setup_int1();
#endif
    int error = configure_fifo();
    if (error != 0) {
        (void)i2c_reg_write_byte_dt(&imu_bus, CTRL1_XL, 0);
        return error;
    }

    k_thread_create(&acquisition_task, acquisition_stack,
                    K_THREAD_STACK_SIZEOF(acquisition_stack), acquisition_thread,
                    NULL, NULL, NULL, 5, 0, K_NO_WAIT);
    k_thread_name_set(&acquisition_task, "imu_fifo");
    return 0;
}

int imu_fifo_get_sample(ImuFifoSample *sample, k_timeout_t timeout)
{
    return k_msgq_get(&sample_queue, sample, timeout);
}

void imu_fifo_get_stats(ImuFifoStats *stats)
{
    stats->samples_read = atomic_get(&fifo_reads);
    stats->bus_errors = atomic_get(&bus_errors);
    stats->overruns = atomic_get(&fifo_overruns);
    stats->queue_drops = atomic_get(&queue_drops);
    stats->bad_tags = atomic_get(&bad_tags);
    stats->peak_entries = atomic_get(&fifo_peak);
    stats->worker_cycles = atomic_get(&worker_cycles);
    stats->recovery_attempts = atomic_get(&recovery_attempts);
    stats->last_error = atomic_get(&last_error);
}

void imu_fifo_get_irq_stats(long *wakeups, long *timeouts)
{
    *wakeups = atomic_get(&irq_wakeups);
    *timeouts = atomic_get(&irq_timeouts);
}

void imu_fifo_request_diagnostics(void)
{
    atomic_set(&diagnostic_requested, 1);
}
