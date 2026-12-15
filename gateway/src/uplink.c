/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The broker library has no app-level "notify me when something is
 * published" hook, so this is what "the broker also subscribes" has
 * to mean in practice: an ordinary wolfMQTT *client*, in its own
 * thread, connecting to this same device's broker over loopback
 * exactly like any remote subscriber would.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/logging/log.h>

#include "wolfmqtt/mqtt_client.h"
#include "client_net.h"
#include "uplink.h"

LOG_MODULE_REGISTER(uplink);

#define BROKER_HOST    "127.0.0.1"
#define BROKER_PORT    1883
#define CLIENT_ID      "gateway-uplink"
#define CMD_TIMEOUT_MS 5000
#define KEEP_ALIVE_SEC 60

static MqttClient client;
static MqttNet net;
static byte tx_buf[256];
static byte rx_buf[256];

static void forward_reading(
	const char *topic, 
	word16 topic_len, 
	const byte *payload,
	word32 payload_len
) {
	/* The full solution forwards this to InfluxDB/Grafana over the
	 * STA/uplink interface here. This template just proves the
	 * mechanism: the gateway received, on its own broker, something
	 * a sensor node published to it.
	 */
	// printk, not LOG: LOG prints later from its own thread, and these
	// point into rx_buf, which the next message overwrites
	printk("uplink: received on '%.*s': %.*s\n", (int)topic_len, topic, (int)payload_len,
	       payload);
}

static int msg_cb(MqttClient *c, MqttMessage *msg, byte msg_new, byte msg_done)
{
	ARG_UNUSED(c);

	/* Sensor payloads are tiny - always one chunk. */
	if( msg_new && !msg_done ) {
		LOG_WRN("Dropped message bigger than rx_buf (%u B)", msg->total_len);
	}
	if( msg_new && msg_done ) {
		// topic_name points into rx_buf and is NOT null-terminated
		forward_reading(
			msg->topic_name, 
			msg->topic_name_len, 
			msg->buffer,
			msg->buffer_len
		);
	}
	return MQTT_CODE_SUCCESS;
}

// CONNECT + SUBSCRIBE on an already open socket
static int mqtt_session_open(void)
{
	MqttConnect mc = {0};
	MqttSubscribe sub = {0};
	MqttTopic topic = {0};
	int rc;

	mc.keep_alive_sec = KEEP_ALIVE_SEC;
	mc.clean_session = 1;
	mc.client_id = CLIENT_ID;

	rc = MqttClient_Connect(&client, &mc);
	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("CONNECT failed: %s (%d)", MqttClient_ReturnCodeToString(rc), rc);
		return rc;
	}

	topic.topic_filter = CONFIG_APP_UPLINK_TOPIC_FILTER;
	topic.qos = MQTT_QOS_0;
	// MQTT requires a non-zero packet id on SUBSCRIBE
	sub.packet_id = 1;
	sub.topic_count = 1;
	sub.topics = &topic;

	rc = MqttClient_Subscribe(&client, &sub);
	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("SUBSCRIBE failed: %s (%d)", MqttClient_ReturnCodeToString(rc), rc);
		return rc;
	}

	LOG_INF("Subscribed to '%s' on our own broker", CONFIG_APP_UPLINK_TOPIC_FILTER);

	return MQTT_CODE_SUCCESS;
}

static int uplink_connect_once(void)
{
	int rc;

	client_net_init(&net);

	rc = MqttClient_Init(
		&client, &net, msg_cb, 
		tx_buf, sizeof(tx_buf), 
		rx_buf, sizeof(rx_buf), 
		CMD_TIMEOUT_MS
	);
	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("Client init failed: %s (%d)", MqttClient_ReturnCodeToString(rc), rc);
		return rc;
	}

	rc = MqttClient_NetConnect(
		&client, 
		BROKER_HOST, BROKER_PORT, 
		CMD_TIMEOUT_MS, 0, NULL
	);
	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("Socket connect failed: %s (%d)", MqttClient_ReturnCodeToString(rc), rc);
		return rc;
	}

	rc = mqtt_session_open();
	if( rc != MQTT_CODE_SUCCESS ) {
		// close the socket, or every retry leaks one
		MqttClient_NetDisconnect(&client);
	}
	return rc;
}

static void uplink_thread(void *p1, void *p2, void *p3)
{
	int64_t next_ping;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* The broker (main.c, src/broker_net.c) runs on main's thread.
	 * It may not be listening in the first instant - retry the
	 * connect rather than trying to synchronize on it directly.
	 */
	while( uplink_connect_once() != MQTT_CODE_SUCCESS ) {
		LOG_WRN("Broker not reachable yet, retrying in 2 s");
		k_sleep(K_SECONDS(2));
	}

	next_ping = k_uptime_get() + (KEEP_ALIVE_SEC / 2) * MSEC_PER_SEC;

	while(true) {
		int rc = MqttClient_WaitMessage(&client, 1000);

		if( rc != MQTT_CODE_SUCCESS && rc != MQTT_CODE_ERROR_TIMEOUT ) {
			LOG_ERR("Connection lost: %s (%d), reconnecting",
				MqttClient_ReturnCodeToString(rc), rc);
			MqttClient_NetDisconnect(&client);

			while( uplink_connect_once() != MQTT_CODE_SUCCESS ) {
				k_sleep(K_SECONDS(2));
			}
			next_ping = k_uptime_get() + (KEEP_ALIVE_SEC / 2) * MSEC_PER_SEC;
			continue;
		}

		if( k_uptime_get() >= next_ping ) {
			rc = MqttClient_Ping(&client);
			if( rc != MQTT_CODE_SUCCESS ) {
				// the next WaitMessage fails too and triggers the reconnect
				LOG_WRN("Ping failed: %s (%d)", MqttClient_ReturnCodeToString(rc), rc);
			}
			next_ping = k_uptime_get() + (KEEP_ALIVE_SEC / 2) * MSEC_PER_SEC;
		}
	}
}

K_THREAD_DEFINE(uplink_tid, 4096, uplink_thread, NULL, NULL, NULL, 7, 0, 0);
