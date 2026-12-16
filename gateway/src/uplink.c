/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Uplink: writes every node message to InfluxDB on the laptop, over the
 * STA Wi-Fi - HTTP POST of line protocol, about a second of data per
 * request. Timestamps come from SNTP, so 10 Hz samples that arrive in the
 * same request don't overwrite each other.
 */
#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/sntp.h>
#include <zephyr/net/http/client.h>
#include <zephyr/settings/settings.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>
#include <stdio.h>
#include <string.h>

#include "control.h"
#include "uplink.h"

LOG_MODULE_REGISTER(uplink);

#define NODE CONFIG_APP_NODE_ID
#define WRITE_URL "/api/v3/write_lp?db=" CONFIG_APP_INFLUX_DB "&precision=millisecond"

#define TOKEN_KEY "uplink/token"
#define TOKEN_MAX 128
#define HTTP_TIMEOUT_MS 3000
#define SNTP_TIMEOUT_MS 3000
#define RETRY_DELAY K_SECONDS(5)
#define BODY_SIZE 1024
#define MAX_LINE_LEN 96

static K_SEM_DEFINE(net_up, 0, 1);

void uplink_net_up(void)
{
	k_sem_give(&net_up);
}

// -------- TOKEN (Settings + shell) --------

// written by the shell thread, read by the uplink thread
static K_MUTEX_DEFINE(token_lock);
static char token[TOKEN_MAX];

static int token_load_cb(
	const char *key,
	size_t len,
	settings_read_cb read_cb,
	void *cb_arg,
	void *param
) {
	ARG_UNUSED(param);

	if( settings_name_next(key, NULL) != 0 ) return 0;

	ssize_t n = read_cb(cb_arg, token, MIN(len, sizeof(token) - 1));

	if( n > 0 ) token[n] = '\0';
	return 0;
}

static int cmd_token(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	size_t len = strlen(argv[1]);

	if( len >= TOKEN_MAX ) {
		shell_error(sh, "Token too long (max %d characters)", TOKEN_MAX - 1);
		return -EINVAL;
	}

	k_mutex_lock(&token_lock, K_FOREVER);
	strcpy(token, argv[1]);
	k_mutex_unlock(&token_lock);

	int rc = settings_save_one(TOKEN_KEY, argv[1], len);

	if( rc ) {
		shell_error(sh, "Saving the token failed: %d", rc);
		return rc;
	}
	shell_print(sh, "Token saved");
	return 0;
}

// -------- CLOCK (SNTP) --------

static int64_t clock_offset_ms; // epoch ms = uptime ms + offset
static atomic_t clock_synced;

static int sync_clock(void)
{
	struct sntp_time t;
	int rc = sntp_simple(CONFIG_APP_SNTP_SERVER, SNTP_TIMEOUT_MS, &t);

	if( rc ) {
		LOG_WRN("SNTP via %s failed: %d", CONFIG_APP_SNTP_SERVER, rc);
		return rc;
	}

	// fraction is 1/2^32 s
	int64_t epoch_ms = (int64_t)t.seconds * 1000 + (((uint64_t)t.fraction * 1000) >> 32);

	clock_offset_ms = epoch_ms - k_uptime_get();
	atomic_set(&clock_synced, 1);

	LOG_INF("Clock synced over SNTP");
	return 0;
}

// -------- FORWARDING QUEUE --------

enum fwd_kind { FWD_PIR, FWD_TOF, FWD_CMD, FWD_ACK };

struct fwd_msg {
	int64_t uptime_ms; // when it reached the gateway
	uint32_t a, b, c;
	uint8_t kind;
};

// own bounded queue: a slow or dead uplink never takes buffers
// from the node <-> gateway path (M1)
K_MSGQ_DEFINE(fwd_q, sizeof(struct fwd_msg), 64, 8);

static atomic_t forwarding; // only queue once there is somewhere to send it
static atomic_t written;
static atomic_t dropped;

