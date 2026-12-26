/* wifi-ota-zephyr-display — MCUboot-chained app with WiFi status.
 *
 * Goal of the project (see NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md):
 * the full OTA chain on the STM32H7B3I Discovery Kit — MCUboot in
 * internal flash, app in slot0, a signed image pushed to slot1 over
 * WiFi (Adafruit WINC1500 shield on the Arduino header), MCUboot
 * swap, and a revert test.
 *
 * Milestone 2: bring the shield up, associate with the AP from .env
 * (baked in at build time as wifi_credentials.h), get a DHCP lease,
 * and show the link state in the heartbeat. The heartbeat is the
 * regression oracle for the whole OTA chain: the version string is
 * what milestone 4 bumps, and the WiFi state is what mcumgr-over-UDP
 * (milestone 3) rides on.
 *
 * Milestone 6 (display): mirror the same link state on the board's
 * TFT (LTDC + LVGL, see src/ui/) — the UI is the board's core from
 * here on; this file only feeds it state and keeps the console
 * heartbeat untouched as the regression oracle.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/dfu/mcuboot.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>

#include "ui/ui.h"
#include "wifi_credentials.h"
#include "wifi_state.h"
#include "co2.h"

LOG_MODULE_REGISTER(main);

#define APP_VERSION "v0.2.0-mcuboot-ota"

static enum app_wifi_state state = APP_WIFI_DOWN;
static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

static void wifi_event_handler(struct net_mgmt_event_callback *cb,
				uint64_t mgmt_event, struct net_if *iface)
{
	switch (mgmt_event) {
	case NET_EVENT_WIFI_CONNECT_RESULT: {
		const struct wifi_status *status =
			(const struct wifi_status *)cb->info;

		if (status->status) {
			LOG_ERR("wifi: connect failed (%d), will retry",
				status->status);
			state = APP_WIFI_DOWN;
		} else {
			LOG_INF("wifi: associated with %s", WIFI_SSID);
			state = APP_WIFI_ASSOCIATED;
		}
		break;
	}
	case NET_EVENT_WIFI_DISCONNECT_RESULT: {
		const struct wifi_status *status =
			(const struct wifi_status *)cb->info;

		LOG_WRN("wifi: disconnected (%d), will retry",
			status ? status->status : 0);
		state = APP_WIFI_DOWN;
		break;
	}
	default:
		break;
	}
}

static void ipv4_event_handler(struct net_mgmt_event_callback *cb,
			       uint64_t mgmt_event, struct net_if *iface)
{
	if (mgmt_event == NET_EVENT_IPV4_ADDR_ADD) {
		struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

		if (ipv4 == NULL) {
			return;
		}
		for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
			char buf[NET_IPV4_ADDR_LEN];

			if (!ipv4->unicast[i].ipv4.is_used ||
			    ipv4->unicast[i].ipv4.address.family != AF_INET) {
				continue;
			}
			net_addr_ntop(AF_INET,
				      &ipv4->unicast[i].ipv4.address.in_addr,
				      buf, sizeof(buf));
			LOG_INF("wifi: DHCP lease %s", buf);
		}
		state = APP_WIFI_IPV4;

		/* Milestone 4 self-confirm: the app is only permanent once it
		 * has proven it can do its job. MCUboot's revert semantics
		 * (swap-type TEST): an unconfirmed image that resets rolls
		 * back to the previous slot at the next boot — so confirming
		 * HERE (WiFi associated + DHCP lease = the self-test) means a
		 * broken OTA image that cannot reach wifi auto-reverts instead
		 * of bricking the device. That is milestone 5's revert test's
		 * safety net: the human only has to power-cycle.
		 *
		 * Running under MCUboot is a build-time given
		 * (CONFIG_BOOTLOADER_MCUBOOT=y), no runtime check needed.
		 * The handler fires per address — confirm exactly once. */
		static bool img_confirmed;

		if (!img_confirmed) {
			img_confirmed = true;
			if (boot_is_img_confirmed()) {
				/* e.g. the direct-flashed slot0 image, or a
			 * confirmed OTA: the write would succeed too, but
			 * there is nothing to mark — say so and skip it. */
				LOG_INF("image already confirmed");
			} else {
				int rc = boot_write_img_confirmed();

				if (rc == 0) {
					LOG_INF("image confirmed (self-test passed: wifi up + dhcp)");
				} else {
					/* Unconfirmed still: the next reset reverts to the
					 * previous slot — the intended behavior for an
					 * image whose confirm write failed.
					 *
					 * rc is bootutil's (BOOT_EBADVECT etc.,
					 * bootutil_public.h): a direct-flashed slot0 with
					 * factory-garbage trailer (magic=bad,
					 * pre-mass-erase — see scripts/erase-flash.sh)
					 * lands here with BOOT_EBADVECT; harmless, no swap
					 * ever involved it, and `just erase` clears it.
					 * Print it: this line is the bench's window into
					 * the trailer state. */
					LOG_WRN("image confirm write failed (%d), still revertible",
						rc);
				}
			}
		}
	}
}

