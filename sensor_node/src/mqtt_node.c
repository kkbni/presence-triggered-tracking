#include <zephyr/kernel.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/sys/socket.h>
#include <zephyr/posix/poll.h>
#include <zephyr/posix/arpa/inet.h>
#include <zephyr/logging/log.h>
#include <zephyr/zbus/zbus.h>
#include <stdio.h>
#include <string.h>

#include "mqtt_node.h"
#include "sensors.h"

LOG_MODULE_REGISTER(mqtt_node);

#define BROKER_HOST CONFIG_APP_BROKER_HOST
#define BROKER_PORT CONFIG_APP_BROKER_PORT
#define CLIENT_ID CONFIG_APP_NODE_ID

#define TOPIC_PIR "tracking/" CONFIG_APP_NODE_ID "/pir"
#define TOPIC_TOF "tracking/" CONFIG_APP_NODE_ID "/tof"

#define BUF_SIZE 256
#define POLL_TIMEOUT_MS 20
#define CONNACK_TIMEOUT_MS 5000
#define RECONNECT_DELAY K_SECONDS(2)

static uint8_t rx_buffer[BUF_SIZE];
static uint8_t tx_buffer[BUF_SIZE];
static struct mqtt_client client;
static struct sockaddr_storage broker;
static uint16_t msg_id = 1;

// set and cleared by the event handler, which runs inside mqtt_input()
// on this same thread - no locking needed
static bool connected;

static K_SEM_DEFINE(net_ready, 0, 1);

// sensor readings waiting to be published
// disabled while offline,
// so they don't pile up and block the sensors once the buffers run out
ZBUS_MSG_SUBSCRIBER_DEFINE_WITH_ENABLE(mqtt_sub, false);
ZBUS_CHAN_ADD_OBS(pir_chan, mqtt_sub, 3);
ZBUS_CHAN_ADD_OBS(tof_chan, mqtt_sub, 3);

// big enough for a message from either channel
union sensor_msg {
	struct pir_msg pir;
	struct tof_msg tof;
};

void mqtt_node_net_ready(void)
{
	k_sem_give(&net_ready);
}

// -------- MQTT HELPERS --------

static int publish(const char *topic, const char *payload)
{
	struct mqtt_publish_param param = {
		.message.topic.topic.utf8 = topic,
		.message.topic.topic.size = strlen(topic),
		.message.topic.qos = MQTT_QOS_0_AT_MOST_ONCE,
		.message.payload.data = (uint8_t *)payload,
		.message.payload.len = strlen(payload),
		.message_id = msg_id++,
	};

	int rc = mqtt_publish(&client, &param);

	if( rc != 0 ) {
		LOG_ERR("mqtt_publish to '%s' failed: %d", topic, rc);
		return rc;
	}
	return 0;
}

// formats one sensor reading as JSON and publishes it
static int publish_reading(const struct zbus_channel *chan, const union sensor_msg *msg)
{
	char payload[64];

	if( chan == &pir_chan ) {
		snprintf(payload, sizeof(payload), "{\"motion\":%d}", msg->pir.motion);
		return publish(TOPIC_PIR, payload);
	}
	if( chan == &tof_chan ) {
		snprintf(payload, sizeof(payload), "{\"mm\":%u,\"valid\":%d,\"period_ms\":%u}",
			msg->tof.mm, msg->tof.valid, msg->tof.period_ms);
		return publish(TOPIC_TOF, payload);
	}
	return 0;
}

// publishes everything the sensors sent since the last call
static int publish_pending(void)
{
	const struct zbus_channel *chan;
	union sensor_msg msg;

	while( !zbus_sub_wait_msg(&mqtt_sub, &chan, &msg, K_NO_WAIT) ) {
		int rc = publish_reading(chan, &msg);

		if( rc ) return rc;
	}
	return 0;
}

// throws away whatever queued up
static void drop_pending(void)
{
	const struct zbus_channel *chan;
	union sensor_msg msg;

	while( !zbus_sub_wait_msg(&mqtt_sub, &chan, &msg, K_NO_WAIT) );
}

// -------- MQTT EVENT HANDLER --------

