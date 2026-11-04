# System tuning on high_sleep

## Stage 1: measurement alignment and diagnostic persistence

Prepared on 2026-11-05 after the USB baseline in
`../logs/high_sleep_profile_20261105.md`.

- The 208 Hz acquisition / 200 Hz classifier timebase and detector thresholds
  are unchanged. `sample_clock.h` maps interpolated outputs onto the input's
  FIFO-estimated measurement uptime. This is not the IMU hardware timestamp.
- Gravity bins, pose records, fall trigger time, confirmation windows and
  classifier event records use that measurement uptime. Standalone barometer
  monitoring, trace readiness and console reporting still use wall uptime.
- Sample loss/restart clears pending confirmation, partial gravity bins and
  trace state. The classifier's existing discontinuity reset is retained.
- `age_max_ms` reports the maximum estimated sample age observed during each
  reporting interval. It is not end-to-end alert latency.
- Diagnostic records accumulate in RAM for 30 seconds from the first pending
  save request (`CONFIG_SN_EVLOG_SAVE_DELAY_MS`). Later records do not postpone
  the deadline. A record arriving during an active save can schedule the next
  batch. A power cut loses records not yet successfully saved.
- Alerts are delivered through the existing callbacks without waiting for the
  diagnostic save. Boot bookkeeping and Bluetooth counter persistence retain
  their separate save paths. No on-flash record layout was changed.
- Logging stack increased from 768 to 1,024 bytes; detector stack stays 4,096.

Build normally, or add `-DEXTRA_CONF_FILE=perf.conf` for optional CPU/stack
instrumentation. Use a separate build directory for each configuration.
Profiling also logs diagnostic-save wall duration, attempted payload bytes and
errors. Payload bytes are not physical flash writes or erase counts; unchanged
NVS values may be skipped. Save duration includes scheduling/preemption.

Startup self-tests cover rounding, non-reversing time, stream reset, long
uptimes and mapping the real 208-to-200 Hz timing adapter onto uptime. The
existing classifier and acquisition self-tests still run before sampling.

Hardware validation, in order:

1. Verify clock and detector startup tests, both sensors, and 30,000 ms save delay.
2. Capture at least 90 seconds stationary. Check `bus_err`, `ovr`, `drops`,
   `irq_timeout`, `resets`, sample age, save durations and logging stack margin.
3. Change held poses to generate diagnostics, then keep power on for at least
   30 seconds plus save completion. Verify batched saves and sensor continuity.
4. Compare controlled movement and staged-fall results with the original branch.
   Alignment can affect barometer/gravity decisions even at identical thresholds.

## Stage 2 plan: barometer FIFO

Not enabled in the measured Stage 1 image. The barometer still runs at 25 Hz and is checked every
20 ms. After the Stage 1 measurement, implement and verify the LPS33 FIFO mode,
sample timestamps and overflow recovery, draining it on the IMU wakeup. Keep
the 26-sample IMU watermark for comparison. Do not increase the watermark or
change advertising/algorithm settings in the same experiment.

Battery-current measurements remain last, with USB disconnected.

## Stage 1 on-device result (2026-11-05)

Both normal and profiling builds passed. Normal: 81,760 B RAM / 204,076 B
application flash. Profiling: 85,740 B RAM / 206,868 B flash.
Capture: `../logs/raw/high_sleep_stage1_stationary.log`, 90 seconds, boot 113.
Steady CPU intervals ending at uptime 45¡V95 s: 14.7%, 14.3%, 14.3%, 14.7%,
14.3%, 14.3% (mean 14.43%). This stage improves alignment and stack margin;
it did not demonstrate a CPU reduction in this quiet run.
All reported sensor error/drop/reset/IRQ-timeout counters remained zero.
Logging used 664/1,024 B (360 B remaining); detector 1,048/4,096 B;
acquisition 592/2,048 B. Estimated IMU sample age was normally 123¡V126 ms,
with an observed maximum of 163 ms around the flash save.
A pose record at measurement uptime 2.469 s was followed by the diagnostic
save completing at 33.147 s (644 ms wall duration, zero errors, 5,332 attempted
payload bytes). This is consistent with a 30-second deadline from recording
that pose. It is not 644 ms of uninterrupted CPU stall or physical-write time.
Startup output has a USB capture gap; continued acquisition confirms that the
mandatory startup self-tests returned success, but their pass line was not
captured. No staged falls, pressure reference or power measurement was made.

