#!/usr/bin/env bash
# Generate the MCUboot signing key pair (one-time).
#
#   scripts/gen-keys.sh          # keys/dev.pem + keys/dev.pub
#
# The PRIVATE key stays out of the repo (keys/*.pem is git-ignored;
# losing it means re-flashing MCUboot with a new key, so keep a backup
# outside the repo too). The PUBLIC key (keys/dev.pub) is committed:
# it documents what MCUboot embeds, and has no secret value.
#
# imgtool is the one from the pinned MCUboot tree
# (bootloader/mcuboot/scripts/imgtool.py) — its header format must
# match MCUboot's parser, so never sign with a pip imgtool of a
# different version.
set -euo pipefail

# --help only prints the doc block, so it is answered before the repo
# guard below
case "${1:-}" in
	-h|--help)
		awk '/^#!/ { buf = "" } { buf = buf $0 "\n" } END { printf "%s", buf }' "$0" |
			sed '/^#!/d; s/^# \{0,1\}//' | sed '/^set /,$d'
		exit 0
		;;
esac

repo_root() {
	local cand
	for cand in "${REPO_ROOT:-}" "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." 2>/dev/null && pwd)" "$PWD"; do
		if [[ -n "$cand" && -d "$cand/app" && -d "$cand/scripts" ]]; then
			printf '%s\n' "$cand"
			return 0
		fi
	done
	return 1
}
if ! REPO_ROOT=$(repo_root); then
	echo "gen-keys: cannot find the checkout" >&2
	exit 2
fi
cd "$REPO_ROOT" || exit 1

IMGTOOL="$REPO_ROOT/bootloader/mcuboot/scripts/imgtool.py"
KEY_DIR="$REPO_ROOT/keys"
PRIV="$KEY_DIR/dev.pem"
PUB="$KEY_DIR/dev.pub"

if [[ ! -f "$IMGTOOL" ]]; then
	echo "gen-keys: imgtool not found at $IMGTOOL" >&2
	echo "  run 'just west-update' first (fetches the MCUboot module)" >&2
	exit 3
fi

# imgtool's deps (cryptography, click, cbor2, intelhex) come from the
# flake's pythonEnv — the same python that signs during the build.
# Resolve it directly (like zephyr-env.sh does, but without the SDK
# memo machinery): inside the flake apps/devShell the current python
# already has the deps and the nix build is skipped.
if ! python3 -c 'import cryptography, click, cbor2, intelhex' >/dev/null 2>&1; then
	PY_ENV="$(nix build --no-link --print-out-paths .#python-env 2>/dev/null)" || true
	if [[ -z "${PY_ENV:-}" || ! -x "$PY_ENV/bin/python3" ]]; then
		echo "gen-keys: could not resolve .#python-env (nix build failed?)" >&2
		exit 4
	fi
	export PATH="$PY_ENV/bin:$PATH"
fi

if [[ -f "$PRIV" ]]; then
	echo "gen-keys: $PRIV already exists; only refreshing the public key"
else
	mkdir -p "$KEY_DIR"
	echo "==> generating rsa-2048 key pair"
	python3 "$IMGTOOL" keygen --key "$PRIV" --type rsa-2048
fi

echo "==> extracting public key -> $PUB"
python3 "$IMGTOOL" getpub --key "$PRIV" >"$PUB"
echo "==> done. keep a backup of $PRIV outside the repo (it is git-ignored)"
