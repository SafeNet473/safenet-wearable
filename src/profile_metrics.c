#include <zephyr/kernel.h>
#include <zephyr/debug/cpu_load.h>
#include <zephyr/debug/thread_analyzer.h>
#include <zephyr/logging/log.h>
#include "imu_fifo.h"
#include "imu_fifo_irq.h"
LOG_MODULE_REGISTER(profile, LOG_LEVEL_INF);
static void profile_thread(void *a, void *b, void *c)
{
    ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
    ImuFifoStats prev, st;
    long prev_irq, prev_timeout, irq, timeout;
    unsigned reports = 0;
    k_sleep(K_SECONDS(5));
    (void)cpu_load_get(true);
    imu_fifo_get_stats(&prev);
    imu_fifo_get_irq_stats(&prev_irq, &prev_timeout);
    int64_t before = k_uptime_get();
    while (1) {
        k_sleep(K_SECONDS(10));
        int load = cpu_load_get(true);
        int64_t now = k_uptime_get();
        imu_fifo_get_stats(&st);
        imu_fifo_get_irq_stats(&irq, &timeout);
        LOG_INF("PERF dt_ms=%u cpu_permille=%d samples=%u worker_runs=%u irq=%u timeout=%u peak=%ld bus_err=%ld ovr=%ld drops=%ld bad_tag=%ld recovery=%ld",
            (unsigned)(now-before), load,
            (unsigned)((uint32_t)st.samples_read-(uint32_t)prev.samples_read),
            (unsigned)((uint32_t)st.worker_cycles-(uint32_t)prev.worker_cycles),
            (unsigned)((uint32_t)irq-(uint32_t)prev_irq),
            (unsigned)((uint32_t)timeout-(uint32_t)prev_timeout),
            st.peak_entries, st.bus_errors, st.overruns, st.queue_drops, st.bad_tags, st.recovery_attempts);
        prev=st; prev_irq=irq; prev_timeout=timeout; before=now;
        if (++reports % 3 == 0) thread_analyzer_print(0);
    }
}
K_THREAD_DEFINE(profile_metrics, 2048, profile_thread, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);
