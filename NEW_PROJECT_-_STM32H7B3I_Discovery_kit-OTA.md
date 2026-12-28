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

### Milestone 3 status: mcumgr-over-UDP is blocked by the WINC1500
   driver, not by config (verified 2025-12, Zephyr v4.3.0 tree)

The v4.3.0 symbols differ from the sketch above: the transport is
`MCUMGR_TRANSPORT_UDP` (+`_IPV4`, port 1337 default, auto-start at
boot on NET_EVENT_IF_UP — no app code needed), but the command
groups are `MCUMGR_GRP_IMG`/`MCUMGR_GRP_OS` (the doc's
`MCUMGR_CMD_IMG`/`MCUMGR_CMD_OS` do not exist in v4.3.0), and `MCUMGR`
needs `CONFIG_ZCBOR=y` explicitly. That part is fine.

The blocker is the driver's receive path. The transport's
`smp_udp_receive_thread()` calls `zsock_recvfrom()` to get both the
request and the sender's address (it must `sendto()` the reply
there). Over the legacy net_offload API the socket layer fills the
source address from `pkt->remote` (set by the driver) or from a
connected context — `sock_get_offload_pkt_src_addr()` returns
`-ENOTSUP` otherwise and the datagram is dropped
(`subsys/net/lib/sockets/sockets_inet.c`). The winc1500 driver
never sets `pkt->remote`/`pkt->family`: `handle_socket_msg_recv()`
ignores the `strRemoteAddr` the ASF firmware delivers with every
recv reply, and the driver uses plain `recv()` (not the chip's
`recvfrom`), on a socket that is bound but never connected. The
result, verified on native_sim with a mock net_offload driver that
reproduces the winc1500 rx path exactly (rx pkt via
`net_pkt_rx_alloc_on_iface()`, no family, no remote) and the real
`smp_udp.c` bound to it: every datagram fails recvfrom with
ENOTSUP (errno 95) and is dropped — `mcumgr echo` can never get a
reply. Same behavior confirmed in the v3.0.0 socket layer, and the
driver is unchanged through v4.4.0, after which upstream *removed*
it (deprecated for lack of a maintainer).

Second latent driver bug found on the way: for UDP sockets the ASF
hands out socket IDs 7..10 (`u8SockID + TCP_SOCK_MAX`, TCP_SOCK_MAX=7),
but the driver indexes `socket_data[sock]` — an array sized
`WIFI_WINC1500_OFFLOAD_MAX_SOCKETS` (default 2). The first UDP
socket alone indexes `socket_data[7]` — out of bounds. The driver
has only ever been exercised with one TCP socket.

Decision (2025-12): option 1 is taken. The zephyr tree is patched
via `patches/0001-winc1500-fix-udp-recv-path.patch` (git
format-patch style, ~64 added lines in
`drivers/wifi/winc1500/wifi_winc1500.c`), applied to the checkout's
working tree — never committed in the zephyr repo — by
`scripts/apply-patches.sh`, which `scripts/build.sh` runs before
every build (idempotent: `git apply --reverse --check` detects
already-applied patches). The patch fixes exactly the three points
above: `handle_socket_msg_recv()` copies the ASF's `strRemoteAddr`
into the rx pkt (`net_pkt_set_family(AF_INET)` +
`net_pkt_set_remote_address()`, building the `sockaddr_in`
explicitly because the ASF never fills `sin_family`),
`winc1500_recv()` arms the chip's `recvfrom()` for UDP sockets
(TCP keeps `recv()`), and `socket_data[]` is sized
`TCP_SOCK_MAX + UDP_SOCK_MAX` with a bounds check in
`winc1500_get()`. Options kept for the record:

Options (need a human decision — none are "just config"):
1. Patch the zephyr tree (repo already carries one uncommitted
   zephyr-tree diagnostic patch as precedent): in
   `handle_socket_msg_recv()`, copy `pstrRx->strRemoteAddr` into
   `pkt->remote` (+ family), call `winc1500_socket_recvfrom()`
   instead of `recv()`, and size `socket_data[]` for the ASF IDs
   (`TCP_SOCK_MAX + UDP_SOCK_MAX` or reject IDs past the array).
   ~20 lines, but it is exactly the "do not rewrite the driver"
   boundary; upstream removed the driver so there is nothing to
   upstream to.
2. Switch the shield for a socket-offload driver with a maintainer
   (esp32/esp_at/nxp simplelink-class) and keep milestones 4-5.
