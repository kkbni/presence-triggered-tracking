/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef CONTROL_H
#define CONTROL_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/zbus/zbus.h>

// node -> gateway, parsed from tracking/<node>/pir
struct pir_msg {
	bool motion;
};

ZBUS_CHAN_DECLARE(pir_chan);

// node -> gateway, parsed from tracking/<node>/tof (only forwarded to InfluxDB)
struct tof_msg {
	uint16_t mm;
	bool valid;
	uint32_t period_ms;
};

ZBUS_CHAN_DECLARE(tof_chan);

// node -> gateway, parsed from tracking/<node>/ack/tof_period
struct rate_ack {
	uint32_t id;
	uint32_t period_ms;
};

ZBUS_CHAN_DECLARE(ack_chan);

// node -> gateway, parsed from tracking/<node>/status
// sent by the node on every connect, and by the broker as its last will
struct node_status {
	bool online;
	uint32_t period_ms; // only when online
};

ZBUS_CHAN_DECLARE(status_chan);

// gateway -> node, sent on tracking/<node>/cmd/tof_period
struct rate_cmd {
	uint32_t id;
	uint32_t period_ms;
};

ZBUS_CHAN_DECLARE(cmd_chan);

#endif
