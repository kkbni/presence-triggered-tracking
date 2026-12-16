#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_credentials.h>
#include <zephyr/logging/log.h>
#include <zephyr/zbus/zbus.h>

#include "mqtt_node.h"
#include "sensors.h"

LOG_MODULE_REGISTER(main);

// -------- WIFI CONNECTION MGMT --------

static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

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
		}
	}
	if( mgmt_event == NET_EVENT_IPV4_ADDR_ADD )
	{
		LOG_INF("Got an IPv4 address - proceed with MQTT");

		// release mqtt
		mqtt_node_net_ready();
	}
}

// -------- SENSOR LOG --------

ZBUS_MSG_SUBSCRIBER_DEFINE(sensor_log_sub);
ZBUS_CHAN_ADD_OBS(pir_chan, sensor_log_sub, 3);
ZBUS_CHAN_ADD_OBS(tof_chan, sensor_log_sub, 3);

static void sensor_log_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const struct zbus_channel *chan;
	// big enough for a message from either channel
	union {
		struct pir_msg pir;
		struct tof_msg tof;
	} msg;

	while( !zbus_sub_wait_msg(&sensor_log_sub, &chan, &msg, K_FOREVER) )
	{
		if( chan == &pir_chan ) {
			LOG_INF("pir: %s", msg.pir.motion ? "MOTION" : "clear");
		} else if( chan == &tof_chan ) {
			if( msg.tof.valid )
				LOG_INF("tof: %4u mm (period %u ms)", msg.tof.mm, msg.tof.period_ms);
			else
				LOG_INF("tof: out of range (period %u ms)", msg.tof.period_ms);
		}
	}
}

#define SENSOR_LOG_STACK_SIZE 1024
#define SENSOR_LOG_PRIORITY 7

K_THREAD_DEFINE(
	sensor_log_tid,
	SENSOR_LOG_STACK_SIZE,
	sensor_log_thread,
	NULL, NULL, NULL,
	SENSOR_LOG_PRIORITY, 0, 0
);

// -------- -------- -------- -------- --------

int main(void)
{
	// sensors first - they work with or without Wi-Fi
	if( pir_init() ) LOG_ERR("PIR init failed");
	if( tof_init() ) LOG_ERR("ToF init failed - PIR keeps running");

	struct net_if *iface = net_if_get_wifi_sta();

	if( iface == NULL ) {
		LOG_ERR("No Wi-Fi STA interface found");
		return 0;
	}

	net_mgmt_init_event_callback(&wifi_cb, event_handler, NET_EVENT_WIFI_CONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, event_handler, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	size_t cred_count = 0;
	wifi_credentials_for_each_ssid(count_ssid, &cred_count);

	if( cred_count == 0 ) {
		LOG_ERR("No stored Wi-Fi credential - add the gateway's AP over the shell:");
		LOG_INF("  wifi cred add -s fit-iot-gateway -k 0");
		return 0;
	}

	int rc = net_mgmt(NET_REQUEST_WIFI_CONNECT_STORED, iface, NULL, 0);

	if( rc ) {
		LOG_ERR("Wi-Fi connect request failed: %d", rc);
	}

	return 0;
}
