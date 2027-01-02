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
	"$DEV"/kernel/t800-modem.dtsi "$DEV"/kernel/t800-camera.dtsi \
	"$DEV"/kernel/config-fplus-t800.aarch64 "$DEV"/kernel/dtbwrap.py "$K/"
# Out-of-tree CCCI/CCMNI module sources: flatten next to the kernel
# APKBUILD so abuild's source list and checksums stay simple.
for f in "$DEV"/kernel/t800-ccci/*; do
	base=$(basename "$f")
	[ "$base" = Makefile ] && base=t800-ccci-Makefile
	cp "$f" "$K/$base"
done
# Out-of-tree deep-suspend module source.
cp "$DEV/kernel/t800-deep-suspend/t800-deep-suspend.c" "$K/"
cp "$DEV/kernel/t800-deep-suspend/Makefile" "$K/t800-deep-suspend-Makefile"
# Out-of-tree MT6358 ACCDET headphone jack detection module.
cp "$DEV/kernel/t800-accdet/t800-accdet.c" "$K/"
cp "$DEV/kernel/t800-accdet/Makefile" "$K/t800-accdet-Makefile"
# Out-of-tree camera capture / camrx modules.  Flatten with distinct
# Kbuild names so abuild's top-level source list stays flat.
for f in cam_main.c t800_cam_v4l2.c t800_cam_priv.h t800_cam.h; do
	cp "$DEV/kernel/t800-cam/$f" "$K/$f"
done
cp "$DEV/kernel/t800-cam/Kbuild" "$K/t800-cam-Kbuild"
cp "$DEV/kernel/t800-camrx/t800_camrx.c" "$K/t800_camrx.c"
cp "$DEV/kernel/t800-camrx/Kbuild" "$K/t800-camrx-Kbuild"
# Out-of-tree VENC resource driver (/dev/Vcodec, power/IRQ/DMA).
cp "$DEV/kernel/t800-venc/t800_venc.c" "$K/t800_venc.c"
cp "$DEV/kernel/t800-venc/Kbuild" "$K/t800-venc-Kbuild"
# Out-of-tree MT6631 FM radio module (GPLv2 vendor source, ported to 7.x).
for f in "$DEV"/kernel/t800-fm/*; do
	base=$(basename "$f")
	[ "$base" = Makefile ] && base=t800-fm-Kbuild
	cp "$f" "$K/$base"
done
# Standalone modemd sources are shipped in modemd/; flatten for abuild.
for f in "$D"/modemd/*.c "$D"/modemd/*.h; do
	cp "$f" "$D/$(basename "$f")"
done
# 32-bit VENC HAL shim and helper sources live in venc/; flatten too.
for f in "$D"/venc/t800_venc_*; do
	cp "$f" "$D/$(basename "$f")"
done
echo "prepared $K and $D"
