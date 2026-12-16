#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>

#include "sensors.h"

LOG_MODULE_REGISTER(pir);

#define HEARTBEAT_INTERVAL K_SECONDS(CONFIG_APP_PIR_HEARTBEAT_S)

ZBUS_CHAN_DEFINE(pir_chan,
	struct pir_msg,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(0)
);

static const struct gpio_dt_spec pir = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), pir_gpios);
static struct gpio_callback pir_cb;

// only touched from the system workqueue (both work items run there)
static bool last_motion;

static void publish(bool motion)
{
	struct pir_msg msg = { .motion = motion };

	int rc = zbus_chan_pub(&pir_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("pir_chan publish failed: %d", rc);
}

// re-reads the pin - an edge without a real level change
// (GPIO36 glitches while Wi-Fi is on) is ignored
static void edge_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	int level = gpio_pin_get_dt(&pir);

	if( level < 0 ) {
		LOG_ERR("PIR read failed: %d", level);
		return;
	}
	if( (level == 1) == last_motion ) return;

	last_motion = (level == 1);
	publish(last_motion);
}
static K_WORK_DEFINE(edge_work, edge_work_handler);

// re-sends the state, so the gateway always has a recent value
static void heartbeat_work_handler(struct k_work *work)
{
	publish(last_motion);
	k_work_schedule(k_work_delayable_from_work(work), HEARTBEAT_INTERVAL);
}
static K_WORK_DELAYABLE_DEFINE(heartbeat_work, heartbeat_work_handler);

// ISR - can't block or publish, just hand off to the workqueue
static void pir_isr(
	const struct device *port,
	struct gpio_callback *cb,
	gpio_port_pins_t pins
) {
	ARG_UNUSED(port);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	k_work_submit(&edge_work);
}

int pir_init(void)
{
	if( !gpio_is_ready_dt(&pir) ) {
		LOG_ERR("PIR GPIO not ready");
		return -ENODEV;
	}

	int rc = gpio_pin_configure_dt(&pir, GPIO_INPUT);

	if( rc < 0 ) {
		LOG_ERR("PIR pin configure failed: %d", rc);
		return rc;
	}

	gpio_init_callback(&pir_cb, pir_isr, BIT(pir.pin));

	rc = gpio_add_callback_dt(&pir, &pir_cb);
	if( rc < 0 ) {
		LOG_ERR("PIR add callback failed: %d", rc);
		return rc;
	}

	rc = gpio_pin_interrupt_configure_dt(&pir, GPIO_INT_EDGE_BOTH);
	if( rc < 0 ) {
		LOG_ERR("PIR interrupt configure failed: %d", rc);
		return rc;
	}

	last_motion = (gpio_pin_get_dt(&pir) == 1);

	// first heartbeat right away = the initial state
	k_work_schedule(&heartbeat_work, K_NO_WAIT);

	LOG_INF("PIR ready on GPIO36");
	return 0;
}
