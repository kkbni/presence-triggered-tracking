/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef UPLINK_H
#define UPLINK_H

#include <zephyr/zbus/zbus.h>

// the STA (laptop hotspot) came up / went down
void uplink_net_up(void);
void uplink_net_down(void);

// published on every state change (the LED shows it)
enum uplink_state {
	UPLINK_DISCONNECTED,
	UPLINK_CONNECTING,
	UPLINK_CONNECTED,
};

struct uplink_state_msg {
	enum uplink_state state;
};

ZBUS_CHAN_DECLARE(uplink_state_chan);

#endif
