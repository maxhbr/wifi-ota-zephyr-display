# NEW PROJECT — STM32H7B3I Discovery Kit — OTA over WiFi

Bootstrap file for a new, independent project. Goal of **Step 1**:
implement the full OTA chain on the STM32H7B3I Discovery Kit —
MCUboot in internal flash, app in slot0, pushing a signed image to
slot1 over WiFi (Adafruit WINC1500 shield), MCUboot-swap, boot, and
a revert test. Everything below was verified against the *exact*
Zephyr/MCUboot tree pinned in `zephyr-gps-tracker` (Zephyr v4.3.0,
MCUboot `96576b341ee19f1c3af6622256b0d4f3d408e1e3`); the file paths
referenced are in that tree.

## Hardware

- **Board**: STM32H7B3I-DK (`stm32h7b3i_dk`)
  - STM32H7B3LI: Cortex-M7 @ 280 MHz, **2 MB internal flash**, 286 KB
    DTCM + 1 MB AXI SRAM + 2×512 KB SRAM, FPU. Plenty for the
    network stack — no squeezing needed.
  - 512 Mbit MX25LM51245 OSPI NOR on the DK, memory-mapped at
    `0x90000000` (enabled in the board dts, 4 MB "nor" partition).
    Not needed by the OTA layout; keep for assets/data.
  - Arduino R3 header (`arduino_r3_connector.dtsi`) with `spi2` =
    `arduino_spi`, status okay, pinctrl present.
- **WiFi**: Adafruit WINC1500 shield on the Arduino header.
  Zephyr shield definition: `adafruit_winc1500` (needs D10 CS,
  D11/D12/D13 SPI, D5 RST, D6 EN, D7 IRQ — all mapped on this
  board, zero conflicts; its D4 MicroSD pin is unused).
  - WINC1500 is **EOL at Microchip**; fine for a research project,
    not for a product. SPI runs at 4 MHz → real-world ~0.5–1.5 Mbps;
    a 400 KB image transfer takes seconds to a minute.

## Software facts (verified in the Zephyr 4.3.0 tree)

- WiFi driver: `zephyr/drivers/wifi/winc1500` (`atmel,winc1500`,
  `WIFI_OFFLOAD`, full socket API). Vendor HAL ships in
  `modules/hal/atmel` (ASF wifi component) — already a west module.
  Region Kconfig: set `WIFI_WINC1500_REGION_EUROPE`.
- MCUboot: `bootloader/mcuboot` (west module, revision above) and
  it **already knows this board**:
  `bootloader/mcuboot/boot/zephyr/boards/stm32h7b3i_dk_stm32h7b3xx_ext_flash_app.conf`
  — but that is the *ext_flash_app* variant (`STM32_MEMMAP` +
  `BOOT_DIRECT_XIP`, app XIP from OSPI NOR). We deliberately do NOT
  use that variant in step 1 (see layout below).
- mcumgr: `MCUMGR_TRANSPORT_UDP` (default port **1337**),
  `MCUMGR_CMD_IMG` etc. in `zephyr/subsys/mgmt/mcumgr`. Host tool:
  `mcumgr` (Go, `go install github.com/apache/mynewt-mcumgr-cli/mcumgr@latest`)
  or `newtmgr`; not in nixpkgs — install via Go.
- Signing: `imgtool` from `bootloader/mcuboot/scripts/imgtool.py`
  (or `pip install imgtool`); wired into the build via
  `west sign -t imgtool`.

## Flash layout (step 1 choice: internal flash, swap-with-revert)

```
internal 2 MB flash (H7B3, dual bank):
  0x08000000  mcuboot      128 KB   (partition@0)
  0x08020000  image-0     952 KB   slot0, runs here   (partition@20000)
  0x08010E000 image-1     952 KB   slot1, OTA target  (partition@10E000)
```

Why internal slots and not the upstream `ext_flash_app` variant:
swap works on the H7 (unlike MCXN!) and gives **revert** — a failed
update automatically rolls back at the next boot. Slot sizes are far
beyond a typical app+netstack image (~400–500 KB). 8 KB-sector
alignment holds; adjust when the overlay is written (128 + 952 +
952 = 2032 KB; the remainder is margin — bank boundaries matter on
H7, check `flash-stm32` write granularity when writing the overlay).

MCUboot Kconfig (board conf + prj.conf):

```
CONFIG_BOOT_SWAP_TYPE_MOVE=y      # or SCRATCH; MOVE avoids a scratch sector
CONFIG_MCUBOOT_SIGNATURE_TYPE_RSA2048=y
CONFIG_BOOT_SERIAL=n              # step 2: add UART recovery as safety net
```

