/* One-shot WINC1500 firmware updater (CONFIG_APP_WINC1500_FW_UPDATER).
 *
 * Why this exists: the Adafruit WINC1500 shield ships from the
 * factory with firmware older than the ASF 19.5.2 host driver Zephyr
 * carries (modules/hal/atmel). m2m_wifi_init() then rejects the chip
 * with M2M_ERR_FW_VER_MISMATCH (-13) and the WiFi interface never
 * comes up. The fix is the one the Arduino WiFi101 firmware updater
 * applies, executed here from the target itself over the SPI link
 * the CS-polarity fix already made reliable:
 *
 *   1. download mode (nm_drv_init_download_mode: chip reset, CPU
 *      halt, SPI up — exactly the Arduino FirmwareUpdater sequence;
 *      deliberately NO spi_flash_enable(), which ends by DISABLING
 *      the flash pinmux: with it, RDID reads 0xffffffff and every
 *      status poll spins forever — the 20261225-204110 failure)
 *   2. gate on the flash answering RDID, then erase / write /
 *      read-back-verify the 19.5.2 all-in-one image flat from flash
 *      offset 0, in 4 KB chunks with progress prints — the same
 *      erase/write/verify sequence as Arduino's official WINCFlasher
 *   3. bounded boot check: reset the chip and wait (with a real
 *      timeout) for the bootrom to hand off to the flashed firmware
 *
 * This mode is fully self-contained BY DESIGN: CONFIG_WIFI_WINC1500
 * and CONFIG_NETWORKING are off (their POST_KERNEL auto-init hangs
 * forever on a blank WINC flash — wait_for_bootrom, TIMEOUT
 * 0xffffffff — which is exactly the state this updater must
 * recover; that hang is what killed the 20261225-205812 run before
 * the boot banner). The updater brings its own BSP/bus shim
 * (winc1500_fw_updater_bsp.c).
 *
 * The image is embedded in the binary (fw/winc1500/…, via
 * generate_inc_file_for_target), so the updater needs no network
 * and no host-side bridge — the STM32 is the programmer.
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
#include "driver/source/nmdrv.h"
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
/* progress cadence: one line per 64 KB of erase/write/verify */
#define PROGRESS_STEP (16 * FLASH_SECTOR_SZ)

/* Boot check: bounded polls (seconds) — the unbounded variant in the
 * ASF HAL (TIMEOUT 0xffffffff) is the pre-main hang this mode avoids.
 * A healthy 3A0 chip + fresh image is up in ~1–3 s; 10 s is generous.
 */
#define BOOT_CHECK_TIMEOUT_S 10

/* Flash pinmux register (GPIO15–18 = the WINC's internal SPI flash
 * pins) and the pin patterns the ASF HAL uses on them. */
#define WINC_FLASH_PINMUX_REG 0x1410
#define WINC_FLASH_PINMUX_MASK (0x7777ul << 12)
#define WINC_FLASH_PINMUX_ON  (0x1111ul << 12)

/* Connect the WINC's internal SPI flash to its bus — the CORRECTED
 * enable sequence from the 19.7.11 ASF driver. The 19.5.2 copy in
 * our tree is buggy: after the enable branch it runs the
 * "minimize leakage" tail UNCONDITIONALLY, clearing the pinmux
 * again — calling it DISCONNECTS the flash (RDID 0xffffffff, every
 * status poll spins; the 20261225-204110 failure). The bootrom
 * normally leaves the flash connected while loading firmware, which
 * is why the 20:49 run still saw RDID succeed with the old firmware
 * booting — but with a BLANK flash the bootrom load fails and never
 * connects it (the 20261225-214049 RDID: 0 Mb failure). The updater
 * therefore connects the flash itself, after download mode:
 * pinmux ON, then release the flash from deep power-down (0xab),
 * both exactly as the fixed upstream spi_flash_enable(1) does. */
