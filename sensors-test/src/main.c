#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/vl53l0x.h>
#include <zephyr/logging/log.h>
#include <errno.h>

LOG_MODULE_REGISTER(main);

#define SAMPLE_INTERVAL K_MSEC(500)

static const struct gpio_dt_spec pir = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), pir_gpios);
static const struct device *const tof = DEVICE_DT_GET(DT_NODELABEL(tof));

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
	return dist.val1 * 1000 + dist.val2 / 1000;
}

int main(void)
{
	if( !gpio_is_ready_dt(&pir) || gpio_pin_configure_dt(&pir, GPIO_INPUT) < 0 ) {
		LOG_ERR("PIR GPIO setup failed");
		return 0;
	}

	// the driver probes the chip at boot
	bool tof_ok = device_is_ready(tof);

	if( !tof_ok ) LOG_ERR("ToF not ready - check the Port A cable and reset");

	while(1)
	{
		const char *motion = gpio_pin_get_dt(&pir) == 1 ? "MOTION" : "clear";
		int mm = tof_ok ? tof_read_mm() : -ENODEV;

		if( mm >= 0 ) 
			LOG_INF("pir: %-6s | tof: %4d mm", motion, mm);
		else if( mm == -ENODATA ) 
			LOG_INF("pir: %-6s | tof: out of range", motion);
		else 
			LOG_INF("pir: %-6s | tof: -", motion);

		k_sleep(SAMPLE_INTERVAL);
	}

	return 0;
}
