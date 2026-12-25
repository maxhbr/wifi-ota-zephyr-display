#!/usr/bin/env bash
# Build the application in the sandbox.
#
#   scripts/build.sh              # build/ (default)
#   scripts/build.sh --pristine   # force a clean configure
#   nix run .#build               # same entry point as a nix app
#
# Board target: stm32h7b3i_dk — the STMicroelectronics STM32H7B3I
# Discovery Kit (Cortex-M7 @ 280 MHz, 2 MB internal flash), stock
# Zephyr v4.3.0 board definition, no HWMv2 qualifiers needed.
#
# Sysbuild (--sysbuild): the app is chain-loaded by MCUboot, so the
# build produces TWO images — the bootloader (bootloader/mcuboot,
# configured by app/sysbuild/mcuboot.conf) and the app (linked to
# slot0, signed with imgtool via CONFIG_MCUBOOT_SIGNATURE_KEY_FILE).
# west flash then flashes mcuboot to the boot partition and the signed
# app to slot0, in dependency order (sysbuild wires that). The keys
# come from scripts/gen-keys.sh (one-time).
#
# SHIELD=adafruit_winc1500: sysbuild propagates the shield to the app
# image (the WINC1500 driver is devicetree-driven: spi2 + irq/reset/
# enable on arduino D7/D5/D6); MCUboot has no network and does not see
# the shield.
#
# Output: build/mcuboot/zephyr/zephyr.elf + build/wifi-ota-zephyr-display/
# zephyr/zephyr.signed.hex (flash from the host with scripts/flash.sh —
# the sandbox cannot see the board).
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

# Repo root. Run in place, the checkout is the parent of scripts/. Run as
# a nix app, $0 lives in a store path that also exists -- so test each
# candidate for the checkout's shape instead of trusting the first one
# that is merely a directory. $PWD is the last candidate because `nix run`
# deliberately keeps the caller's working directory.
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
	echo "build: cannot find the checkout (looked at \$REPO_ROOT, $(dirname "${BASH_SOURCE[0]}")/.., \$PWD)" >&2
	echo "  run this from the repository root (nix run .#build), or set REPO_ROOT" >&2
	exit 2
fi
cd "$REPO_ROOT" || exit 1

PROJECT=wifi-ota-zephyr-display

PRISTINE=0
for arg in "$@"; do
	case "$arg" in
		--pristine) PRISTINE=1 ;;
		*) echo "build: unknown argument: $arg" >&2; exit 2 ;;
	esac
done

# shellcheck disable=SC1091
. scripts/zephyr-env.sh >/dev/null

# A build dir configured elsewhere (typically on the host, whose
# ZEPHYR_SDK_INSTALL_DIR is a home path that does not exist in the
# sandbox) poisons every later build here with
# "Could not find a package configuration file provided by Zephyr-sdk".
# Detect the mismatch and reconfigure from scratch instead of failing.
if [[ -f build/CMakeCache.txt ]]; then
	cached_sdk=$(sed -n 's/^ZEPHYR_SDK_INSTALL_DIR:INTERNAL=//p' build/CMakeCache.txt | head -1)
	if [[ -n "${cached_sdk:-}" && "$cached_sdk" != "$ZEPHYR_SDK_INSTALL_DIR" ]]; then
		echo "==> build dir was configured with ZEPHYR_SDK_INSTALL_DIR=$cached_sdk"
		echo "    but this shell uses $ZEPHYR_SDK_INSTALL_DIR: pristine rebuild"
		PRISTINE=1
	elif [[ -z "${cached_sdk:-}" ]]; then
		echo "==> build dir has no usable SDK pin: pristine rebuild"
		PRISTINE=1
	fi
fi

EXTRA=()
if [[ $PRISTINE -eq 1 ]]; then
	EXTRA+=(-p always)
fi

if [[ ! -f keys/dev.pem ]]; then
	echo "build: MCUboot signing key missing (keys/dev.pem)" >&2
	echo "  generate it once with: scripts/gen-keys.sh" >&2
	exit 2
fi

# west: run as a python module of the pythonEnv interpreter
# ("$PY_ENV/bin/python3" -m west), NOT via any `west` binary found in
# PATH. Every nix west launcher (the sandbox profile wrapper AND the
# pythonEnv's own bin/west) PREPENDS its own python bins to PATH when
# it runs — which makes sysbuild child images (mcuboot) resolve a bare
# python3 without jsonschema/click and die in boards.cmake's
# list_boards.py. The parent cmake is safe either way (west passes
# -DWEST_PYTHON); the children resolve python3 via PATH only, so the
# PATH must stay ours. Running the module directly launches no wrapper.
WEST=(python3)
if [[ -n "${PY_ENV:-}" && -x "$PY_ENV/bin/python3" ]]; then
	WEST=("$PY_ENV/bin/python3" -m west)
elif command -v west >/dev/null 2>&1; then
	WEST=(west)
else
	echo "build: west not found" >&2
	exit 3
fi

echo "==> ${WEST[*]} build ${EXTRA[*]} --sysbuild -b stm32h7b3i_dk -s app -d build"
"${WEST[@]}" build "${EXTRA[@]}" --sysbuild -b stm32h7b3i_dk -s app -d build \
	-- -DSHIELD=adafruit_winc1500
echo "==> built: build/mcuboot/zephyr/zephyr.elf (bootloader)"
echo "    build/app/zephyr/zephyr.signed.hex (app, signed)"
echo "    flash from the host with: scripts/flash.sh"
