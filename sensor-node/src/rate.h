#ifndef RATE_H
#define RATE_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/zbus/zbus.h>

// gateway -> node: new ToF sampling period
struct rate_cmd {
	uint32_t id;
	uint32_t period_ms;
};

ZBUS_CHAN_DECLARE(rate_cmd_chan);

// node -> gateway: the period actually applied
struct rate_ack {
	uint32_t id;
	uint32_t period_ms;

	bool modified; 
	// false = NORMAL_RATE
	// true = MODIFIED_RATE
};

ZBUS_CHAN_DECLARE(rate_ack_chan);

// the state right now, read by the MQTT thread for the status message
struct rate_state {
	uint32_t period_ms;
	bool modified;
};

ZBUS_CHAN_DECLARE(rate_state_chan);

#endif
