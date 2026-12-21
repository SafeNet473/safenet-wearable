#pragma once
/* The last crash, kept in RAM across the reset it causes (CONFIG_SN_CRASH_RECORD).
 * USB dies with the CPU, so the crash's own log lines never reach a console. */
void sn_crash_print(void); /* the previous boot's crash, or "no crash recorded" */
