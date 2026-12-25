# Build environment for Zephyr inside the mysbx-embedded sandbox.
#
# Sources this file: . ./scripts/zephyr-env.sh
#
# The sandbox profile ships `west` as a standalone app, while Zephyr's
# cmake runs *the python that west runs under* (WEST_PYTHON=sys.executable)
# and requires that python to import west, elftools, jsonschema and co.
# We satisfy that by putting the flake's pythonEnv on PATH (nix build
# .#python-env), which is the same python the flake's build app uses.
# The env is linked under the SDK dir; the symlink doubles as the memo
# and is validated by dereferencing it (-x through the link), so a GC'd
# target is detected and rebuilt on the next source instead of the
# memo silently pointing at a dead path. (In this sandbox the host
# nix daemon prunes roots under the tmpfs home as stale, so this is a
# validated memo with self-healing, not a true persistent GC root.)
#
# Resolution is skipped entirely when the current python3 already imports
# west (the nix run / devShell path, which builds its own pythonEnv).
#
# The Zephyr SDK is fetched into ~/.local/share/zephyr-sdk (assemble
# with scripts/fetch-zephyr-sdk.sh). Its prebuilt binaries are glibc-
# linked against /lib64/ld-linux-x86-64.so.2, which does not exist in
# the sandbox; fetch-zephyr-sdk.sh patchelfs the interpreter and rpath
# onto the nix glibc (plus the sysroot's own lib dirs — openocd, the
# flash runner of this bench, resolves libftdi/libusb from there).
# The nix store paths used at assembly time are recorded in .glibc-pin
# and checked below: the pins are unrooted nix build paths, so a
# nixpkgs bump plus garbage collection can delete them and break the
# already-patched binaries.
#
# ninja is not in the profile either; add its store path to PATH here
# (skipped when ninja is already on PATH).

SDK_DIR="$HOME/.local/share/zephyr-sdk/0.17.4"
PY_ROOT="$SDK_DIR/python-env"
NINJA_ROOT="$SDK_DIR/ninja"

# (the pins are one per line, written by fetch-zephyr-sdk.sh)
if [[ -f "$SDK_DIR/.glibc-pin" ]]; then
	bad=""
	while IFS= read -r pinned; do
		[[ -z "$pinned" ]] && continue
		if [[ ! -d "$pinned" ]]; then
			bad="$bad $pinned"
		fi
	done <"$SDK_DIR/.glibc-pin"
	if [[ -n "$bad" ]]; then
		echo "zephyr-env: the SDK's pinned nix paths are gone:$bad" >&2
		echo "  (collected by nix GC?); re-run scripts/fetch-zephyr-sdk.sh" >&2
		return 1 2>/dev/null || exit 1
	fi
fi

if [[ -z "${PY_ENV_ON_PATH:-}" ]] && ! python3 -c 'import west' >/dev/null 2>&1; then
	# The memo (out-link at $PY_ROOT) is validated by comparing it to
	# what .#python-env builds NOW: a flake dependency change makes the
	# old memo stale (the script would otherwise happily keep serving a
	# python without e.g. imgtool's deps). GC'd targets dereference to
	# nothing and fail the same check. This costs one `nix build` (cheap
	# when the memo is current — everything substitutes from cache).
	PY_ENV_NOW="$(nix build --no-link --print-out-paths .#python-env 2>/dev/null)" || PY_ENV_NOW=""
	if [[ -n "$PY_ENV_NOW" && -x "$PY_ENV_NOW/bin/python3" ]] \
			&& [[ "$(readlink -f "$PY_ROOT" 2>/dev/null)" == "$PY_ENV_NOW" ]]; then
		PY_ENV="$PY_ROOT"
	else
		if PY_ENV="$(nix build --out-link "$PY_ROOT" --print-out-paths .#python-env 2>/dev/null)" \
			&& [[ -n "$PY_ENV" && -x "$PY_ENV/bin/python3" ]]; then
			:
		else
			echo "zephyr-env: could not resolve .#python-env (nix build failed?)" >&2
			PY_ENV=""
		fi
	fi
	if [[ -n "$PY_ENV" ]]; then
		export PATH="$PY_ENV/bin:$PATH"
		# Also claim $VIRTUAL_ENV: Zephyr's cmake python lookup
		# (find_program ... PATHS ENV VIRTUAL_ENV in cmake/modules/python.cmake)
		# consults it BEFORE the PATH — and the sandbox profile's west wrapper
		# PREPENDS its own python bins to PATH when it launches, so a bare PATH
		# export loses there. This matters for sysbuild child images (mcuboot):
		# the parent cmake gets -DWEST_PYTHON from west, but the children resolve
		# python3 via PATH/VIRTUAL_ENV only.
		export VIRTUAL_ENV="$PY_ENV"
		PY_ENV_ON_PATH=1
		echo "zephyr-env: pythonEnv=$PY_ENV"
	fi
fi

# the Zephyr SDK (assembled by fetch-zephyr-sdk.sh)
export ZEPHYR_SDK_INSTALL_DIR="$SDK_DIR"
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr

# ninja is not in the profile either; it is linked under the SDK dir
# the same way and added to PATH here (skipped when ninja is already
# on PATH, e.g. inside the flake's build env)
export PATH="$ZEPHYR_SDK_INSTALL_DIR/sysroots/x86_64-pokysdk-linux/usr/bin:$PATH"
if ! command -v ninja >/dev/null 2>&1; then
	if [[ ! -x "$NINJA_ROOT/bin/ninja" ]] \
			&& ! nix build --out-link "$NINJA_ROOT" nixpkgs#ninja >/dev/null 2>&1; then
		echo "zephyr-env: could not resolve nixpkgs#ninja (nix build failed?)" >&2
	fi
	[[ -x "$NINJA_ROOT/bin/ninja" ]] && export PATH="$NINJA_ROOT/bin:$PATH"
fi

echo "zephyr-env: SDK=$ZEPHYR_SDK_INSTALL_DIR  (west build -b stm32h7b3i_dk -s app)"
