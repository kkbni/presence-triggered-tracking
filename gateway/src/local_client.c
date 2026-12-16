/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The broker library has no app-level "notify me when something is
 * published" hook, so this is what "the broker also subscribes" has
 * to mean in practice: an ordinary wolfMQTT *client*, in its own
 * thread, connecting to this same device's broker over loopback
 * exactly like any remote subscriber would.
 *
 * It also sends the control logic's commands to the node, through the
 * same broker.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/data/json.h>
#include <zephyr/logging/log.h>
#include <stdio.h>
#include <string.h>

#include "wolfmqtt/mqtt_client.h"
#include "client_net.h"
#include "control.h"
#include "local_client.h"

LOG_MODULE_REGISTER(local_client);

#define BROKER_HOST    "127.0.0.1"
#define BROKER_PORT    1883
#define CLIENT_ID      "gateway-local"
#define CMD_TIMEOUT_MS 5000
#define KEEP_ALIVE_SEC 60
// short, so commands go out right after the control logic queues them
#define WAIT_MS        50

#define TOPIC_PIR "tracking/" CONFIG_APP_NODE_ID "/pir"
#define TOPIC_TOF "tracking/" CONFIG_APP_NODE_ID "/tof"
#define TOPIC_ACK "tracking/" CONFIG_APP_NODE_ID "/ack/tof_period"
#define TOPIC_STATUS "tracking/" CONFIG_APP_NODE_ID "/status"
#define TOPIC_CMD "tracking/" CONFIG_APP_NODE_ID "/cmd/tof_period"

static MqttClient client;
static MqttNet net;
static byte tx_buf[256];
static byte rx_buf[256];
static word16 packet_id;

// published only by this client
ZBUS_CHAN_DEFINE(tof_chan,
	struct tof_msg,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(0)
);

// commands from the control logic, waiting to be sent
ZBUS_MSG_SUBSCRIBER_DEFINE(cmd_sub);
ZBUS_CHAN_ADD_OBS(cmd_chan, cmd_sub, 3);

// SUBSCRIBE and QoS 1 PUBLISH need a non-zero packet id
static word16 next_packet_id(void)
{
	if( ++packet_id == 0 ) packet_id = 1;
	return packet_id;
}

// -------- INCOMING --------

// {"motion":1}
struct pir_json {
	int32_t motion;
};

static const struct json_obj_descr pir_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct pir_json, motion, JSON_TOK_NUMBER),
};

// {"mm":734,"valid":1,"period_ms":100}
struct tof_json {
	int32_t mm;
	int32_t valid;
	int32_t period_ms;
};

static const struct json_obj_descr tof_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct tof_json, mm, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct tof_json, valid, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct tof_json, period_ms, JSON_TOK_NUMBER),
};

// {"id":17,"period_ms":100,"state":"MODIFIED"}, "state" is ignored
struct ack_json {
	int32_t id;
	int32_t period_ms;
};

static const struct json_obj_descr ack_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct ack_json, id, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct ack_json, period_ms, JSON_TOK_NUMBER),
};

// {"online":1,"state":"MODIFIED","period_ms":100} or {"online":0}
struct status_json {
	int32_t online;
	int32_t period_ms;
};

static const struct json_obj_descr status_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct status_json, online, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct status_json, period_ms, JSON_TOK_NUMBER),
};

static bool topic_is(const char *topic, word16 len, const char *expected)
{
	return len == strlen(expected) && memcmp(topic, expected, len) == 0;
}

