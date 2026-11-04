#pragma once
/* INT1 counters of the SafeNet imu_fifo.c (wearable/src). Kept out of
 * fall_algo's imu_fifo.h so ImuFifoStats stays exactly as in Nordic_Algo. */

/* wakeups: FIFO drains started by the INT1 threshold interrupt.
 * timeouts: drains after IRQ_FALLBACK_MS with no interrupt (loose INT1 wire). */
void imu_fifo_get_irq_stats(long *wakeups, long *timeouts);
