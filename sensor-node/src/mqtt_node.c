#include <zephyr/kernel.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/sys/socket.h>
#include <zephyr/posix/poll.h>
#include <zephyr/posix/arpa/inet.h>
#include <zephyr/logging/log.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/data/json.h>
#include <stdio.h>
#include <string.h>

#include "mqtt_node.h"
#include "sensors.h"
#include "rate.h"

LOG_MODULE_REGISTER(mqtt_node);

#define BROKER_HOST CONFIG_APP_BROKER_HOST
#define BROKER_PORT CONFIG_APP_BROKER_PORT
#define CLIENT_ID CONFIG_APP_NODE_ID

#define TOPIC_PIR "tracking/" CONFIG_APP_NODE_ID "/pir"
#define TOPIC_TOF "tracking/" CONFIG_APP_NODE_ID "/tof"
#define TOPIC_CMD "tracking/" CONFIG_APP_NODE_ID "/cmd/tof_period"
#define TOPIC_ACK "tracking/" CONFIG_APP_NODE_ID "/ack/tof_period"
#define TOPIC_STATUS "tracking/" CONFIG_APP_NODE_ID "/status"
#define OFFLINE_MSG "{\"online\":0}"

#define BUF_SIZE 256
#define POLL_TIMEOUT_MS 20
#define CONNACK_TIMEOUT_MS 5000
#define RECONNECT_DELAY K_SECONDS(CONFIG_APP_MQTT_RETRY_S)

static uint8_t rx_buffer[BUF_SIZE];
static uint8_t tx_buffer[BUF_SIZE];
static struct mqtt_client client;
static struct sockaddr_storage broker;
static uint16_t msg_id;

// only touched in this thread (the event handler runs inside mqtt_input)
static bool connected;

static K_SEM_DEFINE(net_ready, 0, 1);

// readings waiting to be published, disabled while offline so they don't pile up
ZBUS_MSG_SUBSCRIBER_DEFINE_WITH_ENABLE(mqtt_sub, false);
ZBUS_CHAN_ADD_OBS(pir_chan, mqtt_sub, 3);
ZBUS_CHAN_ADD_OBS(tof_chan, mqtt_sub, 3);
ZBUS_CHAN_ADD_OBS(rate_ack_chan, mqtt_sub, 3);

// big enough for a message from any of those channels
union outgoing_msg {
	struct pir_msg pir;
	struct tof_msg tof;
	struct rate_ack ack;
};

void mqtt_node_net_ready(void)
{
	k_sem_give(&net_ready);
}

// -------- MQTT HELPERS --------

// QoS 1 needs a non-zero message id
static uint16_t next_msg_id(void)
{
	if( ++msg_id == 0 ) msg_id = 1;
	return msg_id;
}

static int publish(const char *topic, const char *payload, enum mqtt_qos qos)
{
	struct mqtt_publish_param param = {
		.message.topic.topic.utf8 = topic,
		.message.topic.topic.size = strlen(topic),
		.message.topic.qos = qos,
		.message.payload.data = (uint8_t *)payload,
		.message.payload.len = strlen(payload),
		.message_id = next_msg_id(),
	};

	int rc = mqtt_publish(&client, &param);

	if( rc != 0 ) {
		LOG_ERR("mqtt_publish to '%s' failed: %d", topic, rc);
		return rc;
	}
	return 0;
}

static int subscribe(void)
{
	struct mqtt_topic topic = {
		.topic = { .utf8 = TOPIC_CMD, .size = strlen(TOPIC_CMD) },
		.qos = MQTT_QOS_1_AT_LEAST_ONCE,
	};
	struct mqtt_subscription_list list = {
		.list = &topic,
		.list_count = 1,
		.message_id = next_msg_id(),
	};

	int rc = mqtt_subscribe(&client, &list);

	if( rc ) LOG_ERR("mqtt_subscribe to '%s' failed: %d", TOPIC_CMD, rc);
	return rc;
}

// tells the gateway the node's current rate, so it can resync after a reconnect
static int publish_status(void)
{
	struct rate_state state;
	char payload[64];

	zbus_chan_read(&rate_state_chan, &state, K_MSEC(100));

	snprintf(payload, sizeof(payload), "{\"online\":1,\"state\":\"%s\",\"period_ms\":%u}",
		state.modified ? "MODIFIED" : "NORMAL", state.period_ms);
	return publish(TOPIC_STATUS, payload, MQTT_QOS_1_AT_LEAST_ONCE);
}

// formats one outgoing message as JSON and publishes it
static int publish_outgoing(const struct zbus_channel *chan, const union outgoing_msg *msg)
{
	char payload[64];

	if( chan == &pir_chan ) 
	{
		snprintf(payload, sizeof(payload), "{\"motion\":%d}", msg->pir.motion);

		return publish(TOPIC_PIR, payload, MQTT_QOS_0_AT_MOST_ONCE);
	}
	if( chan == &tof_chan ) 
	{
		snprintf(payload, sizeof(payload), 
			"{\"mm\":%u,\"valid\":%d,\"period_ms\":%u}",
			msg->tof.mm, msg->tof.valid, msg->tof.period_ms);

		return publish(TOPIC_TOF, payload, MQTT_QOS_0_AT_MOST_ONCE);
	}
	if( chan == &rate_ack_chan ) 
	{
		snprintf(payload, sizeof(payload), 
			"{\"id\":%u,\"period_ms\":%u,\"state\":\"%s\"}",
			msg->ack.id, msg->ack.period_ms, msg->ack.modified ? "MODIFIED" : "NORMAL");

		// the gateway must get the confirmation
		return publish(TOPIC_ACK, payload, MQTT_QOS_1_AT_LEAST_ONCE);
	}
	return 0;
}

