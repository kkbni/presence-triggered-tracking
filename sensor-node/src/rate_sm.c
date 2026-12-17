#include <zephyr/kernel.h>
#include <zephyr/smf.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/logging/log.h>

#include "rate.h"
#include "sensors.h"

LOG_MODULE_REGISTER(rate_sm);

ZBUS_CHAN_DEFINE(rate_cmd_chan,
	struct rate_cmd,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(0)
);

ZBUS_CHAN_DEFINE(rate_ack_chan,
	struct rate_ack,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(0)
);

// holds the latest state, nobody needs to be notified
ZBUS_CHAN_DEFINE(rate_state_chan,
	struct rate_state,
	NULL,
	NULL,
	ZBUS_OBSERVERS_EMPTY,
	ZBUS_MSG_INIT(.period_ms = CONFIG_APP_TOF_PERIOD_IDLE_MS, .modified = false)
);

// gets every command in order, a plain subscriber could skip one
ZBUS_MSG_SUBSCRIBER_DEFINE(rate_sub);
ZBUS_CHAN_ADD_OBS(rate_cmd_chan, rate_sub, 3);

// -------- STATE MACHINE --------

enum rate_sm_state { NORMAL_RATE, MODIFIED_RATE };

struct rate_sm {
	struct smf_ctx ctx;

	struct rate_cmd cmd; // command being handled
	uint32_t period_ms;  // period currently applied
};

static const struct smf_state rate_states[];
static struct rate_sm sm;

// keeps the old period if the ToF refuses, so the ack tells the truth
static void apply_period(struct rate_sm *s, uint32_t period_ms, bool modified)
{
	int rc = tof_set_period(period_ms);

	if( rc ) {
		LOG_ERR("Couldn't set ToF period %u ms: %d", period_ms, rc);
		return;
	}
	s->period_ms = period_ms;

	struct rate_state state = {
		.period_ms = period_ms,
		.modified = modified,
	};

	rc = zbus_chan_pub(&rate_state_chan, &state, K_MSEC(100));
	if( rc ) LOG_ERR("rate_state_chan publish failed: %d", rc);
}

static void normal_entry(void *obj)
{
	struct rate_sm *s = obj;

	apply_period(s, CONFIG_APP_TOF_PERIOD_IDLE_MS, false);
	LOG_INF("-> NORMAL_RATE (%u ms)", s->period_ms);
}

static enum smf_state_result normal_run(void *obj)
{
	struct rate_sm *s = obj;

	if( s->cmd.period_ms != CONFIG_APP_TOF_PERIOD_IDLE_MS )
		smf_set_state(SMF_CTX(s), &rate_states[MODIFIED_RATE]);

	return SMF_EVENT_HANDLED;
}

static void modified_entry(void *obj)
{
	struct rate_sm *s = obj;

	apply_period(s, s->cmd.period_ms, true);
	LOG_INF("-> MODIFIED_RATE (%u ms)", s->period_ms);
}

static enum smf_state_result modified_run(void *obj)
{
	struct rate_sm *s = obj;

	if( s->cmd.period_ms == CONFIG_APP_TOF_PERIOD_IDLE_MS )
		smf_set_state(SMF_CTX(s), &rate_states[NORMAL_RATE]);
	// another fast period, re-enter so the entry action applies it
	else if( s->cmd.period_ms != s->period_ms )
		smf_set_state(SMF_CTX(s), &rate_states[MODIFIED_RATE]);

	return SMF_EVENT_HANDLED;
}

static const struct smf_state rate_states[] = {
	[NORMAL_RATE] = SMF_CREATE_STATE(normal_entry, normal_run, NULL, NULL, NULL),
	[MODIFIED_RATE] = SMF_CREATE_STATE(modified_entry, modified_run, NULL, NULL, NULL),
};

// confirms a command with what was actually applied
static void send_ack(void)
{
	struct rate_ack ack = {
		.id = sm.cmd.id,
		.period_ms = sm.period_ms,
		.modified = SMF_CTX(&sm)->current == &rate_states[MODIFIED_RATE],
	};

	int rc = zbus_chan_pub(&rate_ack_chan, &ack, K_MSEC(100));

	if( rc ) LOG_ERR("rate_ack_chan publish failed: %d", rc);
}

// -------- RATE THREAD --------

#define RATE_THREAD_STACK_SIZE 2048
#define RATE_THREAD_PRIORITY 6

static void rate_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const struct zbus_channel *chan;

	// runs NORMAL_RATE's entry action
	smf_set_initial(SMF_CTX(&sm), &rate_states[NORMAL_RATE]);

	while( !zbus_sub_wait_msg(&rate_sub, &chan, &sm.cmd, K_FOREVER) )
	{
		LOG_INF("Command %u: period %u ms", sm.cmd.id, sm.cmd.period_ms);

		// the current state's run action decides, it may switch state
		smf_run_state(SMF_CTX(&sm));

		// every command is confirmed, even a retry that changed nothing
		send_ack();
	}
}

K_THREAD_DEFINE(
	rate_tid,
	RATE_THREAD_STACK_SIZE,
	rate_thread,
	NULL, NULL, NULL,
	RATE_THREAD_PRIORITY, 0, 0
);
