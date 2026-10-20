/* Stands in for fall_algo/src/barometer.c, which the wearable doesn't build:
 * imu_fifo.c sees -ENODEV and runs IMU-only (fall decisions never used it). */
#include <errno.h>
#include "barometer.h"

int barometer_init(void)
{
	return -ENODEV;
}

void barometer_poll(void)
{
}
