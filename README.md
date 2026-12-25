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

## Current state — milestone 1 (boot through MCUboot)

The build is a **sysbuild**: one `just build` produces the MCUboot
bootloader (linked to the `mcuboot` partition) and the app (linked to
slot0, signed with imgtool, RSA2048). One `just flash` programs both
in dependency order. The internal-flash layout (2 MB, all boundaries
8 KB-sector aligned):

```
0x08000000  mcuboot  128 KB   0x08020000  slot0  952 KB (runs here)
0x0810E000  slot1    952 KB   0x081FE000  storage 8 KB
```

- `app/dtsi/ota-layout.dtsi` — the partition map, shared by both images
- `app/sysbuild.conf` + `app/sysbuild/mcuboot.conf` — sysbuild/MCUboot config
  (swap-using-move, RSA2048, serial recovery off in step 1)
- `app/sysbuild.cmake` — wires the signing key into both images
- `keys/dev.pem` — private signing key (git-ignored, keep a backup
  outside the repo); `keys/dev.pub` — public half MCUboot embeds

Console expectation after `just flash`: the MCUboot banner first
(`I: Starting bootloader`), then the app heartbeat
(`v0.1.0-mcuboot-slot0`).

## Development environment

Zephyr **v4.3.0** (pinned in `app/west.yml`) on the STM32H7B3I-DK,
built in the mysbx sandbox. The board is attached to the host; the
sandbox has no USB devices by design, so builds run sandbox-side and
flashing runs host-side.

```bash
# one-time in the sandbox: assemble the Zephyr SDK (~350 MB)
just sdk

# one-time: generate the MCUboot signing keys (RSA2048)
just keys

# one-time: fetch the Zephyr workspace (west init -l app && west update)
just west-update

# build (sysbuild: MCUboot + signed app for stm32h7b3i_dk)
just build                 # or: scripts/build.sh

# inspect the signed image header/TLVs (version, RSA signature)
just imginfo

# flash from the host — programs mcuboot + the signed app to slot0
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

The app is currently a heartbeat skeleton — `app/src/main.c` boots
under MCUboot, logs a versioned line, and sleeps. The OTA chain
continues per the milestones in the bootstrap file: WiFi bring-up
(adafruit_winc1500 shield), mcumgr over UDP, the first OTA round-trip,
and the revert test.