// runs in the publisher's thread - never blocks, drops when the queue is full
static void fwd_listener(const struct zbus_channel *chan)
{
	if( !atomic_get(&forwarding) ) return;

	struct fwd_msg m = { .uptime_ms = k_uptime_get() };

	if( chan == &pir_chan ) {
		const struct pir_msg *p = zbus_chan_const_msg(chan);

		m.kind = FWD_PIR;
		m.a = p->motion;
	} else if( chan == &tof_chan ) {
		const struct tof_msg *t = zbus_chan_const_msg(chan);

		m.kind = FWD_TOF;
		m.a = t->mm;
		m.b = t->valid;
		m.c = t->period_ms;
	} else if( chan == &cmd_chan ) {
		const struct rate_cmd *c = zbus_chan_const_msg(chan);

		m.kind = FWD_CMD;
		m.a = c->id;
		m.b = c->period_ms;
	} else if( chan == &ack_chan ) {
		const struct rate_ack *a = zbus_chan_const_msg(chan);

		m.kind = FWD_ACK;
		m.a = a->id;
		m.b = a->period_ms;
	} else {
		return;
	}

	if( k_msgq_put(&fwd_q, &m, K_NO_WAIT) ) atomic_inc(&dropped);
}

ZBUS_LISTENER_DEFINE(fwd_lis, fwd_listener);
ZBUS_CHAN_ADD_OBS(pir_chan, fwd_lis, 4);
ZBUS_CHAN_ADD_OBS(tof_chan, fwd_lis, 4);
ZBUS_CHAN_ADD_OBS(cmd_chan, fwd_lis, 4);
ZBUS_CHAN_ADD_OBS(ack_chan, fwd_lis, 4);

// one line of line protocol, e.g. "tof,node=fire1 mm=734i,valid=1i,period_ms=100i 1765...\n"
static int format_line(char *buf, size_t size, const struct fwd_msg *m)
{
	long long ts = m->uptime_ms + clock_offset_ms;
	int n = 0;

	switch( m->kind )
	{
		case FWD_PIR:
			n = snprintf(buf, size, "pir,node=" NODE " motion=%ui %lld\n", m->a, ts);
			break;
		case FWD_TOF:
			n = snprintf(buf, size, "tof,node=" NODE " mm=%ui,valid=%ui,period_ms=%ui %lld\n",
				m->a, m->b, m->c, ts);
			break;
		case FWD_CMD:
			n = snprintf(buf, size, "cmd,node=" NODE " id=%ui,period_ms=%ui %lld\n",
				m->a, m->b, ts);
			break;
		case FWD_ACK:
			n = snprintf(buf, size, "ack,node=" NODE " id=%ui,period_ms=%ui %lld\n",
				m->a, m->b, ts);
			break;
	}

	// didn't fit - skip the line rather than send half of it
	return (n > 0 && (size_t)n < size) ? n : 0;
}

// -------- HTTP --------

static int response_cb(struct http_response *rsp, enum http_final_call final, void *user_data)
{
	if( final == HTTP_DATA_FINAL ) *(int *)user_data = rsp->http_status_code;
	return 0;
}

static int influx_write(const char *body, size_t len)
{
	static uint8_t recv_buf[256];
	char auth[TOKEN_MAX + 32];

	k_mutex_lock(&token_lock, K_FOREVER);
	snprintf(auth, sizeof(auth), "Authorization: Bearer %s\r\n", token);
	k_mutex_unlock(&token_lock);

	const char *headers[] = { auth, NULL };

	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_APP_INFLUX_PORT),
	};

	if( zsock_inet_pton(NET_AF_INET, CONFIG_APP_INFLUX_HOST, &addr.sin_addr) != 1 ) {
		LOG_ERR("Invalid InfluxDB address: %s", CONFIG_APP_INFLUX_HOST);
		return -EINVAL;
	}

	int sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);

	if( sock < 0 ) {
		LOG_ERR("socket() failed: %d", errno);
		return -errno;
	}

	// a fresh connection per request - simple, and nothing to keep alive
	if( zsock_connect(sock, (struct net_sockaddr *)&addr, sizeof(addr)) < 0 ) {
		LOG_ERR("Cannot connect to InfluxDB at %s:%d: %d", CONFIG_APP_INFLUX_HOST,
			CONFIG_APP_INFLUX_PORT, errno);
		zsock_close(sock);
		return -ECONNREFUSED;
	}

	int status = 0;
	struct http_request req = {
		.method = HTTP_POST,
		.url = WRITE_URL,
		.host = CONFIG_APP_INFLUX_HOST,
		.protocol = "HTTP/1.1",
		.header_fields = headers,
		.content_type_value = "text/plain; charset=utf-8",
		.payload = body,
		.payload_len = len,
		.response = response_cb,
		.recv_buf = recv_buf,
		.recv_buf_len = sizeof(recv_buf),
	};

	int rc = http_client_req(sock, &req, HTTP_TIMEOUT_MS, &status);

	zsock_close(sock);

	if( rc < 0 ) {
		LOG_ERR("HTTP request failed: %d", rc);
		return rc;
	}
	// 204 = stored
	if( status != 204 ) {
		LOG_ERR("InfluxDB returned HTTP %d%s", status,
			status == 401 ? " - wrong token (uplink token <token>)" : "");
		return -EIO;
	}
	return 0;
}

