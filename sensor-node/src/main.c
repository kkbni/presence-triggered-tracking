#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_credentials.h>
#include <zephyr/logging/log.h>

#include "mqtt_node.h"
#include "sensors.h"

LOG_MODULE_REGISTER(main);

// -------- WIFI CONNECTION MGMT --------

#define WIFI_RETRY_DELAY K_SECONDS(CONFIG_APP_WIFI_RETRY_S)

static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

// asks for a connect until one succeeds, e.g. while the gateway reboots
static void wifi_retry_work_handler(struct k_work *work)
{
	int rc = net_mgmt(NET_REQUEST_WIFI_CONNECT_STORED, net_if_get_wifi_sta(), NULL, 0);

	if( rc ) LOG_WRN("Wi-Fi connect request failed: %d", rc);

	k_work_schedule(k_work_delayable_from_work(work), WIFI_RETRY_DELAY);
}
static K_WORK_DELAYABLE_DEFINE(wifi_retry_work, wifi_retry_work_handler);

static void count_ssid(
	void *cb_arg,
	const char *ssid,
	size_t ssid_len
) {
	ARG_UNUSED(ssid);
	ARG_UNUSED(ssid_len);

	size_t *count = cb_arg;
	(*count)++;
}

static void event_handler(
	struct net_mgmt_event_callback *cb,
	uint64_t mgmt_event,
	struct net_if *iface
) {
	ARG_UNUSED(iface);

	if( mgmt_event == NET_EVENT_WIFI_CONNECT_RESULT ) {
		const struct wifi_status *status = cb->info;

		if( status->status ) {
			LOG_ERR("Wi-Fi connection failed: %d", status->status);
		} else {
			LOG_INF("Wi-Fi connected");
			k_work_cancel_delayable(&wifi_retry_work);
		}
	}
	if( mgmt_event == NET_EVENT_WIFI_DISCONNECT_RESULT ) {
		LOG_WRN("Wi-Fi disconnected, rejoining every %d s", CONFIG_APP_WIFI_RETRY_S);
		k_work_schedule(&wifi_retry_work, WIFI_RETRY_DELAY);
	}
	if( mgmt_event == NET_EVENT_IPV4_ADDR_ADD )
	{
		LOG_INF("Got an IPv4 address - proceed with MQTT");

		// release mqtt
		mqtt_node_net_ready();
	}
}

// -------- -------- -------- -------- --------

int main(void)
{
	// sensors first, they work with or without Wi-Fi
	if( pir_init() ) LOG_ERR("PIR init failed");
	if( tof_init() ) LOG_ERR("ToF init failed - PIR keeps running");

	struct net_if *iface = net_if_get_wifi_sta();

	if( iface == NULL ) {
		LOG_ERR("No Wi-Fi STA interface found");
		return 0;
	}

	net_mgmt_init_event_callback(
		&wifi_cb, 
		event_handler,
		NET_EVENT_WIFI_CONNECT_RESULT | NET_EVENT_WIFI_DISCONNECT_RESULT
	);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, event_handler, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	size_t cred_count = 0;
	wifi_credentials_for_each_ssid(count_ssid, &cred_count);

	if( cred_count == 0 ) {
		LOG_ERR("No stored Wi-Fi credential - add the gateway's AP over the shell:");
		LOG_INF("  wifi cred add -s fit-iot-gateway -k 0   and then reset");
		return 0;
	}

	// first attempt now, repeated until it works (cancelled once connected)
	k_work_schedule(&wifi_retry_work, K_NO_WAIT);

	return 0;
}
