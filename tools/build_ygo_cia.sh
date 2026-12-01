#!/usr/bin/env bash
# Builds the Yu-Gi-Oh! Capsule Monster Coliseum port's .3dsx and CIA
# (ygo3ds/YGO-CMC-3DS.3dsx and .cia) from WSL or Linux.
#
# makerom and bannertool in tools/3ds-bin are Windows .exe files, run here
# through WSL interop. They need the exec bit, and setting it on the tracked
# files shows up in git as a mode change, so the script runs copies from a
# temporary directory instead.
#
# Usage: tools/build_ygo_cia.sh
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [ -z "${DEVKITARM:-}" ]; then
    # shellcheck disable=SC1091
    source /etc/profile.d/devkit-env.sh
fi

BIN="$(mktemp -d)"
trap 'rm -rf "$BIN"' EXIT
cp "$REPO/tools/3ds-bin/makerom.exe" "$REPO/tools/3ds-bin/bannertool.exe" "$BIN/"
chmod +x "$BIN/makerom.exe" "$BIN/bannertool.exe"

# The HOME Menu banner, its sound and the icon come from the disc
# (tools/ygo_make_banner.py, into ygo3ds/meta/ygo, which git ignores).
# Without the disc's files the Makefile falls back to the placeholders.
python3 -I "$REPO/tools/ygo_make_banner.py" ||
    echo "warning: ygo_make_banner.py failed; the CIA gets the placeholder banner" >&2

make -C "$REPO/ygo3ds" -j"$(nproc)"
make -C "$REPO/ygo3ds" cia MAKEROM="$BIN/makerom.exe" BANNERTOOL="$BIN/bannertool.exe"
python3 "$REPO/tools/check_3dsx.py" "$REPO/ygo3ds/YGO-CMC-3DS.3dsx"
ls -l "$REPO/ygo3ds/YGO-CMC-3DS.cia"