## Stage 2 implementation: barometer FIFO

`CONFIG_SN_BARO_FIFO=y` selects LPS33 dynamic-stream FIFO mode (0xc0 in
FIFO_CTRL, FIFO_EN in CTRL_REG2). Register readback is checked at startup.
The acquisition thread drains pressure/temperature entries before the IMU
FIFO on each IMU wakeup, with the existing 250 ms IMU fallback. No new GPIO
interrupt wire is required. The barometer sampling rate remains 25 Hz and
its low-pass filter remains ODR/9.

Each FIFO batch receives estimated measurement timestamps, counting backwards
at 40 ms/sample; unknown sensor phase contributes up to a sampling period of
uncertainty. A partial transfer or overflow clears pressure history and
reinitializes the sensor rather than joining uncertain samples into a window.
Barometer stats now include polls, FIFO batches, peak, overrun and recovery.

For the previous 20 ms barometer polling mode, add `baro_poll.conf` to the
extra configuration files (along with `perf.conf` when profiling). This mode
explicitly disables a FIFO left enabled by the preceding firmware.

Register/mode reference: STMicroelectronics LPS33HW datasheet, sections 4.4,
4.8 and 8 (manufacturer-authored copy hosted by Mouser):
https://www.mouser.com/datasheet/2/389/lps33hw-1156299.pdf
Also checked against ST's platform-independent register definitions:
https://github.com/STMicroelectronics/lps33hw-pid/blob/master/lps33hw_reg.h

## Stage 2 on-device result (2026-11-05)

Normal, profiling and CONFIG_SN_BARO_FIFO=n comparison builds all succeeded.
Normal FIFO image: 81,760 B static RAM / 204,628 B application flash.
Profiling FIFO image: 85,740 B static RAM / 207,404 B application flash.
Capture: `../logs/raw/high_sleep_baro_fifo_stationary.log` (90 seconds).

Steady recorded intervals ending at uptime >=45 s averaged 13.67% CPU
(non-idle), range 13.4?14.0%, versus 14.43% in Stage 1. Acquisition worker
iterations fell from 47.94/s to 24.31/s. These are loop counters, not counts
of hardware wakeups, and neither metric measures battery current.
Pressure sampling was about 25/s; FIFO peak was four entries, with zero
reported pressure read errors, FIFO overruns or recoveries. Reconstructed
pressure gaps were typically 46?47 ms, with occasional 74 ms intervals.
IMU errors, overruns, drops, recoveries, resets and IRQ timeouts stayed zero;
IMU sample age was normally about 127 ms. No staged falls occurred.

IRQ-triggered drains measured about 12.16/s, above the ideal 8/s. Pending
threshold notifications generated during a drain can cause extra semaphore
wakeups; this is a plausible explanation, not confirmed by a pin capture.
The counters count semaphore-triggered drains, not raw GPIO edges. Further
notification coalescing would need its own validation; no samples were lost
according to the observed counters.

At uptime 95 s: detector stack 1,088/4,096 B; acquisition 776/2,048 B;
logging 664/1,024 B (360 B remaining); system work queue 984/2,048 B;
interrupt stack 540/2,048 B. High-water values cover exercised paths only.
A diagnostic save completed at 32.823 s in 120 ms, with zero errors and
5,332 attempted payload bytes. Its shorter duration than Stage 1's 644 ms
cannot be attributed to FIFO alone: NVS state/garbage collection can differ.
A legacy snlog/data key (-2) persists at startup; storage was not erased.

The final FIFO profiling image remains installed. Controlled movement,
staged falls, induced FIFO overflow/recovery, alert latency and battery
current remain unmeasured. The polling comparison image is built but has not
been flashed during Stage 2.