3. Re-evaluate the transport: MCUboot *serial* recovery over the
   ST-LINK V3E VCP (`MCUMGR_TRANSPORT_UART`, already supported by
   the board's `zephyr,uart-mcumgr` chosen node) works without the
   WiFi socket path and unblocks the OTA chain — but it changes the
   demo story (laptop cable instead of over-the-air).

### Milestone 4 status: the first OTA round-trip PASSED over the
   air (verified live, 2025-12-25)

The full chain ran against the board at 192.168.1.76, no cable
involved: upload a signed v0.2.0 to slot1 over
SMP/UDP/WiFi/WINC1500, mark it pending-test, reset, MCUboot swaps
slot1→slot0, the new image boots, brings up WiFi+DHCP and
self-confirms. `scripts/smp-probe.py` grew the subcommands that
drove it (`state`, `upload`, `test`, `reset`, plus `echo` and
`confirm`):

    python3 scripts/smp-probe.py state  192.168.1.76
    python3 scripts/smp-probe.py upload 192.168.1.76 \
        build/app/zephyr/zephyr.signed.bin          # 137 chunks, 0 retries
    python3 scripts/smp-probe.py test   192.168.1.76 <sha256-hex>
    python3 scripts/smp-probe.py reset  192.168.1.76
    python3 scripts/smp-probe.py state  192.168.1.76   # after ~15 s + ~20 s

Before/after (image list, the oracle for the whole milestone —
the console is not needed):

    before: slot 0 v0.1.0 [active|confirmed]   (slot 1: empty)
    after upload+test: slot 0 v0.1.0 [active|confirmed];
                       slot 1 v0.2.0 [pending]
    after reset (~15 s): slot 0 v0.2.0 [active|confirmed];
                         slot 1 v0.1.0

The `[confirmed]` on v0.2.0 within ~20 s of boot is the app's
milestone-4 self-confirm doing its job (WiFi+DHCP passed, then
`boot_write_img_confirmed()`), exactly as designed — so the
earlier "image confirm write failed (4)" seen on the directly
direct-flashed v0.1.0 does not reproduce on the swapped image.
Upload facts: 139284-byte signed image, 1024-byte data chunks
(1100-byte datagrams, well under the 1500 MTU), 10 ms pacing,
137 datagrams, zero retries or drops — the WINC1500 single-RX-
buffer hazard (BUF_CTR=1) never bit at this rate; `--chunk` and
`--pacing-ms` exist if it ever does.

Wire-protocol notes recorded for the next round (all verified in
the v4.3.0 tree, see the script docstring): ops READ=0/RSP=1,
WRITE=2/RSP=3; upload is IMG id 1 WRITE `{image:0, data, off,
len[, sha]}` with `image:0` = auto-select the unused slot (never
hardcode slot 1), replies `{off:N}`; errors are `{err:{group,rc}}`
(not a bare `rc` — LEGACY_RC_BEHAVIOUR is off); the v4.3.0 state
write has NO "test" key — `{hash, confirm:false}` marks
pending-test, `{hash, confirm:true}` (or hash-less) confirms;
OS reset is id 5 WRITE with an empty map, replies `{}` then
reboots from the workqueue. The board's SMP replies use
*indefinite-length* CBOR maps (`0xbf ... 0xff`), which the
hand-rolled decoder handles alongside definite-length forms.

### Milestone 5 status: the revert test PASSED — a broken OTA
   image auto-reverted with zero human interaction (verified live,
   2025-12-25)

The final link in the chain: a *deliberately broken* v0.3.0 was
pushed over the air, marked pending-test, and reset into. It
failed before WiFi association, never self-confirmed, and MCUboot
rolled the board back to v0.2.0 on its own. Nobody touched the
board; nobody attached a cable; the bench tool alone drove the
whole experiment.

**The fault mechanism, and why.** The broken v0.3.0 was a
throwaway (never committed): after registering the mgmt callbacks
but *before* `wifi_connect()`, it logged a marker and warm-reset:

```c
LOG_ERR("BROKEN v0.3.0: reverting on next boot (unconfirmed)");
sys_reboot(SYS_REBOOT_WARM);
```

`k_panic()` was considered and rejected as the sole fault:
Zephyr's default fatal-error policy (`k_sys_fatal_error_handler`
returns, `CONFIG_MULTITHREADING=y`) merely *aborts the faulting
thread* — the main thread dies, the kernel keeps scheduling, and
the board sits unconfirmed-but-alive instead of rebooting. There
is no `CONFIG_RESET_ON_FATAL_ERROR` in this build to turn a panic
into a reset, and a hung board would have needed a human
power-cycle — not a fully remote test. `sys_reboot(SYS_REBOOT_WARM)`
is the honest equivalent: the image still fails before WiFi
association (so it never reaches the milestone-4 self-confirm in
`ipv4_event_handler` — the self-test is WiFi+DHCP), and the reset
itself is exactly MCUboot's revert trigger: swap-type TEST
semantics mean *any* reset of an unconfirmed image reverts on the
next boot. The warm reboot plays the doc's "watchdog/reset" role.