static void mqtt_event_handler(
	struct mqtt_client *const c,
	const struct mqtt_evt *evt
) {
	switch( evt->type )
	{
		case MQTT_EVT_CONNACK:
			if( evt->result != 0 ) {
				LOG_ERR("Broker refused the connection: %d", evt->result);
				break;
			}
			connected = true;
			LOG_INF("MQTT connected to %s:%d as '%s'", BROKER_HOST, BROKER_PORT, CLIENT_ID);
			break;

		case MQTT_EVT_DISCONNECT:
			connected = false;
			LOG_WRN("MQTT disconnected: %d", evt->result);
			break;

		default:
			break;
	}
}

// -------- -------- CONNECTION -------- --------

static int broker_init(void)
{
	struct sockaddr_in *broker4 = (struct sockaddr_in *)&broker;

	broker4->sin_family = AF_INET;
	broker4->sin_port = htons(BROKER_PORT);
	return inet_pton(AF_INET, BROKER_HOST, &broker4->sin_addr);
}

static void client_init(void)
{
	mqtt_client_init(&client);
	client.broker = &broker;
	client.evt_cb = mqtt_event_handler;
	client.client_id.utf8 = CLIENT_ID;
	client.client_id.size = strlen(CLIENT_ID);
	client.protocol_version = MQTT_VERSION_3_1_1;
	client.rx_buf = rx_buffer;
	client.rx_buf_size = sizeof(rx_buffer);
	client.tx_buf = tx_buffer;
	client.tx_buf_size = sizeof(tx_buffer);
	client.transport.type = MQTT_TRANSPORT_NON_SECURE;
	// no old session on the broker - stale queued commands are never replayed
	client.clean_session = 1;
}

// TCP connect + CONNECT, then wait for the broker's CONNACK
static int connect_once(void)
{
	client_init();

	int rc = mqtt_connect(&client);

	// mqtt_connect closes its own socket when it fails
	if( rc != 0 ) {
		LOG_ERR("mqtt_connect to %s:%d failed: %d", BROKER_HOST, BROKER_PORT, rc);
		return rc;
	}

	struct pollfd fds[1] = {
		{ .fd = client.transport.tcp.sock, .events = POLLIN },
	};

	if( poll(fds, 1, CONNACK_TIMEOUT_MS) <= 0 ) {
		LOG_ERR("No CONNACK from the broker");
		mqtt_abort(&client);
		return -ETIMEDOUT;
	}

	// CONNACK lands in mqtt_event_handler, which sets connected
	rc = mqtt_input(&client);
	if( rc != 0 || !connected ) {
		mqtt_abort(&client);
		return rc ? rc : -ECONNREFUSED;
	}
	return 0;
}

// runs until the connection drops
static void session(void)
{
	struct pollfd fds[1] = {
		{ .fd = client.transport.tcp.sock, .events = POLLIN },
	};

	zbus_obs_set_enable(&mqtt_sub, true);

	while( connected )
	{
		if( poll(fds, 1, POLL_TIMEOUT_MS) > 0 ) {
			// process anything received
			if( mqtt_input(&client) != 0 ) {
				LOG_ERR("MQTT connection lost");
				break;
			}
		}
		// keep alive
		mqtt_live(&client);

		if( publish_pending() != 0 ) break;
	}

	zbus_obs_set_enable(&mqtt_sub, false);
	drop_pending();

	mqtt_abort(&client);
	connected = false;
}

// -------- -------- MQTT THREAD -------- --------

#define MQTT_THREAD_STACK_SIZE 4096
#define MQTT_THREAD_PRIORITY 5

static void mqtt_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	// wait for the wifi connection
	k_sem_take(&net_ready, K_FOREVER);

	if( broker_init() != 1 ) {
		LOG_ERR("Invalid broker address: %s", BROKER_HOST);
		return;
	}

	while(1)
	{
		LOG_INF("Connecting to MQTT broker at %s:%d", BROKER_HOST, BROKER_PORT);

		if( connect_once() == 0 ) session();

		LOG_WRN("Reconnecting in 2 s");
		k_sleep(RECONNECT_DELAY);
	}
}

K_THREAD_DEFINE(
	mqtt_tid,
	MQTT_THREAD_STACK_SIZE,
	mqtt_thread,
	NULL, NULL, NULL,
	MQTT_THREAD_PRIORITY, 0, 0
);