Key handling: generate once, keep the private key OUT of the repo
(e.g. `keys/dev.pem`, gitignored; commit only the public key
`keys/dev.pub` that MCUboot embeds):

```
west sign -t imgtool -- --key keys/dev.pem
imgtool keygen --key keys/dev.pem --type rsa-2048
imgtool getpub --key keys/dev.pem > keys/dev.pub
```

## The OTA chain (step 1 target flow)

```
laptop                          board
──────                          ─────
west build -b stm32h7b3i_dk ...
  + west sign -t imgtool
mcumgr image upload ──WiFi/UDP──► WINC1500 (SPI2) ──► app streams to slot1
mcumgr image list                              ◄── slot0 running, slot1 pending
mcumgr image confirm                           ◄── mark pending
reboot (mcumgr reset)            MCUboot: swap slot1→slot0, verify RSA sig, boot
                                 app: boot_confirm(), else next boot REVERTS
```

Transport choice for step 1: **mcumgr over UDP** (`SMP on UDP port
1337`) — no server code needed, the laptop pushes. (Device-initiated
HTTP pull from a server is the step-2 upgrade path; trust model is
identical either way: MCUboot verifies the signature at boot, no
matter how the bytes arrived.)

App-side config sketch (prj.conf):

```
CONFIG_BOOTLOADER_MCUBOOT=y
CONFIG_WIFI_WINC1500=y
CONFIG_WIFI_WINC1500_REGION_EUROPE=y
CONFIG_NET_IPV4=y CONFIG_NET_UDP=y CONFIG_NET_DHCPV4=y CONFIG_NET_SOCKETS=y
CONFIG_MCUMGR=y CONFIG_MCUMGR_TRANSPORT_UDP=y CONFIG_MCUMGR_TRANSPORT_UDP_IPV4=y
CONFIG_MCUMGR_CMD_IMG=y CONFIG_MCUMGR_CMD_OS=y CONFIG_IMG_MANAGER=y
CONFIG_STREAM_FLASH=y CONFIG_FLASH_MAP=y
```

(WiFi join is app code: `wifi_mgmt` connect to the AP with SSID/
pass from Kconfig or a shell; DHCP gives the board an IP, print it
on the console so `mcumgr` can target it.)

## Bring-up milestones (verify each before the next)

1. **Boot through MCUboot** (no WiFi, no OTA): flash MCUboot, flash
   the *signed* app to slot0, console shows the MCUboot banner and
   the app's version heartbeat. Ports the `boards/*.conf` and the
   partition overlay — this is the only genuinely new plumbing.
2. **WiFi up**: `adafruit_winc1500` shield + `wifi connect`,
   DHCP lease, print the IP. (Radio bring-up, not OTA logic.)
   Implemented: shield enabled via `-DSHIELD=adafruit_winc1500`
   (spi2, irq/reset/enable on arduino D7/D5/D6), credentials from
   `.env` baked in at configure time (`app/src/wifi_credentials.h`,
   git-ignored), EU regulatory region, entropy from the H7 TRNG
   (the board dts ships the rng node disabled — enabled in the app
   overlay). The heartbeat shows the state machine:
   DOWN → CONNECTING → ASSOCIATED → UP+IP. The WINC1500 driver has
   no `.iface_status` mgmt op, so there is no runtime RSSI query.
3. **mcumgr over UDP**: `mcumgr echo`/`image list` reach the board.
4. **First OTA round-trip**: build v2 (bump a version string),
   sign, upload to slot1, confirm, reset, verify the heartbeat
   shows v2. Then `boot_write_img_confirmed()` only after a self-
   test passes.
5. **Revert test**: flash a deliberately broken v3 (e.g. abort in
   main), let MCUboot boot it unconfirmed, watchdog/reset → next
   boot rolls back to v2 automatically. This is the payoff of the
   swap layout and the proof the chain is production-shaped.

## Repo bootstrap (mirror the zephyr-gps-tracker bench)

Proven workflow to copy: west workspace at the repo root
(`app/west.yml` with `revision: v4.3.0`, `import: true`),
`scripts/build.sh` + `just` recipes + `nix run .#…` flake apps,
`scripts/flash.sh` on the host (runner: pyocd or openocd — H7 has
mainline OpenOCD support; no proprietary LinkServer needed),
`scripts/attach.sh` for bounded console captures, and
`scripts/log-run.sh`-style `__logs/` with `-- END --` termination.
The zephyr-gps-tracker `AGENTS.md` (mysbx sandbox: no USB, builds
sandbox-side, flash/console host-side) applies unchanged.

Flash tooling note: the STM32H7B3I-DK's onboard ST-LINK gives three
runners out of the box (`board.cmake` wires stm32cubeprogrammer
with the MX25LM51245G external loader for the MEMMAP variant,
openocd, and jlink). For the internal-flash layout plain `openocd`
works with the ST-LINK; no proprietary tools and no CMSIS pack
fetching needed (unlike the MCXN pyocd route).