The throwaway differed from the committed v0.2.0 only in:
`CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION="0.3.0"` (prj.conf),
`APP_VERSION "v0.3.0-broken-mcuboot-ota"`, the `#include
<zephyr/sys/reboot.h>`, and the two fault lines above — dropped
with `git checkout` immediately after the PASS, and the tree
rebuilt back to v0.2.0 (`scripts/build.sh`; imgtool rule back to
`--version 0.2.0`).

The run (all against 192.168.1.76, SMP/UDP 1337):

    state   # before: slot 0 v0.2.0 [active|confirmed]
            #        slot 1: v0.1.0 (leftover from milestone 4)
    upload build/app/zephyr/zephyr.signed.bin   # 138124 B, 135 chunks, 0 drops
    state   # slot 1: v0.3.0 (upload overwrote the old v0.1.0)
    test    f1fed9aa…7767e23aa   # slot 1 v0.3.0 [pending]
    reset   # reply {}, board goes away
    state   # poll every 3 s — answered on the FIRST poll (t+3 s)
    echo    # SMP serving from v0.2.0 again

Before/after (the oracle — console never needed):

    before: slot 0 v0.2.0 [active|confirmed]; slot 1: v0.1.0
    after upload: slot 0 v0.2.0 [active|confirmed];
                  slot 1 v0.3.0 (no marks — fresh upload)
    after test: slot 0 v0.2.0 [active|confirmed];
                slot 1 v0.3.0 [pending]
    after reset + 3 s: slot 0 v0.2.0 [active|confirmed];
                       slot 1 v0.3.0 (no marks — pending consumed)
    after +20 s more: unchanged, and `echo` answers

