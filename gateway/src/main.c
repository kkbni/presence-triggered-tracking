/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Gateway: hosts the sensor node's Wi-Fi network (AP), joins the
 * laptop's hotspot (STA) for the uplink, and is both an MQTT broker (for the
 * sensor) and an MQTT client (its own local client thread, src/local_client.c).
 */
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>

#include "broker_net.h"
#include "wifi.h"
#include "local_client.h"
#include "uplink.h"

LOG_MODULE_REGISTER(main);

static MqttBroker broker;
static MqttBrokerNet net;

static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

// printed a few seconds after boot, once the XIAO's USB console is back
static void reset_cause_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	uint32_t cause;

	if( hwinfo_get_reset_cause(&cause) != 0 ) {
		LOG_WRN("Reset cause unknown");
		return;
	}

	if( cause & RESET_BROWNOUT ) LOG_WRN("Last reset: brownout (supply voltage dipped)");
	else if( cause & RESET_WATCHDOG ) LOG_WRN("Last reset: watchdog");
	else if( cause & RESET_CPU_LOCKUP ) LOG_WRN("Last reset: CPU lockup");
	else if( cause & RESET_SOFTWARE ) LOG_WRN("Last reset: software (crash or reboot)");
	else if( cause & RESET_PIN ) LOG_INF("Last reset: reset button / USB");
	else if( cause & RESET_POR ) LOG_INF("Last reset: power on");
	// e.g. a reset by the flasher over USB
	else LOG_INF("Last reset: normal (cause 0x%x)", cause);
}
static K_WORK_DELAYABLE_DEFINE(reset_cause_work, reset_cause_work_handler);

static void event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
			   struct net_if *iface)
{
	// only the STA, the AP raises the same events
	if( iface != net_if_get_wifi_sta() ) {
		return;
	}

	if( mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT ) {
		const struct wifi_status *status = cb->info;

		if( status->status ) {
			LOG_ERR("Uplink Wi-Fi connect failed: %d", status->status);
		} else {
			LOG_INF("Uplink Wi-Fi connected");
			// a rejoin may keep the old IP and send no IPV4_ADDR_ADD
			uplink_net_up();
		}
	}
	if( mgmt_event == NET_EVENT_WIFI_DISCONNECT_RESULT ) {
		LOG_WRN("Uplink Wi-Fi disconnected");
		uplink_net_down();
	}
	// uplink_net_up/down only queue an event, this callback must not block
	if( mgmt_event == NET_EVENT_IPV4_ADDR_ADD ) {
		LOG_INF("Uplink got an IPv4 address");
		uplink_net_up();
	}
}

int main(void)
{
	int rc;

	LOG_INF("MqttBroker uses %zu bytes of RAM", sizeof(broker));

	net_mgmt_init_event_callback(&wifi_cb, event_handler,
		NET_EVENT_WIFI_CONNECT_RESULT | NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);
	net_mgmt_init_event_callback(&ipv4_cb, event_handler, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	/* AP first - required for the ESP32 driver to settle into AP+STA
	 * combo mode rather than switching between the two - and it's
	 * unconditional: the sensor-facing network and the broker on it
	 * must come up with no dependency on the uplink even existing.
	 */
	k_work_schedule(&reset_cause_work, K_SECONDS(3));

	rc = wifi_ap_enable();
	if( rc != 0 ) {
		LOG_ERR("Wi-Fi AP enable failed: %d", rc);
		return rc;
	}

	// best effort, the uplink retries it - nothing below depends on it
	rc = wifi_sta_connect();
	if( rc == -ENOENT ) {
		LOG_WRN("No stored uplink Wi-Fi credential - the AP/broker side works without it:");
		LOG_INF("  wifi cred add -s \"<SSID>\" -k 1 -p \"<password>\"");
	} else if( rc ) {
		LOG_ERR("Uplink connect failed: %d", rc);
	}

	/* the local client (src/local_client.c) is already running by now via
	 * its own K_THREAD_DEFINE, independently of everything here.
	 */

	broker_net_init(&net);

	rc = MqttBroker_Init(&broker, &net);
	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("Broker init failed: %d", rc);
		return rc;
	}

	rc = MqttBroker_Run(&broker);
	// MqttBroker_Run only returns on a fatal error
	LOG_ERR("Broker stopped: %d", rc);
	return rc;
}
