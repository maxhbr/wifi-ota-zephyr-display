# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wifi-ota-zephyr-display, C)

target_sources(app PRIVATE src/main.c)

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
