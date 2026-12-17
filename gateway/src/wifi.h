/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef WIFI_H
#define WIFI_H

/* Enables the AP (sensor-side network) unconditionally - doesn't wait
 * on anything, doesn't need a stored credential.
 */
int wifi_ap_enable(void);

/* Starts the STA (uplink) connect with the credential stored by
 * `wifi cred add`. Non-blocking, the result arrives as a net_mgmt event.
 * -ENOENT when no credential is stored.
 */
int wifi_sta_connect(void);

#endif
