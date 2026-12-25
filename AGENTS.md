# Agent environment: mysbx sandbox, no serial access

Work on this repository is often executed by a coding agent inside a
mysbx sandbox (backend: bubblewrap on host p14, multiplexer herdr).
The sandbox matters for one thing above all: **the agent has no USB
and no serial access to the board.**

## What that means

- The STM32H7B3I-DK is attached to the **host** (p14). The sandbox has
  an empty/unshared device view by design — no `/dev/ttyACM*`, no
  debug probes, no SWD.
- Everything up to the physical probe works sandbox-side and is the
  agent's job: `just build` / `scripts/build.sh` (the Zephyr toolchain
  runs fine here), `just sdk` (the SDK assembly is a plain HTTPS
  download), editing code, running `west`.
- Everything past the physical probe is the **human's job**, run from
  the host: `just flash` (`scripts/flash.sh`, openocd over the onboard
  STLINK-V3E) and the console (`tio /dev/ttyACM0`, 115200 8N1). The
  agent cannot run these and must not try — openocd inside the sandbox
  ends at "no ST-Link found / probe wait", which is the expected
  verification boundary, not a bug.

## How the agent should verify flash-related work

Verify up to that boundary: the build completes, the SDK is assembled
and marker-complete, `west flash` reaches the openocd probe wait with
the `stm32h7b3i_dk` target config. Then hand the hardware step to the
human ("run `just flash` on the host and report what the console
shows") instead of claiming success or retrying.

## Persistence context (mysbx)

- The repository is the host's live checkout, bound read-write: every
  commit is host state immediately. Finish work by committing.
- Only host-backed binds survive the sandbox's exit: the repo, its
  worktrees sibling, and the configured state directories — here
  `~/.local/share/zephyr-sdk` (the assembled Zephyr SDK) and the
  caches under `~/.cache/zephyr`. Both resolve to the same
  `$HOME`-relative path sandbox-side and host-side, so the SDK fetched
  here is the one `just flash` uses there.
- Everything else in the sandbox home is a tmpfs that dies with the
  run; scratch files are not a place to leave results.

## Project goal

Full OTA chain on the STM32H7B3I Discovery Kit: MCUboot in internal
flash, app in slot0, a signed image pushed to slot1 over WiFi
(Adafruit WINC1500 shield on the Arduino header), MCUboot swap, boot,
and a revert test. The step-by-step plan and the verified
Zephyr/MCUboot facts live in
[NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md](NEW_PROJECT_-_STM32H7B3I_Discovery_kit-OTA.md).
