#!/usr/bin/env bash
# Apply the repo's carried zephyr-tree patches to the west workspace.
#
#   scripts/apply-patches.sh     # nix run .#apply-patches
#
# The west workspace (zephyr/, modules/, …) is git-ignored and pinned
# by west; upstream fixes that the pinned tree needs live here as
# git format-patch files (repo AGENTS.md patch policy), applied to the
# CHECKOUT'S WORKING TREE ONLY — never committed in the zephyr repo.
# After west update/reset, this script re-applies them; it is
# idempotent (already-applied patches are detected and skipped).
#
# Current patches:
#   0001-winc1500-fix-udp-recv-path.patch
#     drivers/wifi/winc1500/wifi_winc1500.c — the in-tree driver has a
#     broken UDP receive path: it never sets pkt->remote/family from
#     the ASF's strRemoteAddr, arms plain recv() on bound-unconnected
#     sockets, and indexes socket_data[sock] (sized 2 by default) with
#     ASF UDP socket IDs 7..10. Without this, zsock_recvfrom() fails
#     with ENOTSUP and mcumgr-over-UDP (smp_udp) cannot work
#     (milestone 3, see NEW_PROJECT_-_…-OTA.md "Milestone 3 status").
#   0002-winc1500-fix-rx-rearm-leak.patch
#     drivers/wifi/winc1500/wifi_winc1500.c — the driver's receive
#     path is not re-armable: every arm (a TCP client's connect and
#     EVERY send re-arm through the socket layer) allocates a fresh rx
#     pkt + driver-pool buffer and leaks the previous one until the
#     tiny winc1500_rx_pool exhausts; close() double-unrefs a
#     delivered pkt. Without this, any TCP fetch through the offload
#     (e.g. the app's CO2 HTTP client) fails with ENOMEM.
set -euo pipefail

# Repo root: parent of scripts/ (works from a store path as a nix app
# too — same probe as build.sh)
repo_root() {
	local cand
	for cand in "${REPO_ROOT:-}" "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." 2>/dev/null && pwd)" "$PWD"; do
		if [[ -n "$cand" && -d "$cand/patches" && -d "$cand/scripts" ]]; then
			printf '%s\n' "$cand"
			return 0
		fi
	done
	return 1
}
REPO_ROOT=$(repo_root) || {
	echo "apply-patches: cannot find the checkout" >&2
	exit 2
}

ZEPHYR="$REPO_ROOT/zephyr"
if [[ ! -d "$ZEPHYR/.git" ]]; then
	echo "apply-patches: $ZEPHYR is not a git checkout (west update first?)" >&2
	exit 2
fi

shopt -s nullglob
PATCHES=("$REPO_ROOT"/patches/*.patch)
shopt -u nullglob

if [[ ${#PATCHES[@]} -eq 0 ]]; then
	echo "apply-patches: no patches in patches/ — nothing to do"
	exit 0
fi

# Overlapping patches (0001..0003 all touch the same driver file)
# defeat per-patch reverse-checks: with 0002 applied, 0001's hunks
# no longer reverse-apply cleanly even though its content is present.
# Robust order: if the LAST patch is already present, the whole set
# is assumed applied; otherwise reset every file any patch touches
# and apply the full set from scratch in order.
if git -C "$ZEPHYR" apply --reverse --check "${PATCHES[-1]}" >/dev/null 2>&1; then
	echo "apply-patches: last patch present, assuming full set applied"
	exit 0
fi

# Files touched by any patch in the series (paths inside the
# zephyr checkout): reset them so the series applies to a clean
# base — a half-applied set from an interrupted run must not
# wedge the loop below.
while IFS= read -r f; do
	git -C "$ZEPHYR" checkout -- "$f" 2>/dev/null || true
done < <(for p in "${PATCHES[@]}"; do
	grep '^+++ b/' "$p" | sed 's|^+++ b/||'
done | sort -u)

applied=0
skipped=0
for p in "${PATCHES[@]}"; do
	name=$(basename "$p")
	if git -C "$ZEPHYR" apply --reverse --check "$p" >/dev/null 2>&1; then
		echo "==> $name: already applied, skipping"
		skipped=$((skipped + 1))
		continue
	fi
	if git -C "$ZEPHYR" apply "$p"; then
		echo "==> $name: applied"
		applied=$((applied + 1))
	else
		echo "apply-patches: FAILED to apply $name" >&2
		echo "  (checkout drifted? try: git -C zephyr checkout -- . && rerun)" >&2
		exit 1
	fi
done

echo "apply-patches: $applied applied, $skipped already present, ${#PATCHES[@]} total"
