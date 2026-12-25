#!/usr/bin/env bash
# Mass-erase the STM32H7B3I-DK internal flash (both banks, 2 MB) via
# openocd over the onboard STLINK-V3E — run from the HOST (the mysbx
# sandbox has no USB; see AGENTS.md).
#
#   scripts/erase-flash.sh         # erase + verify + reset run
#
# WHY this exists: openocd's `flash write_image erase` (what west
# flash / the openocd runner uses) erases ONLY the sectors the image
# covers. MCUboot keeps per-slot bookkeeping in the LAST sector of
# each slot (the "trailer": magic, swap_type, copy_done, image_ok)
# far beyond the flashed image's end — on this board those regions
# still hold ST factory-demo garbage. The first milestone-1 boot
# logged "Primary image: magic=bad" for exactly that reason (it
# survived because the swap decision still read "none", but garbage
# copy_done/image_ok can silently alter swap and revert decisions).
# A deterministic OTA chain starts from a fully erased chip.
#
# Run ONCE before the first MCUboot flash (or any time the trailer
# regions are suspect, e.g. after ST demo firmware or pre-MCUboot
# experiments):  just erase   (or scripts/erase-flash.sh)
set -euo pipefail

# --help only prints the doc block
case "${1:-}" in
	-h|--help)
		awk '/^#!/ { buf = "" } { buf = buf $0 "\n" } END { printf "%s", buf }' "$0" |
			sed '/^#!/d; s/^# \{0,1\}//' | sed '/^set /,$d'
		exit 0
		;;
	*) ;;
esac

repo_root() {
	local cand
	for cand in "${REPO_ROOT:-}" "$(cd "$(dirname "${BASH_SOURCE[0]:-.}")/.." 2>/dev/null && pwd)" "$PWD"; do
		if [[ -n "$cand" && -d "$cand/app" && -d "$cand/scripts" ]]; then
			printf '%s\n' "$cand"
			return 0
		fi
	done
	return 1
}
if ! REPO_ROOT=$(repo_root); then
	echo "erase-flash: cannot find the checkout" >&2
	exit 2
fi
cd "$REPO_ROOT" || exit 1

if ! command -v openocd >/dev/null 2>&1; then
	echo "erase-flash: openocd not found" >&2
	echo "  run via the flake (nix run .#flash provides it) or install openocd" >&2
	exit 3
fi

# Same probe config the flash runner uses (support/openocd.cfg from the
# board: stlink-dap, connect under reset, stm32h7x target). The H7 has
# dual banks; `stm32h7x mass_erase 0` is the flash driver's own command
# (bank 0 = all banks → the whole 2 MB).
CFG="$REPO_ROOT/zephyr/boards/st/stm32h7b3i_dk/support/openocd.cfg"
[[ -f "$CFG" ]] || { echo "erase-flash: board openocd.cfg missing at $CFG" >&2; exit 4; }

echo "==> openocd mass erase (stm32h7x mass_erase 0 — both banks, 2 MB)"
openocd -f "$CFG" \
	-c 'init' \
	-c 'reset halt' \
	-c 'stm32h7x mass_erase 0' \
	-c 'reset run' \
	-c 'shutdown'
echo "==> done. Flash and boot are now erased; flash MCUboot+app: scripts/flash.sh"
