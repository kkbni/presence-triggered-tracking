/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Uplink: writes every node message to InfluxDB on the laptop over HTTP.
 * About a second of data goes into one request, each line with its own
 * timestamp. The clock comes from the date header of InfluxDB's answers,
 * so the laptop doesn't need internet. Only CONNECTED forwards anything.
 */
#include <zephyr/kernel.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/http/client.h>
#include <zephyr/settings/settings.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>
#include <zephyr/smf.h>

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "control.h"
#include "uplink.h"
#include "wifi.h"

LOG_MODULE_REGISTER(uplink);

#define NODE CONFIG_APP_NODE_ID
#define WRITE_URL "/api/v3/write_lp?db=" CONFIG_APP_INFLUX_DB "&precision=millisecond"

#define TOKEN_KEY "uplink/token"
#define TOKEN_MAX 128
#define HTTP_TIMEOUT_MS 3000
#define RETRY_DELAY K_SECONDS(CONFIG_APP_UPLINK_RETRY_S)
#define STA_RETRY_DELAY K_SECONDS(CONFIG_APP_STA_RETRY_S)
#define BODY_SIZE 1024
#define MAX_LINE_LEN 96

ZBUS_CHAN_DEFINE(uplink_state_chan,
	struct uplink_state_msg,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(.state = UPLINK_DISCONNECTED)
);

// -------- EVENTS --------

enum uplink_evt { EVT_NONE, EVT_NET_UP, EVT_NET_DOWN };

K_MSGQ_DEFINE(evt_q, sizeof(int), 8, 4);

// called from the net_mgmt callback, so it only queues the event
static void post_event(int evt)
{
	if( k_msgq_put(&evt_q, &evt, K_NO_WAIT) ) LOG_WRN("Uplink event queue full");
}

void uplink_net_up(void)
{
	post_event(EVT_NET_UP);
}

void uplink_net_down(void)
{
	post_event(EVT_NET_DOWN);
}

// -------- TOKEN --------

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


// -------- CLOCK --------

static int64_t clock_offset_ms; // epoch ms = uptime ms + offset

// the date header of the last response, e.g. "Wed, 16 Dec 2026 22:56:44 GMT"
static char date[32];
static size_t date_len;
static bool in_date;

static int on_header_field(struct http_parser *parser, const char *at, size_t length)
{
	ARG_UNUSED(parser);

	in_date = (length == 4 && strncasecmp(at, "date", 4) == 0);
	return 0;
}

// the value can arrive in more than one piece
static int on_header_value(struct http_parser *parser, const char *at, size_t length)
{
	ARG_UNUSED(parser);

	if( in_date ) {
		size_t n = MIN(length, sizeof(date) - 1 - date_len);

		memcpy(date + date_len, at, n);
		date_len += n;
		date[date_len] = '\0';
	}
	return 0;
}

static const struct http_parser_settings header_cb = {
	.on_header_field = on_header_field,
	.on_header_value = on_header_value,
};

// days since 1970-01-01 (days_from_civil by Howard Hinnant)
static int64_t days_from_civil(int y, int m, int d)
{
	y -= m <= 2;

	int era = y / 400;
	int yoe = y - era * 400;
	int doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

	return (int64_t)era * 146097 + doe - 719468;
}

// date header -> epoch seconds, -1 if it doesn't parse
static int64_t parse_date(const char *s)
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	char mon[4];
	int d, y, h, mi, sec;

	if( sscanf(s, "%*3s, %d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &sec) != 6 ) return -1;

	const char *p = strstr(months, mon);

	if( !p || (p - months) % 3 ) return -1;

	return days_from_civil(y, (p - months) / 3 + 1, d) * 86400 + h * 3600 + mi * 60 + sec;
}

// -------- FORWARDING QUEUE --------

enum fwd_kind { FWD_PIR, FWD_TOF, FWD_CMD, FWD_ACK, FWD_STATUS };

struct fwd_msg {
	int64_t uptime_ms; // when it reached the gateway
	uint32_t a, b, c;
	uint8_t kind;
};

// own queue, so a dead uplink can't hold up the node <-> gateway side
K_MSGQ_DEFINE(fwd_q, sizeof(struct fwd_msg), 64, 8);

static atomic_t forwarding; // on only in CONNECTED
static atomic_t written;
static atomic_t dropped;

// runs in the publisher's thread, so it never waits and drops data when the queue is full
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
	} else if( chan == &status_chan ) {
		const struct node_status *st = zbus_chan_const_msg(chan);

		m.kind = FWD_STATUS;
		m.a = st->online;
		m.b = st->period_ms;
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
ZBUS_CHAN_ADD_OBS(status_chan, fwd_lis, 4);

// e.g. "tof,node=fire1 mm=734i,valid=1i,period_ms=100i 1765...\n"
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
		case FWD_STATUS:
			n = snprintf(buf, size, "status,node=" NODE " online=%ui %lld\n", m->a, ts);
			break;
	}

	// skip a line that doesn't fit
	return (n > 0 && (size_t)n < size) ? n : 0;
}

