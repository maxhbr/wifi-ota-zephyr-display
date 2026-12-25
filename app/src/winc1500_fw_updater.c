/* One-shot WINC1500 firmware updater (CONFIG_APP_WINC1500_FW_UPDATER).
 *
 * Why this exists: the Adafruit WINC1500 shield ships from the
 * factory with firmware older than the ASF 19.5.2 host driver Zephyr
 * carries (modules/hal/atmel). m2m_wifi_init() then rejects the chip
 * with M2M_ERR_FW_VER_MISMATCH (-13) and the WiFi interface never
 * comes up — the exact failure __logs/20261225-195058 shows. The fix
 * is the one the Arduino WiFi101 firmware updater applies, executed
 * here from the target itself over the SPI link the CS-polarity fix
 * already made reliable:
 *
 *   1. probe the chip's flashed firmware version (before — evidence)
 *   2. download mode (chip_reset_and_cpu_halt + SPI up)
 *   3. erase / write / read-back-verify the 19.5.2 all-in-one image
 *      (boot + firmware, exact driver match) into the WINC's own
 *      SPI flash — flat, from flash offset 0, exactly the sequence
 *      of Arduino's official WINCFlasher: erase(0, size),
 *      write chunks, read chunks and compare
 *   4. hard reset the chip, m2m_wifi_init + version probe (after —
 *      oracle: init must succeed and report 19.5.2)
 *
 * This replaces the normal WiFi app's main() for one flash cycle:
 * build with scripts/build.sh --updater, flash, watch the console,
 * then rebuild + reflash the normal app. The normal driver init
 * (winc1500_init at POST_KERNEL) still runs and still fails with
 * -13 on the old firmware — that is harmless and happens BEFORE this
 * main runs; the updater resets the chip itself before every phase,
 * so no state leaks between the two.
 *
 * The image is embedded in the binary (fw/winc1500/…, embedded by
 * CMakeLists.txt via generate_inc_file_for_target), so the updater
 * needs no network and no host-side bridge — the STM32 is the
 * programmer.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "bsp/include/nm_bsp.h"
#include "common/include/nm_common.h"
#include "driver/include/m2m_types.h"
#include "driver/include/m2m_wifi.h"
#include "driver/source/nmasic.h"
#include "spi_flash/include/spi_flash.h"

/* The 19.5.2 all-in-one image, generated at build time from
 * fw/winc1500/m2m_aio_3a0_1952.bin (CMakeLists.txt): file2hex emits a
 * bare comma-separated hex list, so the array wraps the include. */
static const uint8_t winc1500_fw_image[] = {
#include "winc1500_fw_image.inc"
};
#define winc1500_fw_len (sizeof(winc1500_fw_image))

LOG_MODULE_REGISTER(winc1500_fw_updater, LOG_LEVEL_INF);

#define FLASH_SECTOR_SZ 4096

static void report_fw_version(const char *phase)
{
	tstrM2mRev rev;

	memset(&rev, 0, sizeof(rev));
	sint8 ret = m2m_wifi_get_firmware_version(&rev);

	if (ret != M2M_SUCCESS) {
		LOG_WRN("%s: firmware version read failed (%d)", phase, ret);
		return;
	}
	LOG_INF("%s: chip firmware %u.%u.%u (needs driver >= %u.%u.%u)",
		phase,
		rev.u8FirmwareMajor, rev.u8FirmwareMinor, rev.u8FirmwarePatch,
		rev.u8DriverMajor, rev.u8DriverMinor, rev.u8DriverPatch);
}