static void handle_pir(char *payload, size_t len)
{
	struct pir_json pir = {0};

	if( json_obj_parse(payload, len, pir_descr, ARRAY_SIZE(pir_descr), &pir) != 1 ) {
		LOG_WRN("Ignoring malformed PIR message");
		return;
	}

	struct pir_msg msg = { .motion = pir.motion != 0 };

	// the control logic runs right here, as a listener of pir_chan
	int rc = zbus_chan_pub(&pir_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("pir_chan publish failed: %d", rc);
}

static void handle_tof(char *payload, size_t len)
{
	struct tof_json tof = {0};

	if( json_obj_parse(payload, len, tof_descr, ARRAY_SIZE(tof_descr), &tof) !=
	    BIT_MASK(ARRAY_SIZE(tof_descr)) ) {
		LOG_WRN("Ignoring malformed ToF message");
		return;
	}

	struct tof_msg msg = {
		.mm = tof.mm,
		.valid = tof.valid != 0,
		.period_ms = tof.period_ms,
	};

	int rc = zbus_chan_pub(&tof_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("tof_chan publish failed: %d", rc);
}

static void handle_ack(char *payload, size_t len)
{
	struct ack_json ack = {0};

	// returns a bitmask of the fields found, both are needed
	if( json_obj_parse(payload, len, ack_descr, ARRAY_SIZE(ack_descr), &ack) !=
	    BIT_MASK(ARRAY_SIZE(ack_descr)) ) {
		LOG_WRN("Ignoring malformed ack");
		return;
	}

	struct rate_ack msg = {
		.id = ack.id,
		.period_ms = ack.period_ms,
	};

	int rc = zbus_chan_pub(&ack_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("ack_chan publish failed: %d", rc);
}

static void handle_status(char *payload, size_t len)
{
	struct status_json status = {0};

	// "online" is needed, "period_ms" only comes with online = 1
	int64_t found = json_obj_parse(payload, len, status_descr, ARRAY_SIZE(status_descr),
				       &status);

	if( found < 0 || !(found & BIT(0)) ) {
		LOG_WRN("Ignoring malformed status");
		return;
	}

	struct node_status msg = {
		.online = status.online != 0,
		.period_ms = status.period_ms,
	};

	int rc = zbus_chan_pub(&status_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("status_chan publish failed: %d", rc);
}

static void on_message(const char *topic, word16 topic_len, const byte *payload,
		       word32 payload_len)
{
	// printk because LOG prints later, when rx_buf may hold the next message
	if( IS_ENABLED(CONFIG_APP_PRINT_MESSAGES) )
		printk("local: received on '%.*s': %.*s\n", (int)topic_len, topic,
		       (int)payload_len, payload);

	// the JSON parser needs its own writable, null-terminated copy
	char buf[64];

	if( payload_len >= sizeof(buf) ) return;
	memcpy(buf, payload, payload_len);
	buf[payload_len] = '\0';

	if( topic_is(topic, topic_len, TOPIC_PIR) ) handle_pir(buf, payload_len);
	else if( topic_is(topic, topic_len, TOPIC_TOF) ) handle_tof(buf, payload_len);
	else if( topic_is(topic, topic_len, TOPIC_ACK) ) handle_ack(buf, payload_len);
	else if( topic_is(topic, topic_len, TOPIC_STATUS) ) handle_status(buf, payload_len);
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
		on_message(
			msg->topic_name,
			msg->topic_name_len,
			msg->buffer,
			msg->buffer_len
		);
	}
	return MQTT_CODE_SUCCESS;
}

// -------- OUTGOING --------

static int publish_cmd(const struct rate_cmd *cmd)
{
	char payload[48];
	MqttPublish pub = {0};

	snprintf(payload, sizeof(payload), "{\"id\":%u,\"period_ms\":%u}", cmd->id,
		 cmd->period_ms);

	pub.topic_name = TOPIC_CMD;
	// QoS 1, so the broker confirms it
	pub.qos = MQTT_QOS_1;
	pub.packet_id = next_packet_id();
	pub.buffer = (byte *)payload;
	pub.total_len = strlen(payload);

	int rc = MqttClient_Publish(&client, &pub);

	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("Publishing command %u failed: %s (%d)", cmd->id,
			MqttClient_ReturnCodeToString(rc), rc);
	}
	return rc;
}

// sends every command queued since the last call
static void publish_pending_cmds(void)
{
	const struct zbus_channel *chan;
	struct rate_cmd cmd;

	while( !zbus_sub_wait_msg(&cmd_sub, &chan, &cmd, K_NO_WAIT) ) {
		// a failure is retried by the control logic (no ack -> resend)
		publish_cmd(&cmd);
	}
}

// -------- CONNECTION --------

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

	topic.topic_filter = CONFIG_APP_LOCAL_TOPIC_FILTER;
	topic.qos = MQTT_QOS_0;
	sub.packet_id = next_packet_id();
	sub.topic_count = 1;
	sub.topics = &topic;

	rc = MqttClient_Subscribe(&client, &sub);
	if( rc != MQTT_CODE_SUCCESS ) {
		LOG_ERR("SUBSCRIBE failed: %s (%d)", MqttClient_ReturnCodeToString(rc), rc);
		return rc;
	}

	LOG_INF("Subscribed to '%s' on our own broker", CONFIG_APP_LOCAL_TOPIC_FILTER);

	return MQTT_CODE_SUCCESS;
}

static int connect_once(void)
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

// -------- -------- LOCAL CLIENT THREAD -------- --------

#define LOCAL_CLIENT_STACK_SIZE 4096
#define LOCAL_CLIENT_PRIORITY 7

static void local_client_thread(void *p1, void *p2, void *p3)
{
	int64_t next_ping;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* The broker (main.c, src/broker_net.c) runs on main's thread.
	 * It may not be listening in the first instant - retry the
	 * connect rather than trying to synchronize on it directly.
	 */
	while( connect_once() != MQTT_CODE_SUCCESS ) {
		LOG_WRN("Broker not reachable yet, retrying in 2 s");
		k_sleep(K_SECONDS(2));
	}

	next_ping = k_uptime_get() + (KEEP_ALIVE_SEC / 2) * MSEC_PER_SEC;

	while(true) {
		int rc = MqttClient_WaitMessage(&client, WAIT_MS);

		if( rc != MQTT_CODE_SUCCESS && rc != MQTT_CODE_ERROR_TIMEOUT ) {
			LOG_ERR("Connection lost: %s (%d), reconnecting",
				MqttClient_ReturnCodeToString(rc), rc);
			MqttClient_NetDisconnect(&client);

			while( connect_once() != MQTT_CODE_SUCCESS ) {
				k_sleep(K_SECONDS(2));
			}
			next_ping = k_uptime_get() + (KEEP_ALIVE_SEC / 2) * MSEC_PER_SEC;
			continue;
		}

		publish_pending_cmds();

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

K_THREAD_DEFINE(
	local_client_tid,
	LOCAL_CLIENT_STACK_SIZE,
	local_client_thread,
	NULL, NULL, NULL,
	LOCAL_CLIENT_PRIORITY, 0, 0
);