// -------- HTTP --------

static int response_cb(struct http_response *rsp, enum http_final_call final, void *user_data)
{
	if( final == HTTP_DATA_FINAL ) *(int *)user_data = rsp->http_status_code;
	return 0;
}

// one request per connection, returns the HTTP status or a negative error
static int influx_request(
	enum http_method method, 
	const char *url, 
	const char *body,
	size_t len
) {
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

	// gives up after 3 s (CONFIG_NET_SOCKETS_CONNECT_TIMEOUT)
	if( zsock_connect(sock, (struct net_sockaddr *)&addr, sizeof(addr)) < 0 ) {
		LOG_ERR("Cannot connect to InfluxDB at %s:%d: %d", CONFIG_APP_INFLUX_HOST,
			CONFIG_APP_INFLUX_PORT, errno);
		zsock_close(sock);
		return -ECONNREFUSED;
	}

	int status = 0;

	date_len = 0;
	date[0] = '\0';

	struct http_request req = {
		.method = method,
		.url = url,
		.host = CONFIG_APP_INFLUX_HOST,
		.protocol = "HTTP/1.1",
		.header_fields = headers,
		.content_type_value = body ? "text/plain; charset=utf-8" : NULL,
		.payload = body,
		.payload_len = len,
		.response = response_cb,
		.http_cb = &header_cb,
		.recv_buf = recv_buf,
		.recv_buf_len = sizeof(recv_buf),
	};

	int rc = http_client_req(sock, &req, HTTP_TIMEOUT_MS, &status);

	zsock_close(sock);

	if( rc < 0 ) {
		LOG_ERR("HTTP request failed: %d", rc);
		return rc;
	}
	return status;
}

static void log_status(const char *what, int status)
{
	LOG_ERR("%s: InfluxDB returned HTTP %d%s", what, status,
		status == 401 ? " - wrong token (uplink token <token>)" :
		status == 404 ? " - does database '" CONFIG_APP_INFLUX_DB "' exist?" : "");
}

// 200 when InfluxDB is reachable and accepts the token, also sets the clock
static int influx_health(void)
{
	int status = influx_request(HTTP_GET, "/health", NULL, 0);
	int64_t now = k_uptime_get();

	if( status < 0 ) return status;
	if( status != 200 ) {
		log_status("Health check", status);
		return -EIO;
	}

	int64_t epoch_s = parse_date(date);

	if( epoch_s < 0 ) {
		LOG_ERR("No valid date header from InfluxDB: '%s'", date);
		return -EIO;
	}

	// the header has whole seconds, take the middle of that second
	clock_offset_ms = epoch_s * 1000 + 500 - now;
	LOG_INF("Clock set from InfluxDB: %s", date);
	return 0;
}

// writes up to BATCH_MS of data, returns 0 also when there was nothing
static int write_batch(void)
{
	static char body[BODY_SIZE];
	struct fwd_msg m;
	size_t len = 0;
	int lines = 0;

	// nothing to send, let the thread loop check for events
	if( k_msgq_get(&fwd_q, &m, K_MSEC(CONFIG_APP_UPLINK_BATCH_MS)) ) return 0;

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

	int status = influx_request(HTTP_POST, WRITE_URL, body, len);

	if( status < 0 ) return status;
	// 204 = stored
	if( status != 204 ) {
		log_status("Write", status);
		return -EIO;
	}

	atomic_add(&written, lines);
	return 0;
}

// -------- STATE MACHINE --------

enum uplink_sm_state { DISCONNECTED, CONNECTING, CONNECTED };

struct uplink_sm {
	struct smf_ctx ctx;

	int evt; // EVT_NONE when the wait timed out
	k_timeout_t wait; // how long the thread waits for an event in this state
};

static const struct smf_state uplink_states[];
static struct uplink_sm sm;

static void publish_state(enum uplink_state state)
{
	struct uplink_state_msg msg = { .state = state };

	int rc = zbus_chan_pub(&uplink_state_chan, &msg, K_MSEC(100));

	if( rc ) LOG_ERR("uplink_state_chan publish failed: %d", rc);
}

// -------- DISCONNECTED --------

static void disconnected_entry(void *obj)
{
	struct uplink_sm *s = obj;

	s->wait = STA_RETRY_DELAY;
	LOG_WRN("Uplink DISCONNECTED - the node <-> gateway side keeps working");
	publish_state(UPLINK_DISCONNECTED);
}

static enum smf_state_result disconnected_run(void *obj)
{
	struct uplink_sm *s = obj;

	if( s->evt == EVT_NET_UP ) {
		smf_set_state(SMF_CTX(s), &uplink_states[CONNECTING]);
	} else if( s->evt == EVT_NONE ) {
		// try to rejoin the hotspot
		wifi_sta_reconnect();
	}
	return SMF_EVENT_HANDLED;
}

