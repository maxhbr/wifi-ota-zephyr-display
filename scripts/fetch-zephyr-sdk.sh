#!/usr/bin/env bash
# Assemble the Zephyr SDK 0.17.4 inside the mysbx-embedded sandbox.
# Needed by every board target in this project (STM32H7B3I-DK:
# arm-zephyr-eabi, Cortex-M7).
#
# The full SDK bundle is ~1.9 GiB with every toolchain; we need only
# ARM plus host tools. The release ships split artifacts:
#   - zephyr-sdk-<ver>_linux-x86_64_minimal.tar.xz  (cmake glue, ~70 MiB)
#   - toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz (~210 MiB)
#   - hosttools_linux-x86_64.tar.xz (~71 MiB, installs via self-extracting
#     script; needs `xz` and `file`)
#
# The prebuilt binaries are glibc-linked and request
# /lib64/ld-linux-x86-64.so.2, which does not exist in the sandbox
# (bwrap private /dev, no FHS). We patchelf every ELF binary's
# interpreter and rpath onto the nix glibc instead.
#
# The assembly is atomic: everything is built in a temp dir and only
# moved into $SDK_DIR (guarded by a completion marker) when complete,
# so an interrupted run can never leave a half-assembled SDK that
# later runs treat as "already assembled".
#
# Idempotent: skips when the SDK is assembled AND patched with the
# current patch style. An assembled SDK with an outdated patch style
# — the first cut of the pass clobbered the SDK's own rpath, which
# broke the bundled openocd, this bench's flash runner — is repaired
# in place: re-patched, no re-download.
set -euo pipefail

SDK_VER=0.17.4
SDK_DIR="$HOME/.local/share/zephyr-sdk/$SDK_VER"
MARKER="$SDK_DIR/.complete"
# revision of the patchelf pass below; bump it whenever the pass
# changes. A mismatch means an older assembly: repair, do not skip.
PATCH_STYLE=2
STYLE_FILE="$SDK_DIR/.patch-style"
BASE_URL="https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v$SDK_VER"

# current = assembled (marker + toolchain present) AND patched with
# this style
if [[ -f "$MARKER" && -x "$SDK_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-gcc" ]] \
  && [[ -f "$STYLE_FILE" && "$(cat "$STYLE_FILE" 2>/dev/null)" == "$PATCH_STYLE" ]]; then
  echo "zephyr-sdk $SDK_VER already assembled at $SDK_DIR"
  exit 0
fi

# tools not in the profile; select the wanted output explicitly via the
# ^bin / ^out installable syntax instead of guessing from multi-output
# prints (nix build prints every output, one per line). NOTE: nix build,
# not nix eval --eval only resolves the path, it does not realize it;
# an unrealized patchelf silently no-ops the whole patchelf pass
# (patch_one's "static ELF" branch reads as nothing to do).
XZBIN="$(nix build --no-link --print-out-paths 'nixpkgs#xz^bin' | head -1)/bin"
FILEBIN="$(nix build --no-link --print-out-paths 'nixpkgs#file^out' | head -1)/bin"
PATCHELF="$(nix build --no-link --print-out-paths 'nixpkgs#patchelf^out' | head -1)/bin/patchelf"
GLIBC="$(nix build --no-link --print-out-paths 'nixpkgs#glibc^out' | head -1)"
# the sysroot ships ncurses 5 only; gdb needs libncursesw.so.6 from nix
NCURSES="$(nix build --no-link --print-out-paths 'nixpkgs#ncurses^out' | head -1)"
if [[ ! -x "$PATCHELF" ]]; then
  echo "fetch-zephyr-sdk: patchelf not realized at $PATCHELF" >&2
  exit 1
fi

TMP=""
LIST=""
trap 'rm -rf "$TMP" "$LIST"' EXIT

if [[ -f "$MARKER" && -x "$SDK_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-gcc" ]]; then
  # assembled earlier, but with an outdated patch style
  echo "==> SDK assembled with an outdated patch style: repairing in place (no re-download)"
