#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/vl53l0x.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>
#include <errno.h>

#include "sensors.h"

LOG_MODULE_REGISTER(tof);

ZBUS_CHAN_DEFINE(tof_chan,
	struct tof_msg,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(0)
);

static const struct device *const tof = DEVICE_DT_GET(DT_NODELABEL(tof));

// limit 1: if a read ever takes longer than the period, ticks merge
static K_SEM_DEFINE(tof_sem, 0, 1);
static atomic_t period_ms = ATOMIC_INIT(CONFIG_APP_TOF_PERIOD_IDLE_MS);

// ISR, so it only wakes the thread that does the I2C read
static void tof_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	k_sem_give(&tof_sem);
}
static K_TIMER_DEFINE(tof_timer, tof_timer_handler, NULL);

// distance in mm, -ENODATA if nothing is in range
static int tof_read_mm(void)
{
	struct sensor_value dist, status;

	if( sensor_sample_fetch(tof) < 0 ) return -EIO;

	sensor_channel_get(tof, SENSOR_CHAN_DISTANCE, &dist);
	sensor_channel_get(tof, (enum sensor_channel)SENSOR_CHAN_VL53L0X_RANGE_STATUS, &status);

	// non-zero status = no valid target, the distance is junk
	if( status.val1 != 0 ) return -ENODATA;

	// meters: val1 = m, val2 = um
	int mm = dist.val1 * 1000 + dist.val2 / 1000;

	// now and then a reading with status 0 is far out of range
	return mm > TOF_RANGE_MAX_MM ? -ENODATA : mm;
}

int tof_set_period(uint32_t new_period_ms)
{
	if( new_period_ms < TOF_PERIOD_MIN_MS || new_period_ms > TOF_PERIOD_MAX_MS ) return -EINVAL;
	if( !device_is_ready(tof) ) return -ENODEV;

	atomic_set(&period_ms, new_period_ms);

	// restart: first sample now, then every new_period_ms
	k_timer_start(&tof_timer, K_NO_WAIT, K_MSEC(new_period_ms));

	LOG_INF("ToF period %u ms", new_period_ms);
	return 0;
}

int tof_init(void)
{
	// the driver probes the chip at boot
	if( !device_is_ready(tof) ) {
		LOG_ERR("ToF not ready - check the Port A cable and reset");
		return -ENODEV;
	}
	return 0;
}

// -------- TOF THREAD --------

#define TOF_THREAD_STACK_SIZE 2048
#define TOF_THREAD_PRIORITY 5

static void tof_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while(1)
	{
		k_sem_take(&tof_sem, K_FOREVER);

		int mm = tof_read_mm();

		if( mm == -EIO ) {
			LOG_ERR("ToF read failed");
			continue;
		}

		struct tof_msg msg = {
			.mm = mm > 0 ? mm : 0,
			.valid = mm >= 0,
			.period_ms = atomic_get(&period_ms),
		};

		int rc = zbus_chan_pub(&tof_chan, &msg, K_MSEC(100));

		if( rc ) LOG_ERR("tof_chan publish failed: %d", rc);
	}
}

K_THREAD_DEFINE(
	tof_tid,
	TOF_THREAD_STACK_SIZE,
	tof_thread,
	NULL, NULL, NULL,
	TOF_THREAD_PRIORITY, 0, 0
);