Reading the after-state: the `[pending]` flag on slot 1 is
gone (the swap consumed it), slot 0 is v0.2.0 again — MCUboot
swapped v0.3.0 in, the broken image warm-reset unconfirmed,
and the *next* boot reverted. `[active|confirmed]` on v0.2.0
means the reverted image re-ran its self-test (WiFi+DHCP) and
re-confirmed itself — so the chain is not just alive, it is
*permanent again*, ready for the next OTA. Total board downtime
observed: ≤ 3 s (one poll interval — swap, broken boot,
revert, wifi-up, smp-up all inside it; `CONFIG_MCUMGR_GRP_OS_RESET_MS=250`
plus MCUboot's two swap passes are that fast). Upload facts:
138124-byte signed image, 1024-byte chunks, 10 ms pacing,
135 datagrams, zero retries — same profile as milestone 4.

That closes the milestone list: every step of the OTA chain —
bootloader, swap, over-the-air push, self-confirm, and now
auto-revert of a bad image — is proven on the real board.

## Milestone 6 (status display) and Milestone 7 (notification display)

Milestone 6 put the board's own 480x272 TFT to work: LTDC + LVGL,
RGB565, framebuffer auto-placed in SDRAM2. The status screen shows
title, big WiFi verdict, State/SSID/IP rows; the heartbeat mirrors
its state to it via `ui_update_wifi()` (strcmp-guarded labels, all
LVGL under `lvgl_lock()`). Touch is wired by the board dts already
(`ft5336` + `zephyr,lvgl-pointer-input`, both on by default) but
unproven until a human touches the panel.

The CO2 relay client (milestone 6, iteration 2) was removed again:
its TCP fetch through the winc1500 offload exposed that the driver's
TCP client path never delivers received data (connect ok, send ok,
recv armed, zero delivery — see patch 0002's commit messages for the
full diagnosis log). The board's role is decided: it is a
NOTIFICATION DISPLAY, and the network direction it needs is the
TCP *server* direction, which the milestone-7 work brings up first.

### Milestone 7 plan (notification display, one commit per step)

The board listens on TCP :8080 and serves two endpoints; before the
first message arrives (and after the last one is dropped) it shows
the WiFi status screen with its own IP so the sender knows where
to POST:

- `POST /msg` — body is plain text. Appends a chat-style bubble to
  a scrollable message view; each bubble has an `x` (top right) to
  drop it. New messages arrive at the bottom, older ones scroll up.
- `POST /img` — body is an image. Shown fullscreen as a top-most
  overlay with an `x` (top right) that returns to the messages.
  It stays in foreground until a new `/msg` or `/img` arrives.
  Image format: raw RGB565 (480x272x2 = 261120 B exactly — zero
  decoder risk, the buffer lives in SDRAM2); a host helper script
  does the conversion.

Milestones (each verified before the next):

7.1 TCP server bring-up: listen on :8080, accept one connection,
    echo the request line, close. Proves the winc1500 server path
    (listen/accept/recv-on-accepted-socket) — the first time this
    bench exercises inbound TCP at all.
7.2 HTTP skeleton: parse request line + Content-Length, route
    /msg and /img, respond 200/404/413. Hand-rolled over plain
    zsock sockets (the experimental in-tree HTTP_SERVER wants
    sendmsg/recvmsg/poll-offload the winc1500 offload does not
    implement).
7.3 Chat view: scrollable column of bubbles, per-bubble x,
    wired to /msg (first touch-verified screen).
7.4 Image view: /img body -> SDRAM2 buffer -> fullscreen overlay
    + x, foreground semantics.
7.5 Host helper scripts (scripts/notify-msg, scripts/notify-img
    incl. any-to-RGB565 conversion; curl-quality ergonomics).
7.6 Version bump to v0.3.0 and a full OTA round-trip through the
    proven chain as the closing exercise.

Socket budget: the WINC1500 has 7 TCP sockets; 1 listen + 1 active
client + SMP's UDP socket fits, but the accept loop must close
aggressively (the ASF allocator never reuses low ids while higher
ones are free).

### Milestone 7 status (through 7.5)

7.1, 7.2 DONE and live-verified over OTA (commit eb9b905, c8b64af):
listen/accept/recv through the offload works — the first inbound
TCP on this bench. The large-body drain needed two driver-level
fixes, both in the patch series:

- patch 0003 (commit 21b8cfb): a rolling chip recv re-arm after
  every delivery — the Zephyr socket layer never re-arms offload
  receives (install-once semantics), so a 261120 B POST stalled
  after the first window.
- patch 0003 v2 (commit 111bfcf): the re-arm could not allocate
  when the rx pool was momentarily exhausted by the delivery still
  queued (BUF_CTR=3 leaves zero slack) — nothing ever retried, and
  the chip window stayed closed forever. The stall moved to
  exactly 64 KB (the WINC's TCP window). Fix: a deferred-retry
  sweep in the driver's event thread (needs_rearm + re-attempt
  every 1 ms tick). With it the full-size POST drains end-to-end:
  three consecutive 261120 B /img uploads, all codes, SMP green.

BUF_CTR 2 -> 3 (commit 3d27873): steady state is 3 arms — SMP's
permanent recv, the socket's rolling arm, one queued delivery.

7.3-7.6 DONE and network-verified live (the bench saga, three
fixes deep — worth the archaeology):

- Wedge #1: the first live /msg wedged the board — the 16 KB LVGL
  heap exhausted on bubble creation, LVGL's malloc assert aborted
  the LVGL workqueue WITH lvgl_lock held, every UI caller
  deadlocked, SMP dark. Fix: heap 48 KB + fail-soft bubble
  creation (27656d7). The wedged image takes neither OTA nor SMP
  reset — recovery was host-side `just flash`.
- Wedge #2: the heap fix shipped and the wedge REPRODUCED — first
  /msg answered 200, seconds later all dark except the WINC chip
  still completing TCP handshakes in hardware (connect() success
  is NOT driver-thread life evidence). Root cause read out of the
  kernel fatal path: Zephyr's default fatal handler is
  arch_system_halt — ANY thread tripping the MPU stack guard
  halts the whole CPU. The LVGL glue's render stack was 4 KB,
  sized for label-only screens; the first bubble render (obj +
  button + theme + flex scroll in one deep lv_timer_handler call)
  overflowed it. Fix: render stack 8 KB (f6dc4f8). With it the
  full flow runs clean: 5 bubbles, 413 oversize, two full-size
  /img uploads, /msg-over-image overlay drop, SMP green after
  every step.
- 7.5 helper scripts (901e8af): scripts/notify.py (msg + img with
  hand-rolled RGB565 packing) behind `just notify-msg` /
  `just notify-img`.
- 7.6 (79ff16a): v0.3.0 bump + closing OTA round-trip through the
  proven chain — upload/test/reset, MCUboot swap, self-confirm
  after wifi+DHCP; slot 0 = v0.3.0 [active|confirmed], v0.2.1
  parked in slot 1, message flows through the new image.

Still pending PHYSICAL verification (eyes + finger on the panel):
bubbles rendering correctly, per-bubble x drops, image overlay
fullscreen with x, touch responsiveness — the network side of
each is proven; the visual side has never been seen.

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