else
  mkdir -p "$HOME/.local/share/zephyr-sdk"
  # stage next to the destination so the final move is a same-filesystem
  # rename (an mv across filesystems silently degrades to a copy)
  TMP=$(mktemp -d "$HOME/.local/share/zephyr-sdk/.stage.XXXXXX")

  echo "==> fetching SDK components (minimal + arm + hosttools)"
  # -f: fail on HTTP errors instead of saving the error page as a tarball;
  # statuses are collected per-job (`wait $pid`), a plain `wait` would only
  # report the last job's status.
  pids=()
  curl -sfL -o "$TMP/minimal.tar.xz"   "$BASE_URL/zephyr-sdk-$SDK_VER"_linux-x86_64_minimal.tar.xz & pids+=($!)
  curl -sfL -o "$TMP/arm.tar.xz"       "$BASE_URL/toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz" & pids+=($!)
  curl -sfL -o "$TMP/hosttools.tar.xz" "$BASE_URL/hosttools_linux-x86_64.tar.xz" & pids+=($!)
  # the release publishes a combined sha256.sum; fetch it too and verify
  # each tarball against it before extraction (supply-chain check for a
  # fetch-and-execute installer)
  curl -sfL -o "$TMP/sha256.sum"       "$BASE_URL/sha256.sum" & pids+=($!)
  for pid in "${pids[@]}"; do
    wait "$pid" || { echo "fetch-zephyr-sdk: download failed (pid $pid)" >&2; exit 1; }
  done

  echo "==> verifying checksums"
  # downloads are saved under short local names; check_one maps them to
  # their upstream tarball names for the sha256.sum lookup
  check_one() {
    local local_name=$1 upstream_name=$2 expected actual
    expected=$(grep -F "  $upstream_name" "$TMP/sha256.sum" | head -1 | awk '{print $1}')
    if [[ -z "$expected" ]]; then
      echo "fetch-zephyr-sdk: no checksum for $upstream_name in sha256.sum" >&2
      return 1
    fi
    actual=$(sha256sum "$TMP/$local_name" | awk '{print $1}')
    if [[ "$actual" != "$expected" ]]; then
      echo "fetch-zephyr-sdk: checksum mismatch for $upstream_name" >&2
      return 1
    fi
  }
  check_one minimal.tar.xz "zephyr-sdk-${SDK_VER}_linux-x86_64_minimal.tar.xz"
  check_one arm.tar.xz "toolchain_linux-x86_64_arm-zephyr-eabi.tar.xz"
  check_one hosttools.tar.xz "hosttools_linux-x86_64.tar.xz"

  echo "==> extracting"
  PATH="$XZBIN:$PATH" tar -xf "$TMP/minimal.tar.xz" -C "$TMP"
  PATH="$XZBIN:$PATH" tar -xf "$TMP/arm.tar.xz" -C "$TMP"
  PATH="$XZBIN:$PATH" tar -xf "$TMP/hosttools.tar.xz" -C "$TMP"

  # assemble everything inside the temp dir first; only a complete SDK is
  # moved into place below
  STAGE="$TMP/stage"
  mkdir -p "$STAGE"
  mv "$TMP/zephyr-sdk-$SDK_VER"/* "$STAGE"/
  mv "$TMP/arm-zephyr-eabi" "$STAGE"/

  # hosttools: self-extracting installer; the .sh extracted from
  # hosttools.tar.xz is run directly (same content). stdin is /dev/null
  # because the installer prompts despite -y when stdin is a pipe.
  PATH="$FILEBIN:$XZBIN:$PATH" sh "$TMP/zephyr-sdk-x86_64-hosttools-standalone-0.10.sh" -y -d "$STAGE" </dev/null

  echo "==> moving into place: $SDK_DIR"
  # swap instead of rm-then-mv to keep the window without an SDK minimal
  rm -rf "$SDK_DIR.old"
  if [[ -d "$SDK_DIR" ]]; then
    mv "$SDK_DIR" "$SDK_DIR.old"
  fi
  mv "$STAGE" "$SDK_DIR"
  rm -rf "$SDK_DIR.old"
fi

echo "==> patchelfing ELF binaries (no /lib64 in the sandbox)"
# Patch the final location (after the move on assembly, in place on
# repair): the rpath entries below are absolute paths under $SDK_DIR.
# Order matters: the nix glibc comes first, so the sysroot's bundled
# libc.so.6 (built against a different glibc — mixing them dies on
# GLIBC_PRIVATE symbols) never wins; the sysroot's own lib dirs follow,
# which is where openocd resolves libftdi1/libusb/libhidapi/libudev —
# the flash runner of this bench (unlike the MCX bench, which flashed
# with pyocd, the SDK openocd must work here; nix run .#flash executes
# exactly this binary).
# Static ELFs with nothing dynamic to patch are skipped.
#
# The absolute /nix/store paths are valid on the host too: the sandbox
# is bubblewrap on the same machine and store. But the SDK dir is only
# the same $HOME-relative *path* on both sides — a separate physical
# copy each (mysbx state dir vs the host's real home), so the host's
# copy needs its own (identical) patch: run `just sdk` there once.
USRLIB="$SDK_DIR/sysroots/x86_64-pokysdk-linux/usr/lib"
SYSLIB="$SDK_DIR/sysroots/x86_64-pokysdk-linux/lib"
RPATH="$GLIBC/lib:$NCURSES/lib:$USRLIB:$SYSLIB"
patch_one() {
  local f=$1 interp=""
  if "$PATCHELF" --print-interpreter "$f" >/dev/null 2>&1; then
    interp="--set-interpreter $GLIBC/lib/ld-linux-x86-64.so.2"
  elif [[ $("$PATCHELF" --print-needed "$f" 2>/dev/null | wc -l) -eq 0 ]]; then
    return 0
  fi
  # word-splitting of $interp is deliberate: it must expand to two
  # words, or zero when empty
  "$PATCHELF" $interp --set-rpath "$RPATH" "$f" >/dev/null 2>&1
}
failures=0
LIST="$(mktemp)"
find "$SDK_DIR" \( -type f -perm -u+x -o -type f -name '*.so*' \) -print0 >"$LIST"
while IFS= read -r -d '' f; do
  if head -c4 "$f" 2>/dev/null | od -An -tx1 | grep -q '7f 45 4c 46'; then
    if ! patch_one "$f"; then
      echo "fetch-zephyr-sdk: patchelf failed on $f" >&2
      failures=$((failures + 1))
    fi
  fi
done <"$LIST"
rm -f "$LIST"
if [[ $failures -gt 0 ]]; then
  echo "fetch-zephyr-sdk: $failures ELF binaries failed to patchelf" >&2
  exit 1
fi

# record the nix store paths the SDK is pinned to (a nixpkgs bump + GC
# of an old dep breaks the already-patched binaries; zephyr-env.sh
# checks every line of this file)
printf '%s\n%s\n' "$GLIBC" "$NCURSES" >"$SDK_DIR/.glibc-pin"

# only mark complete after the smoke test passes. gcc is the build;
# openocd is the flash runner of this bench — both must execute. gdb
# (west debug) is a soft check: warn only.
"$SDK_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-gcc" --version >/dev/null
env -u LD_LIBRARY_PATH "$SDK_DIR/sysroots/x86_64-pokysdk-linux/usr/bin/openocd" --version >/dev/null
if ! env -u LD_LIBRARY_PATH "$SDK_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb" --version >/dev/null 2>&1; then
  echo "fetch-zephyr-sdk: warning: gdb does not execute — west debug will not work" >&2
fi
touch "$MARKER"
echo "$PATCH_STYLE" >"$STYLE_FILE"

echo "==> done: $SDK_DIR"
"$SDK_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-gcc" --version | head -1
