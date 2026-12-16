/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Uplink state on the LED (the XIAO has no screen):
 *   off      = DISCONNECTED
 *   blinking = CONNECTING
 *   on       = CONNECTED
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>

#include "uplink.h"

LOG_MODULE_REGISTER(led);

// boards without led0 (the FIRE) build without the LED
#if DT_NODE_EXISTS(DT_ALIAS(led0))

#define BLINK_PERIOD K_MSEC(250)

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

// runs in an ISR, a GPIO toggle is fine there
static void blink_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	gpio_pin_toggle_dt(&led);
}
static K_TIMER_DEFINE(blink_timer, blink_handler, NULL);

static void led_listener(const struct zbus_channel *chan)
{
	const struct uplink_state_msg *msg = zbus_chan_const_msg(chan);

	k_timer_stop(&blink_timer);

	switch( msg->state )
	{
		case UPLINK_CONNECTED:
			gpio_pin_set_dt(&led, 1);
			break;
		case UPLINK_CONNECTING:
			k_timer_start(&blink_timer, K_NO_WAIT, BLINK_PERIOD);
			break;
		default:
			gpio_pin_set_dt(&led, 0);
			break;
	}
}

ZBUS_LISTENER_DEFINE(led_lis, led_listener);
ZBUS_CHAN_ADD_OBS(uplink_state_chan, led_lis, 3);

static int led_init(void)
{
	if( !gpio_is_ready_dt(&led) ) {
		LOG_ERR("LED GPIO not ready");
		return -ENODEV;
	}
	return gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
}

SYS_INIT(led_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#endif