static sint8 flash_connect(void)
{
	uint32 val = 0;
	sint8 ret;
	uint32 chipid = nmi_get_chipid();

	LOG_INF("connect: chip id 0x%08lx", (unsigned long)chipid);
	if (REV(chipid) < REV_3A0) {
		/* pre-3A0 silicon: no pinmux dance needed */
		return M2M_SUCCESS;
	}

	/* Wake the chip first: it re-enables the wake clock, polls
	 * CLOCKS_EN_REG until the domain is up, and ends with
	 * nm_bus_reset() (the ASF's own documented workaround for SPI
	 * failures on clock-register reads after clockless access). */
	ret = chip_wake();
	LOG_INF("connect: chip_wake ret %d", ret);
	if (ret != M2M_SUCCESS) {
		return ret;
	}

	ret = nm_read_reg_with_ret(WINC_FLASH_PINMUX_REG, &val);
	LOG_INF("connect: pinmux read ret %d val 0x%08lx", ret,
		(unsigned long)val);
	if (ret != M2M_SUCCESS) {
		return ret;
	}
	val &= ~WINC_FLASH_PINMUX_MASK;
	val |= WINC_FLASH_PINMUX_ON;
	nm_write_reg(WINC_FLASH_PINMUX_REG, val);

	/* read back — on this flaky bus a silently-dropped write looks
	 * exactly like a disconnected flash (the RDID-0xffffffff class
	 * of failure); make it visible instead. */
	{
		uint32 rb = 0;

		nm_read_reg_with_ret(WINC_FLASH_PINMUX_REG, &rb);
		LOG_INF("connect: pinmux readback 0x%08lx (want 0x%08lx)",
			(unsigned long)rb, (unsigned long)val);
	}

	/* release from deep power-down: 0xab (RES) via the same SPI-flash
	 * command path the HAL uses (leaves low-power mode) */
	{
		uint32 dummy = 0;

		nm_write_reg(0x10208 /* SPI_FLASH_DATA_CNT */, 0);
		nm_write_reg(0x1020c /* SPI_FLASH_BUF1 */, 0xab);
		nm_write_reg(0x10214 /* SPI_FLASH_BUF_DIR */, 0x1);
		nm_write_reg(0x1021c /* SPI_FLASH_DMA_ADDR */, 0);
		nm_write_reg(0x10204 /* SPI_FLASH_CMD_CNT */, 1 | (1 << 7));
		do {
			dummy = nm_read_reg(0x10218 /* SPI_FLASH_TR_DONE */);
		} while (dummy != 1);
		LOG_INF("connect: flash released from power-down (tr_done %lu)",
			(unsigned long)dummy);
	}

	return M2M_SUCCESS;
}

/* Bounded wait for the WINC to boot after the post-burn reset.
 * Mirrors the ASF's nm_drv_init() normal-boot flow exactly — reset →
 * nm_spi_init() (the chip comes up with the SPI protocol at power-on
 * defaults; the host must re-negotiate CRC/packet size after every
 * reset — omitting this is why every read failed in the 220534 run)
 * → efuse wait → FINISH_BOOT_ROM poll → the HOST HANDSHAKE the
 * bootrom blocks on (state reg = driver version, chip_apply_conf,
 * BOOTROM_REG = M2M_START_FIRMWARE — without it the firmware never
 * leaves the bootrom) → M2M_FINISH_INIT_STATE poll. All loops are
 * bounded, unlike the ASF's TIMEOUT 0xffffffff waits.
 * Returns 0 when the firmware is running, -1 on timeout. */
