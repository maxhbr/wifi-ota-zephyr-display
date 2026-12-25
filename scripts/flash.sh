#!/usr/bin/env bash
# Flash the built image (build/zephyr/zephyr.elf) to the STM32H7B3I-DK
# from the HOST. west reads board and runner configuration from the
# build directory's runners.yaml — no -b here.
#
# The mysbx sandbox cannot reach the board (no USB devices in the
# sandbox by design) — run this from the host, where the board is
# attached.
#
# The default runner is openocd over the onboard STLINK-V3E probe:
# mainline OpenOCD has H7 support (board support/openocd.cfg wires
# stlink-dap + stm32h7x, connect under reset), the config ships in
# nixpkgs, and no proprietary tool or CMSIS pack fetch is needed
# (unlike pyocd on the FRDM-MCXN947 bench). Zephyr's board default
# stm32cubeprogrammer is deliberately NOT used: it is ST-proprietary
# and only matters for the OSPI MEMMAP variant (extload loader),
# which the internal-flash OTA layout does not need.
#
#   scripts/flash.sh            # program + verify + reset (openocd)
#   scripts/flash.sh --tio      # ... then connect the console
#   FLASH_RUNNER=jlink scripts/flash.sh   # external J-Link
#   nix run .#flash             # same, via the nix app
#
# Console: ST-LINK USB-C → /dev/ttyACM0-ish (minicom / tio), 115200 8N1
# (USART1 PA9/PA10 is wired to the STLINK-V3E VCP).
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

TIO=0
for arg in "$@"; do
	case "$arg" in
		--tio) TIO=1 ;;
		*) echo "flash: unknown argument: $arg (expected: [--tio])" >&2; exit 2 ;;
	esac
done

# Repo root, the same way build.sh does it — find the checkout by
# shape, then require the built image separately (a checkout without a
# build is a different problem than no checkout at all).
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
	echo "flash: cannot find the checkout (looked at \$REPO_ROOT, $(dirname "${BASH_SOURCE[0]}")/.., \$PWD)" >&2
	echo "  run this from the repository root, or set REPO_ROOT" >&2
	exit 2
fi
cd "$REPO_ROOT" || exit 1

# runners.yaml is what west genuinely needs (it names the image files
# and the flash order — sysbuild flashes mcuboot first, then the app);
# the elf check is the sanity proxy for a completed build.
APP_IMG_DIR="build/app"
if [[ ! -f "$APP_IMG_DIR/zephyr/runners.yaml" || ! -f "$APP_IMG_DIR/zephyr/zephyr.elf" ]] \
		|| [[ ! -f build/mcuboot/zephyr/zephyr.elf ]]; then
	echo "flash: no built image ($APP_IMG_DIR/zephyr/runners.yaml, zephyr.elf or build/mcuboot missing) in $REPO_ROOT" >&2
	echo "  build first: scripts/build.sh (or nix run .#build)" >&2
	exit 2
fi

if ! command -v west >/dev/null 2>&1 \
		&& ! python3 -c 'import west' >/dev/null 2>&1; then
	echo "flash: west not found on the host" >&2
	echo "  install west/Zephyr (or run via nix run .#flash)" >&2
	exit 3
fi

# `west flash` takes no -b: the board and runner args are recorded by the
# build in build/zephyr/runners.yaml (the stm32h7b3i_dk board.cmake wires
# openocd with --target-handle=_CHIPNAME.cpu0 and support/openocd.cfg).
#
# west runs as a python module of the pythonEnv interpreter when
# available (see scripts/build.sh for why: every nix west launcher
# prepends its own pythons to PATH, which breaks sysbuild child images
# during the flash step's rebuild). On the host without the env, plain
# `west` is used.
WEST=(west)
if [[ -n "${PY_ENV:-}" && -x "$PY_ENV/bin/python3" ]] \
		&& "$PY_ENV/bin/python3" -c 'import west' >/dev/null 2>&1; then
	WEST=("$PY_ENV/bin/python3" -m west)
fi

# Default runner: openocd (see header). FLASH_RUNNER overrides it.
RUNNER="${FLASH_RUNNER:-openocd}"

echo "==> ${WEST[*]} flash -d build -r $RUNNER"
"${WEST[@]}" flash -d build -r "$RUNNER"

echo "==> done."

if [[ "$TIO" == 1 ]]; then
	if ! command -v tio >/dev/null 2>&1; then
		echo "flash: tio not found (nix run .#flash provides it)" >&2
		exit 4
	fi
	# the console enumerates as the first free ttyACM device, which is
	# usually ttyACM0 but not guaranteed
	TTY=""
	for d in /dev/ttyACM*; do
		[[ -e "$d" ]] && { TTY="$d"; break; }
	done
	if [[ -z "$TTY" ]]; then
		echo "flash: no /dev/ttyACM* device found — connect the ST-LINK USB-C cable" >&2
		exit 5
	fi
	echo "==> tio $TTY (115200 8N1; quit: ctrl-t q)"
	exec tio "$TTY"
fi

echo "    console: ST-LINK USB-C → tio /dev/ttyACM0 (115200 8N1)"
