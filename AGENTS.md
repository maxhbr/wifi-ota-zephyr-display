# Agent environment: mysbx sandbox, no serial access

Work on this repository is often executed by a coding agent inside a
mysbx sandbox (backend: bubblewrap on host p14, multiplexer herdr;
config in `.mysbx/config.toml`). The sandbox matters above all for
one thing: **the agent has no USB and no serial access to the
board.**

## What that means

- The STM32H7B3I-DK is attached to the **host** (p14). The sandbox has
  an empty/unshared device view by design — no `/dev/ttyACM*`, no
  debug probes, no SWD.
- Everything up to the physical probe works sandbox-side and is the
  agent's job: `just build` / `scripts/build.sh` (the Zephyr toolchain
  runs fine here), `just sdk` / `just keys` (plain HTTPS downloads and
  key generation), editing code, running `west`.
- Everything past the physical probe is the **human's job**, run from
  the host: `just flash` (`scripts/flash.sh`, openocd over the onboard
  STLINK-V3E) and the console (`just attach-60s`,
  `tio /dev/ttyACM0`, 115200 8N1). The agent cannot run these and must
  not try — openocd inside the sandbox ends at "Error: open failed"
  (no probe), which is the expected verification boundary, not a bug.

## How the agent should verify flash-related work

Verify up to that boundary: the build completes, the SDK is assembled
and marker-complete, the signed image header is sane
(`just imginfo`), `west flash` reaches the openocd probe wait with the
board's `support/openocd.cfg`. Then hand the hardware step to the
human ("run `just flash-console-60s` on the host and report what the
console shows") instead of claiming success or retrying.

## Bench logs: `__logs/` and the Justfile

The recipes that produce evidence (build, flash, the flash-console-*
and attach-* loops) do not run their script directly: the Justfile
wraps it in `scripts/log-run.sh <name> <cmd...>`, which tees the
command's full stdout/stderr live to the terminal **and** into
`__logs/<timestamp>-<name>.log` (one file per run, name = recipe, e.g.
`just-flash-console-60s`). Each log ends with `-- rc=N` + `-- END --`:
an END-terminated log means the run *finished* (failed runs get it
too — the rc line carries success); a log without it was cut short
(kill -9, power loss).

Two consequences for the agent:

- Logs are how you read what the board printed: the human runs
  `just flash-console-60s` on the host, and the openocd/console
  output lands in `__logs/` — which the agent *can* read. Ask for the
  log instead of asking the human to copy-paste consoles.
- Logs are uncommitted by design (`.gitignore` `__*`): they are
durable on the host's checkout but never enter git. When reporting
  results, reference the log file; don't commit it.

## Persistence context (mysbx)

- **The sandbox home is a tmpfs** that dies with the run. Only
  host-backed binds survive: the repo, its `__worktrees` sibling, and
  the state dirs configured in `.mysbx/config.toml`
  (`~/.local/share/zephyr-sdk`, `~/.cache/zephyr`).
- **The state dirs are bind-mounts of the host's real directories**
  (`subvol=/@home`), not copies: `$HOME/.local/share/zephyr-sdk`
  sandbox-side and `/home/mhuber/.local/share/zephyr-sdk` host-side
  are the *same physical storage*. The SDK assembled (and repaired)
  here is bit-for-bit what `just flash` executes there. Same for the
  west/Kconfig caches under `~/.cache/zephyr`.
- **The repo is the host's live checkout, bound read-write**: every
  commit is host state immediately — finish work by committing. The
  shared `build/` directory is why a host-side build and a
  sandbox-side build poison each other's `CMakeCache.txt` (different
  `ZEPHYR_SDK_INSTALL_DIR` spellings: `/home/mhuber/...` vs
  `/mysbx-home/...`); `scripts/build.sh` detects the mismatch and
  pristine-rebuilds, so an unexpected full reconfigure after a host
  run is the mechanism working, not a bug.
- `/nix/store` is the host's store (read-only bind): absolute store
  paths the scripts bake in (SDK rpaths, `.#python-env`) are valid on
  both sides.
- Everything else in the sandbox home dies with the run; scratch
  files are not a place to leave results.

## Sandbox quirks the agent must know (learned the hard way)

- **nix launcher wrappers pollute PATH**: the profile's `west` AND the
  pythonEnv's own `bin/west` prepend their own python bins to PATH
  when they run. Sysbuild child images (mcuboot) resolve `python3`
  via PATH only and pick a bare python without jsonschema →
  `Error finding board` in `boards.cmake`. The scripts therefore run
  west as `python3 -m west` of the pythonEnv interpreter
  (see `scripts/build.sh`); do the same in any manual `west` call
  after `. scripts/zephyr-env.sh`.
- **The pythonEnv memo can go stale**: `~/.local/share/zephyr-sdk/
  0.17.4/python-env` is an out-link to the flake's `.#python-env`.
  After changing flake python deps, the old link still resolves —
  `scripts/zephyr-env.sh` re-validates it against the current build
  and re-links when it drifted.
- **Network** is available through the sandbox's policy (GitHub
  release downloads for the SDK, west manifest fetches); the state
  dirs make both one-time costs.

## Project goal

Full OTA chain on the STM32H7B3I Discovery Kit: MCUboot in internal
flash, app in slot0, a signed image pushed to slot1 over WiFi
(Adafruit WINC1500 shield on the Arduino header), MCUboot swap, boot,
and a revert test. The step-by-step plan and the verified
Zephyr/MCUboot facts live in
[NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md](NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md).
