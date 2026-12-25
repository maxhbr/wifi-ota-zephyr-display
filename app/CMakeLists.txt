# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

# Shield fixup: the adafruit_winc1500 shield overlay declares its SPI
# chip select active-HIGH (bare flag 0) — inverted; the app then hangs
# in winc1500_init() before the boot banner (see the overlay's comment).
# Must be set BEFORE find_package(Zephyr): the devicetree is processed
# during the boilerplate. On a pristine configure SHIELD is not yet in
# the child's CMake cache at this point (the boilerplate materializes
# it from the sysbuild cache), so read it from SYSBUILD_CACHE directly
# when needed.
if(NOT DEFINED SHIELD AND DEFINED SYSBUILD_CACHE AND EXISTS "${SYSBUILD_CACHE}")
	file(STRINGS "${SYSBUILD_CACHE}" _sb_cache_strings ENCODING UTF-8)
	foreach(_str IN LISTS _sb_cache_strings)
		if(_str MATCHES "^SHIELD:STRING=(.*)$")
			set(SHIELD "${CMAKE_MATCH_1}")
		endif()
	endforeach()
endif()

if(SHIELD)
	string(REPLACE " " ";" _shield_list "${SHIELD}")
	list(FIND _shield_list adafruit_winc1500 winc_idx)
	if(NOT winc_idx EQUAL -1)
		set(EXTRA_DTC_OVERLAY_FILE
		    "${CMAKE_CURRENT_LIST_DIR}/boards/shield-winc1500-fixup.overlay"
		    CACHE STRING "" FORCE)
	endif()
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wifi-ota-zephyr-display, C)

# One-shot WINC1500 firmware updater mode (CONFIG_APP_WINC1500_FW_UPDATER):
# swap main.c for the updater and embed the firmware image as a hex
# list. file2hex (generate_inc_file_for_target) emits a bare
# comma-separated hex list into the generated include, so the source
# wraps it in an array initializer.
if(CONFIG_APP_WINC1500_FW_UPDATER)
	target_sources(app PRIVATE src/winc1500_fw_updater.c)
	# the updater calls the ASF HAL directly (download mode + spi
	# flash): the HAL include root reaches the zephyr target via the
	# module include path, but the app target needs it explicitly.
	# Relative to this file: repo root → modules/hal/atmel/…/winc1500
	set(WINC1500_HAL_DIR "${CMAKE_CURRENT_LIST_DIR}/../modules/hal/atmel/asf/common/components/wifi/winc1500")
	target_include_directories(app PRIVATE "${WINC1500_HAL_DIR}")

	set(winc_fw_file "${CMAKE_CURRENT_LIST_DIR}/../fw/winc1500/m2m_aio_3a0_1952.bin")
	if(NOT EXISTS "${winc_fw_file}")
		message(FATAL_ERROR
			"WINC1500 firmware image missing: ${winc_fw_file}\n"
			"Fetch it once with: scripts/fetch-winc1500-fw.sh")
	endif()
	set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
	generate_inc_file_for_target(app
		"${winc_fw_file}"
		"${gen_dir}/winc1500_fw_image.inc"
		)
else()
	target_sources(app PRIVATE src/main.c)
endif()

# --- Wi-Fi credentials from .env (never committed, never typed twice) ---
# .env (git-ignored) holds WIFI_SSID= and WIFI_PSK=; the build bakes
# them into a generated header so the image is self-contained and
# scripts/flash.sh needs no network. The header is regenerated when
# .env changes and is git-ignored like its source.
set(WIFI_ENV_FILE "${APPLICATION_SOURCE_DIR}/../.env")
set(WIFI_ENV_HEADER "${APPLICATION_SOURCE_DIR}/src/wifi_credentials.h")

if(NOT EXISTS "${WIFI_ENV_FILE}")
	message(FATAL_ERROR
		"Wi-Fi credentials missing: ${WIFI_ENV_FILE} not found.\n"
		"Copy .env.example to .env and fill in WIFI_SSID/WIFI_PSK.")
endif()

# Parse WIFI_SSID / WIFI_PSK from KEY=VALUE lines (no quoting rules,
# no shell sourcing — .env is data, not a script).
file(STRINGS "${WIFI_ENV_FILE}" env_lines ENCODING UTF-8)
set(wifi_ssid "")
set(wifi_psk "")
foreach(line IN LISTS env_lines)
	if(line MATCHES "^WIFI_SSID[ \t]*=[ \t]*(.*)$")
		set(wifi_ssid "${CMAKE_MATCH_1}")
	elseif(line MATCHES "^WIFI_PSK[ \t]*=[ \t]*(.*)$")
		set(wifi_psk "${CMAKE_MATCH_1}")
	endif()
endforeach()

if(wifi_ssid STREQUAL "" OR wifi_psk STREQUAL "")
	message(FATAL_ERROR
		"${WIFI_ENV_FILE} must define non-empty WIFI_SSID=... and WIFI_PSK=...")
endif()

# C string literals: escape backslash and double quote; everything
# else in a WPA passphrase is literal.
string(REPLACE "\\" "\\\\" wifi_ssid_esc "${wifi_ssid}")
string(REPLACE "\"" "\\\"" wifi_ssid_esc "${wifi_ssid_esc}")
string(REPLACE "\\" "\\\\" wifi_psk_esc "${wifi_psk}")
string(REPLACE "\"" "\\\"" wifi_psk_esc "${wifi_psk_esc}")

set(wifi_credentials_h
"/* AUTO-GENERATED from .env by app/CMakeLists.txt — do not edit.
 * Wi-Fi credentials for the OTA chain. This file is git-ignored
 * like .env itself.
 */
#ifndef WIFI_CREDENTIALS_H_
#define WIFI_CREDENTIALS_H_
#define WIFI_SSID \"${wifi_ssid_esc}\"
#define WIFI_PSK  \"${wifi_psk_esc}\"
#endif /* WIFI_CREDENTIALS_H_ */
")

if(EXISTS "${WIFI_ENV_HEADER}")
	file(READ "${WIFI_ENV_HEADER}" old_contents)
else()
	set(old_contents "")
endif()

if(NOT old_contents STREQUAL "${wifi_credentials_h}")
	file(WRITE "${WIFI_ENV_HEADER}" "${wifi_credentials_h}")
endif()