// -------- -------- UPLINK THREAD -------- --------

#define UPLINK_STACK_SIZE 4096
#define UPLINK_PRIORITY 8

static void uplink_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	static char body[BODY_SIZE];

	settings_subsys_init();
	settings_load_subtree_direct(TOKEN_KEY, token_load_cb, NULL);

	if( !token[0] ) LOG_WRN("No InfluxDB token - set it with: uplink token <token>");

	// wait for the laptop hotspot
	k_sem_take(&net_up, K_FOREVER);

	while( sync_clock() != 0 ) k_sleep(RETRY_DELAY);

	atomic_set(&forwarding, 1);
	LOG_INF("Writing to InfluxDB at http://%s:%d, database '%s'", CONFIG_APP_INFLUX_HOST,
		CONFIG_APP_INFLUX_PORT, CONFIG_APP_INFLUX_DB);

	while(1)
	{
		struct fwd_msg m;
		size_t len = 0;
		int lines = 0;

		k_msgq_get(&fwd_q, &m, K_FOREVER);
		len += format_line(body + len, sizeof(body) - len, &m);
		lines++;

		// whatever arrives in the next BATCH_MS goes into the same request
		int64_t deadline = k_uptime_get() + CONFIG_APP_UPLINK_BATCH_MS;

		while( len < sizeof(body) - MAX_LINE_LEN ) {
			int64_t left = deadline - k_uptime_get();

			if( left <= 0 || k_msgq_get(&fwd_q, &m, K_MSEC(left)) ) break;

			len += format_line(body + len, sizeof(body) - len, &m);
			lines++;
		}

		if( !token[0] ) {
			LOG_WRN("No InfluxDB token - dropping %d lines (uplink token <token>)", lines);
			continue;
		}

		if( influx_write(body, len) == 0 ) atomic_add(&written, lines);
	}
}

K_THREAD_DEFINE(
	uplink_tid,
	UPLINK_STACK_SIZE,
	uplink_thread,
	NULL, NULL, NULL,
	UPLINK_PRIORITY, 0, 0
);

// -------- SHELL --------

static int cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "InfluxDB: http://%s:%d, database '%s'", CONFIG_APP_INFLUX_HOST,
		    CONFIG_APP_INFLUX_PORT, CONFIG_APP_INFLUX_DB);
	shell_print(sh, "Token:    %s", token[0] ? "set" : "NOT SET (uplink token <token>)");
	shell_print(sh, "Clock:    %s", atomic_get(&clock_synced) ? "synced" : "not synced yet");
	shell_print(sh, "Lines:    %ld written, %ld dropped", (long)atomic_get(&written),
		    (long)atomic_get(&dropped));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(uplink_cmds,
	SHELL_CMD_ARG(token, NULL, "Set and save the InfluxDB token: uplink token <token>",
		      cmd_token, 2, 0),
	SHELL_CMD(show, NULL, "Show the uplink settings (never the token itself)", cmd_show),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(uplink, &uplink_cmds, "Uplink to InfluxDB", NULL);