static int wifi_connect(void)
{
	struct net_if *iface = net_if_get_default();
	static struct wifi_connect_req_params params = {
		.ssid = (const uint8_t *)WIFI_SSID,
		.psk = (const uint8_t *)WIFI_PSK,
		.security = WIFI_SECURITY_TYPE_PSK,
		/* 255 = WIFI_CHANNEL_ANY: scan all channels for the SSID.
		 * (0 is NOT "any" — the ASF rejects it as CH INVALID.) */
		.channel = WIFI_CHANNEL_ANY,
		/* band/bssid unset — let the scan decide */
	};
	int ret;

	params.ssid_length = strlen(WIFI_SSID);
	params.psk_length = strlen(WIFI_PSK);

	LOG_INF("wifi: connecting to \"%s\"", WIFI_SSID);
	ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &params, sizeof(params));
	if (ret) {
		/* a rejected request (e.g. the driver's first hif_chip_wake
		 * hitting the chip's known SPI flakiness) never generates a
		 * connect-result event — without this, the state machine
		 * would wedge in CONNECTING forever with nothing in flight */
		LOG_WRN("wifi: connect request failed (%d)", ret);
	}

	return ret;
}

/* One heartbeat line with the current link state — the at-a-glance
 * regression oracle: version + wifi in one line. Note: the WINC1500
 * driver implements no .iface_status mgmt op (only scan/connect/
 * disconnect/ap_*), so there is no runtime RSSI/channel query; the
 * state machine below tracks association from the mgmt events and
 * the address from DHCP. The same state is mirrored to the display
 * (ui_update_wifi) — one IP read here feeds both.
 */
static void log_heartbeat(uint32_t uptime_s)
{
	struct net_if *iface = net_if_get_default();
	char ip[NET_IPV4_ADDR_LEN] = "-";

	if (state == APP_WIFI_IPV4) {
		struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

		for (int i = 0; ipv4 != NULL && i < NET_IF_MAX_IPV4_ADDR; i++) {
			if (ipv4->unicast[i].ipv4.is_used &&
			    ipv4->unicast[i].ipv4.address.family == AF_INET) {
				net_addr_ntop(AF_INET,
					      &ipv4->unicast[i].ipv4.address.in_addr,
					      ip, sizeof(ip));
				break;
			}
		}
		LOG_INF("heartbeat: %u s (%s) wifi: UP \"%s\" ip %s",
			uptime_s, APP_VERSION, WIFI_SSID, ip);
	} else {
		switch (state) {
		case APP_WIFI_ASSOCIATED:
			LOG_INF("heartbeat: %u s (%s) wifi: associated, waiting for DHCP",
				uptime_s, APP_VERSION);
			break;
		case APP_WIFI_CONNECTING:
			LOG_INF("heartbeat: %u s (%s) wifi: connecting...",
				uptime_s, APP_VERSION);
			break;
		case APP_WIFI_DOWN:
			/* not up (yet): try (again) — the shield may have just
			 * booted its firmware, or the AP may have been absent */
			LOG_INF("heartbeat: %u s (%s) wifi: DOWN", uptime_s, APP_VERSION);
			if (wifi_connect() == 0) {
				state = APP_WIFI_CONNECTING;
			}
			/* a rejected request stays DOWN — retried next heartbeat */
			break;
		default:
			break;
		}
	}

	/* Mirror the state to the display (cheap when nothing changed —
	 * the UI guards every label with strcmp). */
	ui_update_wifi(state, WIFI_SSID, ip);

	/* Same for the CO2 row: the co2 thread (src/co2.c, self-started)
	 * polls the relay over its own TCP socket and main only renders
	 * the mutex-guarded snapshot. The display must never silently
	 * lie: co2_get_status keeps the last good ppm and flags it stale
	 * on a failed fetch, so the row shows the number plus "(stale)"
	 * instead of pretending it is fresh. */
	struct app_co2_status co2;

	co2_get_status(&co2);
	ui_update_co2(co2.have_value ? co2.ppm : -1, co2.stale);
}

int main(void)
{
	/* Verbose, immediate-mode startup steps — see prj.conf: every step
	 * prints when it happens, so a hang points at the step that hung
	 * instead of a blank console. */
	LOG_INF("startup: wifi-ota-zephyr-display boot (%s)", APP_VERSION);

	/* Bring the UI up first (before the wifi dance, which can take
	 * seconds): the panel then shows DOWN/CONNECTING while it
	 * happens. LVGL itself is already initialized by the glue's
	 * APPLICATION-level SYS_INIT (CONFIG_LV_Z_AUTO_INIT); this only
	 * builds the screen. Blanking off doubles as "backlight on" —
	 * the LTDC driver gates the panel-enable and backlight GPIOs
	 * behind it. A display failure must NOT take the OTA chain
	 * down: log it and carry on (console heartbeat remains the
	 * regression oracle). */
	const struct device *display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

	if (!device_is_ready(display_dev)) {
		LOG_ERR("startup: display not ready, running headless");
	} else if (ui_init("wifi-ota-zephyr-display " APP_VERSION) == 0) {
		display_blanking_off(display_dev);
		LOG_INF("startup: ui initialized, display on");
	} else {
		LOG_ERR("startup: ui_init failed, running headless");
	}

	LOG_INF("startup: main entered, registering mgmt callbacks");

	net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT |
				     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);

	net_mgmt_init_event_callback(&ipv4_cb, ipv4_event_handler,
				     NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

	LOG_INF("startup: callbacks registered, connecting wifi");
	if (wifi_connect() != 0) {
		/* request rejected — stay DOWN so the heartbeat loop retries */
		LOG_WRN("startup: connect request rejected, will retry");
	} else {
		state = APP_WIFI_CONNECTING;
	}
	LOG_INF("startup: wifi connect requested, entering heartbeat loop");

	uint32_t uptime_s = 0;
	while (1) {
		k_sleep(K_SECONDS(5));
		uptime_s += 5;
		log_heartbeat(uptime_s);
	}
}
