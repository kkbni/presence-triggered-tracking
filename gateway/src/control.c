/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Sensor A -> Sensor B: motion switches the node's ToF to the fast period,
 * HOLD_TIME without motion switches it back. Every command must be
 * confirmed by the node's ack, or it is sent again.
 */
#include <zephyr/kernel.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>

#include "control.h"

LOG_MODULE_REGISTER(control);

#define IDLE_MS CONFIG_APP_TOF_PERIOD_IDLE_MS
#define ACTIVE_MS CONFIG_APP_TOF_PERIOD_ACTIVE_MS
#define HOLD_TIME K_SECONDS(CONFIG_APP_HOLD_TIME_S)
#define ACK_TIMEOUT K_MSEC(CONFIG_APP_CMD_ACK_TIMEOUT_MS)

ZBUS_CHAN_DEFINE(pir_chan,
	struct pir_msg,
	NULL,
	NULL,
	ZBUS_OBSERVERS(control_lis),
	ZBUS_MSG_INIT(0)
);

ZBUS_CHAN_DEFINE(ack_chan,
	struct rate_ack,
	NULL,
	NULL,
	ZBUS_OBSERVERS(control_lis),
	ZBUS_MSG_INIT(0)
);

// observed by the local client, which sends it to the node
ZBUS_CHAN_DEFINE(cmd_chan,
	struct rate_cmd,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(0)
);

// -------- STATE --------

// used by the listener (local client thread) and both work items
// (system workqueue) - so always under this lock
static K_MUTEX_DEFINE(lock);

static bool motion;
static uint32_t desired_ms = IDLE_MS; // the node starts at the idle period
static struct rate_cmd pending;       // last command sent
static bool waiting_ack;
static uint32_t next_id = 1;
static int retries;

static void hold_work_handler(struct k_work *work);
static void retry_work_handler(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(hold_work, hold_work_handler);
static K_WORK_DELAYABLE_DEFINE(retry_work, retry_work_handler);

// -------- COMMANDS --------

// (re)sends the pending command and waits for its ack - lock held
static void publish_pending(void)
{
	LOG_INF("Command %u: period %u ms%s", pending.id, pending.period_ms,
		retries ? " (retry)" : "");

	int rc = zbus_chan_pub(&cmd_chan, &pending, K_MSEC(100));

	if( rc ) LOG_ERR("cmd_chan publish failed: %d", rc);

	k_work_reschedule(&retry_work, ACK_TIMEOUT);
}

// a new command, with a new id - lock held
static void send_cmd(uint32_t period_ms)
{
	desired_ms = period_ms;

	pending.id = next_id++;
	pending.period_ms = period_ms;
	retries = 0;
	waiting_ack = true;

	publish_pending();
}

static void retry_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&lock, K_FOREVER);

	// the ack may have arrived while this was already queued
	if( waiting_ack ) {
		if( retries < CONFIG_APP_CMD_MAX_RETRIES ) {
			retries++;
			publish_pending();
		} else {
			LOG_ERR("No ack for command %u after %d retries - is the node connected?",
				pending.id, retries);
			waiting_ack = false;
		}
	}

	k_mutex_unlock(&lock);
}

static void hold_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_mutex_lock(&lock, K_FOREVER);

	// motion may have come back while this was already queued
	if( !motion && desired_ms != IDLE_MS ) {
		LOG_INF("No motion for %d s", CONFIG_APP_HOLD_TIME_S);
		send_cmd(IDLE_MS);
	}

	k_mutex_unlock(&lock);
}

// -------- EVENTS --------

static void on_pir(const struct pir_msg *msg)
{
	bool was = motion;

	motion = msg->motion;

	if( motion ) {
		k_work_cancel_delayable(&hold_work);

		if( desired_ms != ACTIVE_MS ) {
			LOG_INF("Motion");
			send_cmd(ACTIVE_MS);
		}
	} else if( was ) {
		// motion just ended - slow down once HOLD_TIME passes without new motion
		k_work_schedule(&hold_work, HOLD_TIME);
	}
}

static void on_ack(const struct rate_ack *ack)
{
	if( !waiting_ack || ack->id != pending.id ) {
		LOG_WRN("Ignoring ack %u - not waiting for it", ack->id);
		return;
	}

	waiting_ack = false;
	k_work_cancel_delayable(&retry_work);

	LOG_INF("Node confirmed command %u: period %u ms", ack->id, ack->period_ms);
}

// runs in the publisher's thread (the local client) - short, never blocks long
static void control_listener(const struct zbus_channel *chan)
{
	k_mutex_lock(&lock, K_FOREVER);

	if( chan == &pir_chan ) on_pir(zbus_chan_const_msg(chan));
	else if( chan == &ack_chan ) on_ack(zbus_chan_const_msg(chan));

	k_mutex_unlock(&lock);
}

ZBUS_LISTENER_DEFINE(control_lis, control_listener);
