# wifi-ota-zephyr-display

## Goal

Implement the full OTA chain on the STM32H7B3I Discovery Kit: MCUboot
in internal flash, the app in slot0, a signed image pushed to slot1
over WiFi (Adafruit WINC1500 shield on the Arduino header), MCUboot
swap, boot, and a revert test.

The full plan — hardware, verified Zephyr v4.3.0 driver/mcumgr/MCUboot
facts, flash layout, bring-up milestones, and known pitfalls — lives
in [NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md](NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md).

This is a spinoff of the sibling `zephyr-gps-tracker` bench with the
same infrastructure (scripts, justfile, nix flake) but a totally
different goal.

## Development environment

Zephyr **v4.3.0** (pinned in `app/west.yml`) on the STM32H7B3I-DK,
built in the mysbx sandbox. The board is attached to the host; the
sandbox has no USB devices by design, so builds run sandbox-side and
flashing runs host-side.

```bash
# one-time in the sandbox: assemble the Zephyr SDK (~350 MB)
just sdk

# one-time: fetch the Zephyr workspace (west init -l app && west update)
just west-update

# build (default app target: stm32h7b3i_dk)
just build                 # or: scripts/build.sh

# flash from the host — ensures the app is built first (the step
# skips when already done)
just flash                 # or: scripts/flash.sh

# bounded console capture (60 s, then detaches; extra args override —
# duration first, then device)
just attach-60s            # or: scripts/attach.sh 10 /dev/ttyACM1

# the full hands-free bench loop: flash, then capture the console
# bounded and detach automatically
just flash-console-60s     # or: just flash-console-10s
```

Every `just build` / `just flash` / `flash-console-*` / `attach-*` run
mirrors its full stdout/stderr into `__logs/<timestamp>-<recipe>.log`
(git-ignored) — the terminal output stays live, the log is the durable
record of what the toolchain, openocd and the board printed. Each log
ends with `-- END --`: a log without that line was cut short (crash,
kill -9, power loss), a log with it is complete; the `-- rc=N` line
above it carries the command's exit status.

The same scripts are available as `nix run .#build` / `.#flash` /
`.#fetch-zephyr-sdk` / `.#attach`; `.#flash -- --tio` connects the
console afterwards (ST-LINK USB-C cable → `/dev/ttyACM0`, 115200 8N1).

The flash runner is **openocd** (in nixpkgs): mainline OpenOCD has
STM32H7 support, and the board's Zephyr `support/openocd.cfg` wires
the onboard STLINK-V3E (stlink-dap, connect under reset, stm32h7x
target) — no proprietary tools and no CMSIS pack fetching needed
(unlike the pyocd route on the MCXN bench). Zephyr's board default
`stm32cubeprogrammer` is deliberately not used; it only matters for
the OSPI MEMMAP variant, which the internal-flash OTA layout does not
need. `FLASH_RUNNER=jlink` remains available for an external J-Link.

The app is currently empty — `app/src/main.c` boots, logs a version
line, and sleeps. The OTA chain is built on this skeleton step by step
per the milestones in the bootstrap file.