static int wait_for_firmware_up(void)
{
	uint32_t reg = 0;
	uint32_t elapsed_ms = 0;
	const uint32_t budget_ms = BOOT_CHECK_TIMEOUT_S * 1000;
	const uint32_t ver = M2M_MAKE_VERSION_INFO(
		M2M_RELEASE_VERSION_MAJOR_NO, M2M_RELEASE_VERSION_MINOR_NO,
		M2M_RELEASE_VERSION_PATCH_NO, M2M_RELEASE_VERSION_MAJOR_NO,
		M2M_RELEASE_VERSION_MINOR_NO, M2M_RELEASE_VERSION_PATCH_NO);

#define STEP_BUDGET_CHECK() do { \
		if (elapsed_ms > budget_ms) { \
			return -1; \
		} \
	} while (0)

	/* re-negotiate the SPI protocol: the reset restored chip defaults */
	nm_spi_init();

	/* wait for efuse loading done (bootrom prerequisite) */
	do {
		reg = nm_read_reg(0x1014);
		if (reg & 0x80000000) {
			break;
		}
		k_sleep(K_MSEC(10));
		elapsed_ms += 10;
		STEP_BUDGET_CHECK();
	} while (true);

	/* wait for the bootrom to finish loading the fresh image */
	do {
		reg = nm_read_reg(BOOTROM_REG);
		if (reg == M2M_FINISH_BOOT_ROM) {
			break;
		}
		k_sleep(K_MSEC(10));
		elapsed_ms += 10;
		STEP_BUDGET_CHECK();
	} while (true);

	/* host handshake — the bootrom now waits for the host to release
	 * the firmware (same writes wait_for_bootrom() does in normal
	 * mode; M2M_START_FIRMWARE starts the loaded image) */
	nm_write_reg(NMI_STATE_REG, ver);
	if (REV(nmi_get_chipid()) >= REV_3A0) {
		chip_apply_conf(rHAVE_USE_PMU_BIT);
	} else {
		chip_apply_conf(0);
	}
	nm_write_reg(BOOTROM_REG, M2M_START_FIRMWARE);

	/* wait for the firmware to signal it is up */
	do {
		reg = nm_read_reg(NMI_STATE_REG);
		if (reg == M2M_FINISH_INIT_STATE) {
			nm_write_reg(NMI_STATE_REG, 0);
			return 0;
		}
		k_sleep(K_MSEC(10));
		elapsed_ms += 10;
		STEP_BUDGET_CHECK();
	} while (true);

#undef STEP_BUDGET_CHECK
}

/* Read the running firmware's version struct through the GP-register
 * pointer (same path nm_get_firmware_full_info uses, but bounded and
 * print-only: failures are warnings, never aborts). Needs the
 * firmware RUNNING, so only valid after a successful boot check. */