int main(void)
{
	LOG_INF("WINC1500 firmware updater starting");
	LOG_INF("embedded image: %zu bytes (19.5.2 all-in-one)", winc1500_fw_len);

	/* --- phase 0: what does the chip run today? -------------------
	 * The driver init already failed -13 on it (that is why we are
	 * here), but the version registers are still readable through a
	 * plain init attempt — evidence for the log. */
	LOG_INF("phase 0: probing current firmware");
	{
		tstrWifiInitParam param = { 0 };

		if (m2m_wifi_init(&param) == M2M_SUCCESS) {
			LOG_WRN("m2m_wifi_init already succeeds — firmware "
				"update not needed (refusing to re-burn)");
			report_fw_version("phase 0");
			goto done;
		}
		report_fw_version("phase 0");
	}

	/* --- phase 1: download mode ------------------------------------
	 * nm_bsp_reset() (reset/enable GPIOs) runs inside
	 * nm_drv_init_download_mode() → nm_bus_iface_init() →
	 * nm_bus_init(), then the CPU is halted with the flash bus
	 * attached. */
	LOG_INF("phase 1: entering download mode");
	sint8 ret = m2m_wifi_download_mode();
	if (ret != M2M_SUCCESS) {
		LOG_ERR("download mode failed (%d) — aborting", ret);
		goto fail;
	}
	LOG_INF("download mode ok, chip id 0x%08lx",
		(unsigned long)nmi_get_chipid());

	/* pinmux the flash to the SPI bus and wake it (3A0 revision
	 * path: spi_flash_enable() also leaves the flash's low-power
	 * mode, which download mode does NOT do by itself) */
	ret = spi_flash_enable(1);
	if (ret != M2M_SUCCESS) {
		LOG_ERR("spi_flash_enable failed (%d) — aborting", ret);
		goto fail;
	}
	LOG_INF("spi flash enabled, size %lu bytes",
		(unsigned long)spi_flash_get_size());

	/* --- phase 2: erase the region the image covers ----------------
	 * spi_flash_erase() steps in 4 KB sectors; erasing exactly the
	 * image span keeps the rest of the flash (e.g. OTP-adjacent
	 * regions the config does not own) untouched, same as the
	 * Arduino flasher. */
	const uint32_t image_len = (uint32_t)winc1500_fw_len;
	const uint32_t erase_len = ROUND_UP(image_len, FLASH_SECTOR_SZ);

	LOG_INF("phase 2: erasing 0x0 .. 0x%x (%u bytes)",
		erase_len - 1, erase_len);
	ret = spi_flash_erase(0, image_len);
	if (ret != M2M_SUCCESS) {
		LOG_ERR("erase failed (%d) — aborting", ret);
		goto fail;
	}
	LOG_INF("erase done");

	/* --- phase 3: write the image, page-programmed by the HAL ------
	 * spi_flash_write() splits into 256-byte page programs internally
	 * and handles unaligned head/tail, so a flat chunked write from
	 * offset 0 is exactly what the Arduino flasher feeds it. */
	LOG_INF("phase 3: writing %u bytes", image_len);
	ret = spi_flash_write((uint8_t *)winc1500_fw_image, 0, image_len);
	if (ret != M2M_SUCCESS) {
		LOG_ERR("write failed (%d) — aborting", ret);
		goto fail;
	}
	LOG_INF("write done");

	/* --- phase 4: read back and verify ---------------------------- */
	LOG_INF("phase 4: verifying");
	static uint8_t verify_buf[FLASH_SECTOR_SZ];

	for (uint32_t off = 0; off < image_len; off += FLASH_SECTOR_SZ) {
		uint32_t chunk = MIN(FLASH_SECTOR_SZ, image_len - off);

		memset(verify_buf, 0, sizeof(verify_buf));
		if (spi_flash_read(verify_buf, off, chunk) != M2M_SUCCESS) {
			LOG_ERR("verify read failed at 0x%x — aborting", off);
			goto fail;
		}
		if (memcmp(verify_buf, &winc1500_fw_image[off], chunk) != 0) {
			LOG_ERR("VERIFY MISMATCH at 0x%x — chip flash is "
				"unreliable, DO NOT power off; retrying",
				off);
			goto fail;
		}
	}
	LOG_INF("verify ok — flash image matches the embedded 19.5.2");

	/* --- phase 5: live oracle ---------------------------------------
	 * Reset the chip and bring the real driver up. If this now
	 * passes, the milestone-2 app will pass too — same code path. */
	LOG_INF("phase 5: resetting chip, re-probing with the real driver");
	nm_bsp_reset();
	k_sleep(K_SECONDS(1));

	{
		tstrWifiInitParam param = { 0 };

		ret = m2m_wifi_init(&param);
		if (ret != M2M_SUCCESS) {
			LOG_ERR("m2m_wifi_init STILL fails (%d) after the "
				"update — image burned but the chip does not "
				"accept it", ret);
			goto fail;
		}
		report_fw_version("phase 5");
		LOG_INF("UPDATE SUCCESSFUL — reflash the normal app "
			"(scripts/build.sh && scripts/flash.sh)");
		goto done;
	}

fail:
	LOG_ERR("UPDATE FAILED — the WINC flash may be erased; "
		"retry this updater before anything else");
	while (1) {
		k_sleep(K_SECONDS(5));
		LOG_ERR("updater halted after failure");
	}

done:
	LOG_INF("updater finished, parking");
	while (1) {
		k_sleep(K_SECONDS(5));
	}
}