// -------- CONNECTING --------

static void connecting_entry(void *obj)
{
	struct uplink_sm *s = obj;

	// first attempt right away
	s->wait = K_NO_WAIT;
	LOG_INF("Uplink CONNECTING to http://%s:%d", CONFIG_APP_INFLUX_HOST,
		CONFIG_APP_INFLUX_PORT);
	publish_state(UPLINK_CONNECTING);
}

static enum smf_state_result connecting_run(void *obj)
{
	struct uplink_sm *s = obj;

	if( s->evt == EVT_NET_DOWN ) {
		smf_set_state(SMF_CTX(s), &uplink_states[DISCONNECTED]);
		return SMF_EVENT_HANDLED;
	}

	// further attempts every RETRY_DELAY
	s->wait = RETRY_DELAY;

	if( !token[0] ) {
		LOG_WRN("No InfluxDB token - set it with: uplink token <token>");
		return SMF_EVENT_HANDLED;
	}
	if( influx_health() != 0 ) return SMF_EVENT_HANDLED;

	smf_set_state(SMF_CTX(s), &uplink_states[CONNECTED]);
	return SMF_EVENT_HANDLED;
}

// -------- CONNECTED --------

static void connected_entry(void *obj)
{
	struct uplink_sm *s = obj;

	// the batching itself paces the loop
	s->wait = K_NO_WAIT;
	atomic_set(&forwarding, 1);
	LOG_INF("Uplink CONNECTED - writing to database '%s'", CONFIG_APP_INFLUX_DB);
	publish_state(UPLINK_CONNECTED);
}

static enum smf_state_result connected_run(void *obj)
{
	struct uplink_sm *s = obj;

	if( s->evt == EVT_NET_DOWN ) {
		smf_set_state(SMF_CTX(s), &uplink_states[DISCONNECTED]);
	} else if( write_batch() != 0 ) {
		// InfluxDB stopped answering
		smf_set_state(SMF_CTX(s), &uplink_states[CONNECTING]);
	}
	return SMF_EVENT_HANDLED;
}

static void connected_exit(void *obj)
{
	ARG_UNUSED(obj);

	// data already queued is still sent later, with its original timestamps
	atomic_set(&forwarding, 0);
}

static const struct smf_state uplink_states[] = {
	[DISCONNECTED] = SMF_CREATE_STATE(disconnected_entry, disconnected_run, NULL, NULL, NULL),
	[CONNECTING] = SMF_CREATE_STATE(connecting_entry, connecting_run, NULL, NULL, NULL),
	[CONNECTED] = SMF_CREATE_STATE(connected_entry, connected_run, connected_exit, NULL, NULL),
};

// -------- -------- UPLINK THREAD -------- --------

#define UPLINK_STACK_SIZE 4096
#define UPLINK_PRIORITY 8

static void uplink_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	settings_subsys_init();
	settings_load_subtree_direct(TOKEN_KEY, token_load_cb, NULL);

	if( !token[0] ) LOG_WRN("No InfluxDB token - set it with: uplink token <token>");

	smf_set_initial(SMF_CTX(&sm), &uplink_states[DISCONNECTED]);

	while(1)
	{
		// EVT_NONE if nothing came within the state's wait time
		if( k_msgq_get(&evt_q, &sm.evt, sm.wait) ) sm.evt = EVT_NONE;

		smf_run_state(SMF_CTX(&sm));
	}
}

K_THREAD_DEFINE(
	uplink_tid,
	UPLINK_STACK_SIZE,
	uplink_thread,
	NULL, NULL, NULL,
	UPLINK_PRIORITY, 0, 0
);

// -------- SHELL (development build only) --------

#if defined(CONFIG_SHELL)

static const char *state_name(void)
{
	const struct smf_state *cur = SMF_CTX(&sm)->current;

	if( cur == &uplink_states[CONNECTED] ) return "CONNECTED";
	if( cur == &uplink_states[CONNECTING] ) return "CONNECTING";
	return "DISCONNECTED";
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

static int cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "State:    %s", state_name());
	shell_print(sh, "InfluxDB: http://%s:%d, database '%s'", CONFIG_APP_INFLUX_HOST,
		    CONFIG_APP_INFLUX_PORT, CONFIG_APP_INFLUX_DB);
	shell_print(sh, "Token:    %s", token[0] ? "set" : "NOT SET (uplink token <token>)");
	shell_print(sh, "Lines:    %ld written, %ld dropped", (long)atomic_get(&written),
		    (long)atomic_get(&dropped));
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(uplink_cmds,
	SHELL_CMD_ARG(token, NULL, "Set and save the InfluxDB token: uplink token <token>",
		      cmd_token, 2, 0),
	SHELL_CMD(show, NULL, "Show the uplink state and settings (never the token itself)",
		  cmd_show),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(uplink, &uplink_cmds, "Uplink to InfluxDB", NULL);

#endif