## Known pitfalls

- **Sysbuild key wiring** (hit in milestone 1): sysbuild's stock glue
  forwards `SB_CONFIG_BOOT_SIGNATURE_KEY_FILE` to both images by
  appending to each image's CONFIG property, written out as the
  child's `.config.sysbuild`, which the child Kconfig pass merges
  LAST — it beats defconfig, prj.conf and even CLI `-D` assignments.
  Any earlier append (e.g. from `app/sysbuild.cmake`
  `set_property(APPEND_STRING ... CONFIG ...)`) LOSES for the app
  image: the app gets signed with MCUboot's default
  `root-rsa-2048.pem` while the bootloader embeds our key →
  "Image in the primary slot is not valid!". The override that
  wins is an `IMAGE_CONF_SCRIPT` entry appended AFTER the stock
  scripts (`app/sysbuild/signing-key.cmake`, registered from
  `app/sysbuild.cmake`). Verify offline before flashing:
  `imgtool.py verify -k keys/dev.pem build/app/zephyr/zephyr.signed.bin`.
- **Stale trailer bytes**: openocd `flash write_image erase` erases
  only the sectors it writes; MCUboot's per-slot trailer (last
  sector of each slot) lives far beyond the flashed image. Factory
  demo / pre-MCUboot firmware leaves garbage there →
  "Primary image: magic=bad" (bootable but can skew swap/revert).
  `just erase` (openocd `stm32h7x mass_erase 0`) once before the
  first MCUboot flash fixes it.
- **Shield CS polarity**: the upstream adafruit_winc1500 shield
  overlay declares `cs-gpios = <... D10 0>` — GPIO_ACTIVE_HIGH,
  inverted (CS idles low = chip selected; driven high = deselected
  mid-transaction). Every SPI transaction hits the WINC as garbage,
  and `wait_for_bootrom()` polls an efuse-done register in an
  UNBOUNDED while(1) — the app hangs in winc1500_init()
  (POST_KERNEL, before the boot banner) and the console stays
  blank. Fixup overlay: `app/boards/shield-winc1500-fixup.overlay`
  (ACTIVE_LOW | PULL_UP, like every other arduino SPI shield and
  Zephyr's own reel_board WINC1500 wiring), applied via
  EXTRA_DTC_OVERLAY_FILE from app/CMakeLists.txt.
- **Silent early hangs**: with deferred logging, anything that hangs
  before `boot_banner()` (all PRE/POST_KERNEL device init) loses the
  whole buffer — a blank console. Bring-up uses
  CONFIG_LOG_MODE_IMMEDIATE + driver LOG_LEVEL_DBG so a hang leaves
  the last step on the console (prj.conf "verbose startup" block).
- **Sysbuild pristine gotcha**: on a pristine configure, SHIELD is
  not yet in the child's CMake cache before find_package(Zephyr)
  (the boilerplate materializes it from the sysbuild cache) — code
  that must run before the boilerplate reads it from SYSBUILD_CACHE
  (see app/CMakeLists.txt).
- **Solder bridges**: ST DKs route some Arduino header pins through
  SB bridges (the board dts comments mention SB3–SB5 for CAN). If
  SPI2 or D10–D13 is dead on the shield, check the SBs in the DK
  user manual before debugging software.
- **STM32 dual-bank quirks**: with 2 MB internal flash, verify the
  swap algorithm's bank handling (MCUboot knows H7; the ext_flash
  conf suggests upstream mostly tested XIP here — internal-slot
  swap on this exact SoC is the one place to test early and hard;
  milestone 5's revert test is where it would break).
- **Region config**: the WINC1500 firmware enforces regulatory
  channels; set `WIFI_WINC1500_REGION_EUROPE` for EU use or the
  module may refuse the wrong channels.
- **imgtool version**: use the one from the pinned MCUboot
  (`bootloader/mcuboot/scripts/imgtool.py`) — header format
  versions must match MCUboot's parser.
- **UDP/SMP MTU**: WINC1500 SPI at 4 MHz limits packet size; if
  uploads stall, lower the SMP MTU (`MCUMGR_TRANSPORT_UDP_MTU`)
  before suspecting the driver.

## Step 2 candidates (not now)

- HTTP-pull from an update server (device-initiated; TLS) replacing
  the laptop push
- MCUboot serial recovery over the ST-LINK VCP as a rescue path
- Moving slots to OSPI XIP (`ext_flash_app` variant) if the app
  outgrows 952 KB
- Power-fail-in-the-middle-of-swap soak test (swap-move is designed
  to survive it; prove it)