static void report_fw_version(const char *phase)
{
	tstrM2mRev rev;
	uint32_t gp2 = 0;

	memset(&rev, 0, sizeof(rev));

	if (nm_read_reg_with_ret(rNMI_GP_REG_2, &gp2) != M2M_SUCCESS ||
	    gp2 == 0) {
		LOG_WRN("%s: no firmware info pointer", phase);
		return;
	}

	tstrGpRegs gp;
	uint32_t fw_info_addr;

	if (nm_read_block(gp2 | 0x30000, (uint8_t *)&gp, sizeof(gp))
			!= M2M_SUCCESS) {
		LOG_WRN("%s: firmware info unreadable", phase);
		return;
	}

	fw_info_addr = gp.u32Firmware_Ota_rev & 0x0000ffff;
	if (fw_info_addr == 0) {
		LOG_WRN("%s: no firmware info block", phase);
		return;
	}

	if (nm_read_block(fw_info_addr | 0x30000, (uint8_t *)&rev,
			  sizeof(rev)) != M2M_SUCCESS) {
		LOG_WRN("%s: version struct unreadable", phase);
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

	const uint32_t image_len = (uint32_t)winc1500_fw_len;
	const uint32_t erase_len = ROUND_UP(image_len, FLASH_SECTOR_SZ);
	sint8 ret;

	/* --- phase 1: download mode ------------------------------------
	 * nm_bsp_reset() (reset/enable GPIOs) runs inside
	 * nm_drv_init_download_mode() → nm_bus_iface_init() →
	 * nm_bus_init(), then the CPU is halted with the flash bus
	 * attached. */
	LOG_INF("phase 1: entering download mode");
	for (uint32_t attempt = 1;; attempt++) {
		ret = m2m_wifi_download_mode();
		LOG_INF("download mode ret %d (attempt %lu)", ret,
			(unsigned long)attempt);
		if (ret == M2M_SUCCESS) {
			LOG_INF("download mode ok, chip id 0x%08lx",
				(unsigned long)nmi_get_chipid());
			break;
		}
		if (attempt >= 3) {
			LOG_ERR("download mode failed (%d) after 3 attempts", ret);
			goto fail;
		}
		LOG_WRN("full chip reset, retrying");
		nm_bsp_reset();
		nm_bsp_sleep(100);
	}

	/* --- phase 1b: connect the flash, then verify it answers -------
	 * The bootrom connects the flash only when it successfully loads
	 * firmware; on a blank flash it never does (the 214049 RDID: 0 Mb
	 * run). flash_connect() does the corrected enable sequence;
	 * RDID then gates: with the flash disconnected, the erase's status
	 * poll would spin forever on 0xff. spi_flash_get_size() returns
	 * capacity in Mbit (this shield carries a 4 Mb = 512 KB part). */
	for (uint32_t attempt = 1;; attempt++) {
		ret = flash_connect();
		if (ret == M2M_SUCCESS) {
			uint32_t flash_mb = spi_flash_get_size();

			if (flash_mb != 0 && flash_mb * 128UL * 1024UL >= erase_len) {
				LOG_INF("spi flash ok: %lu Mb", (unsigned long)flash_mb);
				break;
			}
			LOG_ERR("spi flash probe failed (RDID: %lu Mb) — "
				"flash not answering", (unsigned long)flash_mb);
		} else {
			LOG_ERR("flash connect failed (%d)", ret);
		}
		if (attempt >= 3) {
			LOG_ERR("UPDATE FAILED — flash never answered after "
				"3 attempts; retry this updater before "
				"anything else (chip flash is untouched)");
			goto fail;
		}
		LOG_WRN("full chip reset, retrying download mode");
		nm_bsp_reset();
		nm_bsp_sleep(100);
		/* the reset released the CPU halt; download mode must be
		 * re-entered before the flash can be touched again */
		ret = m2m_wifi_download_mode();
		LOG_INF("download mode ret %d (re-entry)", ret);
		if (ret != M2M_SUCCESS) {
			goto fail;
		}
	}

	/* --- phase 2: erase the region the image covers ---------------- */
	LOG_INF("phase 2: erasing 0x0 .. 0x%x (%u bytes)",
		erase_len - 1, erase_len);
	for (uint32_t off = 0; off < erase_len; off += FLASH_SECTOR_SZ) {
		ret = spi_flash_erase(off, FLASH_SECTOR_SZ);
		if (ret != M2M_SUCCESS) {
			LOG_ERR("erase failed at 0x%x (%d) — aborting", off, ret);
			goto fail;
		}
		if (off % PROGRESS_STEP == 0) {
			LOG_INF("erase: %u / %u KB", off / 1024, erase_len / 1024);
		}
	}
	LOG_INF("erase done");

	/* --- phase 3: write the image, page-programmed by the HAL ------
	 * spi_flash_write() splits into 256-byte page programs internally
	 * and handles unaligned head/tail; calling it per 4 KB keeps the
	 * progress prints honest. */
	LOG_INF("phase 3: writing %u bytes", image_len);
	for (uint32_t off = 0; off < image_len; off += FLASH_SECTOR_SZ) {
		uint32_t chunk = MIN(FLASH_SECTOR_SZ, image_len - off);

		ret = spi_flash_write((uint8_t *)&winc1500_fw_image[off],
				      off, chunk);
		if (ret != M2M_SUCCESS) {
			LOG_ERR("write failed at 0x%x (%d) — aborting", off, ret);
			goto fail;
		}
		if (off % PROGRESS_STEP == 0) {
			LOG_INF("write: %u / %u KB", off / 1024, image_len / 1024);
		}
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
				"unreliable; DO NOT power off, retry this "
				"updater", off);
			goto fail;
		}
		if (off % PROGRESS_STEP == 0) {
			LOG_INF("verify: %u / %u KB", off / 1024, image_len / 1024);
		}
	}
	LOG_INF("verify ok — flash image matches the embedded 19.5.2");

	/* --- phase 5: bounded boot check --------------------------------
	 * Reset the chip and wait (with a REAL timeout — the ASF HAL's
	 * own wait loops are unbounded, TIMEOUT 0xffffffff) for the
	 * freshly burned boot firmware to come up and hand off to the
	 * 19.5.2 firmware. The version struct read is the live oracle. */
	LOG_INF("phase 5: booting the updated chip (bounded check)");
	nm_bsp_reset();

	if (wait_for_firmware_up() != 0) {
		LOG_ERR("chip did not come up within %d s after the update — "
			"flash image verified OK; it may still boot fine "
			"on its own. Reflash the normal app and check the "
			"wifi bring-up; if that fails, retry this updater",
			BOOT_CHECK_TIMEOUT_S);
		goto fail;
	}
	report_fw_version("phase 5");

	LOG_INF("UPDATE SUCCESSFUL — reflash the normal app "
		"(just flash-console-60s)");
	goto done;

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
