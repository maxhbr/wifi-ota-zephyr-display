# Entry points for the wifi-ota-zephyr-display bench. The scripts under
# scripts/ own the logic; these recipes only dispatch to them (and to
# the nix apps, which wrap the same scripts). Builds run sandbox-side,
# flashing runs host-side — see README.md "Development environment".
#
# Interesting recipes (build, flash, the flash-console-* and attach-*
# loops) log their full stdout/stderr to __logs/<timestamp>-<recipe>.log
# via scripts/log-run.sh, so a bench run leaves a durable record of what
# happened — including what openocd and the board printed. Every log ends
# with a final "-- END --" line: a log without it was cut short (crash,
# kill -9, power loss), one with it is complete.

default:
    @just --list

# Bootstrap the Zephyr SDK (one-time, ~350 MB download)
sdk:
    ./scripts/fetch-zephyr-sdk.sh

# Generate the MCUboot signing keys (one-time; keys/dev.pem is
# git-ignored, only the public half keys/dev.pub is committed)
keys:
    ./scripts/gen-keys.sh

# Build the app (stm32h7b3i_dk) — sysbuild: mcuboot bootloader + the
# signed app (slot0) in one build/
build *args:
    ./scripts/log-run.sh just-build ./scripts/build.sh {{ args }}

# Force a clean configure
pristine:
    ./scripts/log-run.sh just-pristine ./scripts/build.sh --pristine

# Fetch the WINC1500 firmware image (one-time; 400 KB, sha256-pinned).
# Needed only for `just updater-build` — the factory firmware on the
# Adafruit shield is older than the driver, see
# app/src/winc1500_fw_updater.c.
winc-fw:
    ./scripts/fetch-winc1500-fw.sh

# Build the one-shot WINC1500 firmware updater (the app main is
# replaced by a burner that flashes 19.5.2 into the shield's own SPI
# flash over the STM32's SPI link — no host bridge needed). Requires
# `just winc-fw` first (or run via updater-flash-console-60s, which
# depends on both). After it ran once, a normal `just flash` rebuilds
# and reflashes the real WiFi app.
updater-build:
    ./scripts/log-run.sh just-updater-build ./scripts/build.sh --updater

# Host-side: build + flash the updater, then capture 180 s of console —
# the full bench loop for the one-shot burn. 180 s (not 60): the burn
# itself is fast, but phase 5 re-boots the chip through bootrom +
# firmware load before the verdict prints, and the whole run (with
# evidence) belongs in one durable log.
updater-flash-console-180s *args: sdk winc-fw
    ./scripts/build.sh --updater
    ./scripts/flash.sh
    ./scripts/log-run.sh just-updater-flash-console-180s ./scripts/attach.sh 180 {{ args }}

# Short variant for quick checks
updater-flash-console-60s *args: sdk winc-fw
    ./scripts/build.sh --updater
    ./scripts/flash.sh
    ./scripts/log-run.sh just-updater-flash-console-60s ./scripts/attach.sh 60 {{ args }}

# Flash the STM32H7B3I-DK from the host (openocd over the onboard
# STLINK-V3E probe — mainline OpenOCD has H7 support, no proprietary
# tools and no CMSIS pack fetching needed). Ensures the SDK is patched
# for this environment and the app is built first — both dependencies
# are incremental/idempotent, so they cost ~nothing when already done
# and only do work when necessary (an SDK assembled with an outdated
# patch style is repaired in place, no re-download).
flash *args: sdk build
    ./scripts/log-run.sh just-flash ./scripts/flash.sh {{ args }}

# Host-side: flash (with the same build prerequisite), then
# connect the serial console (tio, interactive — quit: ctrl-t q)
flash-console: sdk build
    ./scripts/flash.sh --tio

# Host-side: flash, then capture the console for a bounded time and
# detach automatically — the full hands-free bench loop. Extra args
# (device) forward to attach.sh.
flash-console-60s *args: sdk build
    ./scripts/flash.sh
    ./scripts/log-run.sh just-flash-console-60s ./scripts/attach.sh 60 {{ args }}

flash-console-10s *args: sdk build
    ./scripts/flash.sh
    ./scripts/log-run.sh just-flash-console-10s ./scripts/attach.sh 10 {{ args }}

# Host-side: attach to the serial console for a bounded time, then
# detach automatically. `attach-60s` is the default look (extra arg:
# device), `attach-10s` the quick check — both forward any further
# args (duration first, then device) to the script.
attach-60s *args:
    ./scripts/log-run.sh just-attach-60s ./scripts/attach.sh 60 {{ args }}

attach-10s *args:
    ./scripts/log-run.sh just-attach-10s ./scripts/attach.sh 10 {{ args }}

# Host-side: mass-erase the whole internal flash (2 MB, both banks).
# openocd's flash write only erases the sectors it writes, but MCUboot
# keeps swap bookkeeping (the trailer) in the LAST sector of each
# slot — the ST factory demo leaves garbage there, which shows up as
# "Primary image: magic=bad" and can skew swap/revert decisions.
# Run once before the first MCUboot flash (and after any non-MCUboot
# firmware was on the chip).
erase:
    ./scripts/erase-flash.sh

# Fetch the Zephyr workspace (one-time; idempotent when already initialized)
west-update:
    #!/usr/bin/env bash
    set -euo pipefail
    if [ ! -d .west ]; then
        west init -l app
    fi
    west update

# Print the shell environment west/cmake need (source: eval "$(just env)")
env:
    @echo 'source scripts/zephyr-env.sh'

# Alias for `just build` used most often
run *args: build
    @echo "built; flash from the host with: just flash"

# Push a chat bubble to the board (POST /msg). The board's IP is
# the DHCP lease; find it on the status page or in the boot log.
#   just notify-msg 192.168.1.76 hello display
#   just notify-msg 192.168.1.76 -t 30 vanishes after 30 s
notify-msg ip *text:
    python3 scripts/notify.py msg {{ ip }} {{ text }}

# Push a fullscreen image (POST /img, converted to raw RGB565
# 480x272 by the script — Pillow opens anything). Stays on the
# panel until the next /img, a /msg, or its x button.
#   just notify-img 192.168.1.76 photo.jpg
#   just notify-img 192.168.1.76 -t 10 photo.jpg
notify-img ip *path:
    python3 scripts/notify.py img {{ ip }} {{ path }}

# Dump the signed app image header/TLVs (version, signature) —
# the quick check that the OTA payload is what we think it is
imginfo:
    ./scripts/zephyr-env.sh >/dev/null
    python3 bootloader/mcuboot/scripts/imgtool.py dumpinfo build/app/zephyr/zephyr.signed.bin