// publishes everything queued since the last call
static int publish_pending(void)
{
	const struct zbus_channel *chan;
	union outgoing_msg msg;

	while( !zbus_sub_wait_msg(&mqtt_sub, &chan, &msg, K_NO_WAIT) ) {
		int rc = publish_outgoing(chan, &msg);

		if( rc ) return rc;
	}
	return 0;
}

// throws away whatever queued up
static void drop_pending(void)
{
	const struct zbus_channel *chan;
	union outgoing_msg msg;

	while( !zbus_sub_wait_msg(&mqtt_sub, &chan, &msg, K_NO_WAIT) );
}

// -------- INCOMING COMMANDS --------

struct cmd_json {
	int32_t id;
	int32_t period_ms;
};

static const struct json_obj_descr cmd_descr[] = {
	JSON_OBJ_DESCR_PRIM(struct cmd_json, id, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(struct cmd_json, period_ms, JSON_TOK_NUMBER),
};

// reads the whole payload, a partly read one garbles the next packet
static int read_payload(struct mqtt_client *c, size_t len, char *buf, size_t size)
{
	if( len >= size ) {
		uint8_t junk[16];

		while( len > 0 ) {
			size_t n = MIN(len, sizeof(junk));

			if( mqtt_readall_publish_payload(c, junk, n) ) return -EIO;
			len -= n;
		}
		return -EMSGSIZE;
	}

	if( mqtt_readall_publish_payload(c, (uint8_t *)buf, len) ) return -EIO;
	buf[len] = '\0';
	return 0;
}

// parses a command and hands it to the rate state machine
static void handle_command(char *payload, size_t len)
{
	struct cmd_json cmd = {0};

	// returns a bitmask of the fields found, both are needed
	int64_t found = json_obj_parse(payload, len, cmd_descr, ARRAY_SIZE(cmd_descr), &cmd);

	if( found != BIT_MASK(ARRAY_SIZE(cmd_descr)) ) {
		LOG_WRN("Ignoring malformed command");
		return;
	}
	if( cmd.period_ms < TOF_PERIOD_MIN_MS || cmd.period_ms > TOF_PERIOD_MAX_MS ) {
		LOG_WRN("Ignoring command %d: period %d ms out of range", cmd.id, cmd.period_ms);
		return;
	}

	struct rate_cmd msg = {
		.id = cmd.id,
		.period_ms = cmd.period_ms,
	};

	int rc = zbus_chan_pub(&rate_cmd_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("rate_cmd_chan publish failed: %d", rc);
}

static void on_publish(struct mqtt_client *c, const struct mqtt_publish_param *p)
{
	char payload[64];
	int rc = read_payload(c, p->message.payload.len, payload, sizeof(payload));

	// QoS 1: confirm receipt, or the broker sends it again
	if( p->message.topic.qos == MQTT_QOS_1_AT_LEAST_ONCE ) {
		struct mqtt_puback_param ack = { .message_id = p->message_id };

		mqtt_publish_qos1_ack(c, &ack);
	}

	if( rc == -EMSGSIZE ) {
		LOG_WRN("Ignoring command: payload too long (%u B)", p->message.payload.len);
		return;
	}
	if( rc ) {
		LOG_ERR("Reading command payload failed: %d", rc);
		return;
	}

	handle_command(payload, p->message.payload.len);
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

		case MQTT_EVT_SUBACK:
			LOG_INF("Subscribed to '%s'", TOPIC_CMD);
			break;

		case MQTT_EVT_PUBLISH:
			// only TOPIC_CMD is subscribed
			on_publish(c, &evt->param.publish);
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
	// no stored session, so old commands aren't replayed after a reconnect
	client.clean_session = 1;

	// last will: the broker publishes it if the node disappears without
	// disconnecting (Wi-Fi gone, reset, crash)
	static struct mqtt_topic will_topic = {
		.topic = { .utf8 = TOPIC_STATUS, .size = sizeof(TOPIC_STATUS) - 1 },
		.qos = MQTT_QOS_1_AT_LEAST_ONCE,
	};
	static struct mqtt_utf8 will_message = {
		.utf8 = OFFLINE_MSG,
		.size = sizeof(OFFLINE_MSG) - 1,
	};

	client.will_topic = &will_topic;
	client.will_message = &will_message;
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

	if( subscribe() || publish_status() ) {
		mqtt_abort(&client);
		connected = false;
		return;
	}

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

		LOG_WRN("Reconnecting in %d s", CONFIG_APP_MQTT_RETRY_S);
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
