/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIFI_H
#define WIFI_H

/* Enables the AP (sensor-side network) unconditionally - doesn't wait
 * on anything, doesn't need a stored credential.
 */
int wifi_ap_enable(void);

/* Starts the STA (uplink) connect using whatever credential was
 * provisioned over the shell with `wifi cred add`.
 * Non-blocking: the result arrives later via
 * net_mgmt events.
 */
int wifi_sta_connect(void);

/* Same, but quiet for retrying while the uplink is down. */
int wifi_sta_reconnect(void);

#endif
