#!/usr/bin/env bash
# Fetch the WINC1500 firmware image for the one-shot updater mode
# (CONFIG_APP_WINC1500_FW_UPDATER).
#
# Why this exists: the Adafruit WINC1500 shield ships from the factory
# with firmware older than the ASF 19.5.2 host driver Zephyr carries
# (modules/hal/atmel/.../winc1500). m2m_wifi_init() then rejects the
# chip with M2M_ERR_FW_VER_MISMATCH (-13) and the WiFi interface never
# comes up. The fix is the same one Arduino's WiFi101 firmware updater
# applies: burn a current all-in-one image into the WINC's own SPI
# flash — from the target itself, over the SPI link the CS-polarity
# fix already made reliable.
#
# The image: 19.5.2 all-in-one (boot + firmware), the exact version
# the Arduino WiFi101 ecosystem shipped for this driver generation
# (exact match — the version check passes trivially:
#   fw min_drv 19.3.0 <= driver 19.5.2 <= fw 19.5.2).
# Source: arduino-libraries/WiFi101-FirmwareUpdater-Plugin, the same
# file the official Arduino IDE plugin burns onto thousands of these
# shields.
#
#   scripts/fetch-winc1500-fw.sh   # fw/winc1500/m2m_aio_3a0.bin
#   nix run .#fetch-winc1500-fw    # same entry point (flake app)
#
# The file is git-ignored like the rest of fw/ (it is 400 KB of
# vendor binary, not source); this script re-downloads it verbatim,
# pinned by sha256.
set -euo pipefail

# --help only prints the doc block, so it is answered before the repo
# guard below (this script runs from a store path as a nix app)
case "${1:-}" in
	-h|--help)
		awk '/^#!/ { buf = "" } { buf = buf $0 "\n" } END { printf "%s", buf }' "$0" |
			sed '/^#!/d; s/^# \{0,1\}//' | sed '/^set /,$d'
		exit 0
		;;
esac

# Repo root, the same way build.sh does it
repo_root() {
	local cand
	for cand in "${REPO_ROOT:-}" "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." 2>/dev/null && pwd)" "$PWD"; do
		if [[ -n "$cand" && -d "$cand/app" && -d "$cand/scripts" ]]; then
			printf '%s\n' "$cand"
			return 0
		fi
	done
	return 1
}
if ! REPO_ROOT=$(repo_root); then
	echo "fetch-winc1500-fw: cannot find the checkout (looked at \$REPO_ROOT, $(dirname "${BASH_SOURCE[0]}")/.., \$PWD)" >&2
	exit 2
fi
cd "$REPO_ROOT"

FW_URL="https://raw.githubusercontent.com/arduino-libraries/WiFi101-FirmwareUpdater-Plugin/master/firmwares/WINC1500/19.5.2/m2m_aio_3a0.bin"
FW_SHA256="149e314082387279f81cc7f27d6bf07f3d758c1659d80a07cf86f9a9536fdb09"
FW_PATH="fw/winc1500/m2m_aio_3a0_1952.bin"

mkdir -p "$(dirname "$FW_PATH")"

# already fetched and intact — nothing to do (the sha256 check makes
# this idempotent and self-healing)
if [[ -f "$FW_PATH" ]]; then
	if echo "$FW_SHA256  $FW_PATH" | sha256sum -c --quiet 2>/dev/null; then
		echo "==> $FW_PATH already present (sha256 ok)"
		exit 0
	fi
	echo "==> $FW_PATH failed sha256 — re-downloading"
fi

echo "==> downloading WINC1500 firmware 19.5.2 (Arduino WiFi101 canonical)"
# curl | sha256 does not give a partial-file race on failure: download
# to a temp, verify, then move into place
TMP="$FW_PATH.tmp"
rm -f "$TMP"
if ! curl -fsSL "$FW_URL" -o "$TMP"; then
	echo "fetch-winc1500-fw: download failed ($FW_URL)" >&2
	rm -f "$TMP"
	exit 3
fi
if ! echo "$FW_SHA256  $TMP" | sha256sum -c --quiet; then
	echo "fetch-winc1500-fw: sha256 mismatch on downloaded file" >&2
	rm -f "$TMP"
	exit 4
fi
mv "$TMP" "$FW_PATH"
echo "==> $FW_PATH ready (sha256 ok)"
