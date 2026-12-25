/* wifi-ota-zephyr-display — empty Zephyr app skeleton.
 *
 * Goal of the project (see NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md):
 * the full OTA chain on the STM32H7B3I Discovery Kit — MCUboot in
 * internal flash, app in slot0, a signed image pushed to slot1 over
 * WiFi (Adafruit WINC1500 shield on the Arduino header), MCUboot
 * swap, and a revert test.
 *
 * This skeleton boots, logs a versioned heartbeat, and sleeps. The
 * version string is what the OTA chain will bump (build v2, upload to
 * slot1, swap, verify the heartbeat shows v2) — see the bootstrap
 * file's milestones.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(main);

#define APP_VERSION "v0.1.0-mcuboot-slot0"

int main(void)
{
	LOG_INF("wifi-ota-zephyr-display boot (%s)", APP_VERSION);

	uint32_t uptime_s = 0;
	while (1) {
		k_sleep(K_SECONDS(5));
		uptime_s += 5;
		LOG_INF("heartbeat: %u s (%s)", uptime_s, APP_VERSION);
	}
}
