#!/bin/sh
# Put the Fplus T800 kernel and device packages into a pmaports checkout.
#   prepare-aports.sh <pmaports-dir> <repo-dir>
# Nothing here contains vendor blobs: firmware and out-of-tree Wi-Fi/BT
# modules are installed separately from the user's own dump (see README).
set -eu
PMA="$1"; REPO="$2"; DEV="$REPO/devices/fplus-t800"
K="$PMA/device/testing/linux-fplus-t800"
D="$PMA/device/testing/device-fplus-t800"

mkdir -p "$PMA/device/testing"
rm -rf "$K" "$D"
cp -r "$DEV/pmaports/linux-fplus-t800" "$K"
cp -r "$DEV/device-fplus-t800" "$D"
cp "$DEV"/kernel/*.patch "$DEV"/kernel/mt6771-fplus-t800.dts \
	"$DEV"/kernel/t800-modem.dtsi \
	"$DEV"/kernel/config-fplus-t800.aarch64 "$DEV"/kernel/dtbwrap.py "$K/"
echo "prepared $K and $D"
