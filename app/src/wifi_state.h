/* wifi-ota-zephyr-display — shared wifi link-state enum.
 *
 * Live in its own header so main.c (which owns the state machine)
 * and the UI module (which renders it) agree on one definition
 * without the UI including main.c or vice versa.
 */

#ifndef APP_WIFI_STATE_H_
#define APP_WIFI_STATE_H_

enum app_wifi_state {
	APP_WIFI_DOWN,
	APP_WIFI_CONNECTING,	/* connect request accepted, no result yet */
	APP_WIFI_ASSOCIATED,	/* L2 link up, waiting for DHCP */
	APP_WIFI_IPV4,		/* DHCP lease acquired */
};

#endif /* APP_WIFI_STATE_H_ */
