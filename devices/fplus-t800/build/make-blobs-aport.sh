#!/bin/sh
# Build the optional fplus-t800-firmware aport from the local blobs/ folder.
#   make-blobs-aport.sh <aports-dir>
# The blobs are vendor files taken from the tablet (ignored by git); this
# script only stages them in pmaports/cheip/fplus-t800-firmware so that
# `pmbootstrap checksum fplus-t800-firmware` and `pmbootstrap build` can run.
set -eu
D=$(dirname "$(readlink -f "$0")")
DEV=$(cd "$D/.." && pwd)
PMA=${1:-$(pmbootstrap config aports)}
B="$DEV/blobs"
P="$PMA/cheip/fplus-t800-firmware"

for f in modules/wmt_drv.ko modules/wlan_drv_gen3.ko modules/mtk_btif_drv.ko \
	modules/t1100_bt.ko modules/gps_drv.ko modules/stk3338.ko \
	firmware/WIFI_RAM_CODE_6759 firmware/ROMv4_be_patch_1_1_hdr.bin \
	firmware/ROMv4_be_patch_1_0_hdr.bin firmware/soc3_0_ram_mcu_e1_hdr.bin \
	firmware/soc3_0_ram_bt_1_1_hdr.bin firmware/soc3_0_ram_bt_1a_1_hdr.bin \
	firmware/BT_FW.cfg firmware/WMT_SOC.cfg \
	firmware/mt6631_fm_v1_patch.bin firmware/mt6631_fm_v1_coeff.bin \
	firmware/fm_cust.cfg silead/gsl1680.fw \
	fingerprint/bin/linker64 fingerprint/bin/sh \
	fingerprint/fingerprint.default.so fingerprint/ff_ta.elf \
	fingerprint/halcfg.bin; do
	[ -f "$B/$f" ] || { echo "missing blobs/$f" >&2; exit 1; }
done

FP_LIBS="ld-android.so libbase.so libbinder.so libc.so libc++.so
	libcgrouprc.so libcutils.so libdl_android.so libdl.so liblog.so
	liblzma.so libm.so libprocessgroup.so libutils.so libvndksupport.so libz.so"
for l in $FP_LIBS; do
	[ -f "$B/fingerprint/lib64/$l" ] || { echo "missing blobs/fingerprint/lib64/$l" >&2; exit 1; }
done

VENC_FILES="linker libc.so libm.so libdl.so libc++.so libvcodecdrv.so
	libvcodec_utility.so libvcodec_oal.so libmp4enc_sa.ca7.so
	libvp8dec_sa.ca7.so libvc1dec_sa.ca7.so"
for f in $VENC_FILES; do
	[ -f "$B/venc/$f" ] || { echo "missing blobs/venc/$f" >&2; exit 1; }
done

rm -rf "$P"; mkdir -p "$P"
cp "$B"/modules/*.ko "$B"/firmware/* "$B"/silead/gsl1680.fw "$P"/
for f in linker64 sh; do cp "$B/fingerprint/bin/$f" "$P/fp-$f"; done
for f in fingerprint.default.so ff_ta.elf halcfg.bin; do cp "$B/fingerprint/$f" "$P/fp-$f"; done
for l in $FP_LIBS; do cp "$B/fingerprint/lib64/$l" "$P/fp-$l"; done
for f in $VENC_FILES; do cp "$B/venc/$f" "$P/venc-$f"; done

cat > "$P/APKBUILD" <<'EOF'
# Maintainer: sprainbrains <sprainbrains@users.noreply.github.com>
# Local-only package: vendor blobs from the T800; never commit them.
pkgname=fplus-t800-firmware
pkgver=1
pkgrel=1
pkgdesc="Fplus T800 MT6631 Wi-Fi/BT/GPS/FM firmware, Silead touch firmware, FocalTech fingerprint runtime, MT6771 VENC runtime and WMT modules"
url="https://github.com/sprainbrains/cheip-os"
arch="aarch64"
license="proprietary"
options="!check !strip !tracedeps !archcheck"
install="$pkgname.post-install"
source="wmt_drv.ko wlan_drv_gen3.ko mtk_btif_drv.ko t1100_bt.ko gps_drv.ko stk3338.ko
	WIFI_RAM_CODE_6759 ROMv4_be_patch_1_1_hdr.bin ROMv4_be_patch_1_0_hdr.bin
	soc3_0_ram_mcu_e1_hdr.bin soc3_0_ram_bt_1_1_hdr.bin soc3_0_ram_bt_1a_1_hdr.bin
	BT_FW.cfg WMT_SOC.cfg mt6631_fm_v1_patch.bin mt6631_fm_v1_coeff.bin
	fm_cust.cfg gsl1680.fw fplus-t800-firmware.post-install
	fp-linker64 fp-sh fp-fingerprint.default.so fp-ff_ta.elf fp-halcfg.bin
	fp-ld-android.so fp-libbase.so fp-libbinder.so fp-libc.so fp-libc++.so
	fp-libcgrouprc.so fp-libcutils.so fp-libdl_android.so fp-libdl.so fp-liblog.so
	fp-liblzma.so fp-libm.so fp-libprocessgroup.so fp-libutils.so
	fp-libvndksupport.so fp-libz.so
	venc-linker venc-libc.so venc-libm.so venc-libdl.so venc-libc++.so
	venc-libvcodecdrv.so venc-libvcodec_utility.so venc-libvcodec_oal.so
	venc-libmp4enc_sa.ca7.so venc-libvp8dec_sa.ca7.so venc-libvc1dec_sa.ca7.so"
build() { :; }
package() {
	mkdir -p "$pkgdir"/lib/firmware "$pkgdir"/lib/modules/7.3.6-wifi1/updates/wifi
	for f in WIFI_RAM_CODE_6759 ROMv4_be_patch_1_1_hdr.bin ROMv4_be_patch_1_0_hdr.bin \
		soc3_0_ram_mcu_e1_hdr.bin soc3_0_ram_bt_1_1_hdr.bin soc3_0_ram_bt_1a_1_hdr.bin \
		BT_FW.cfg WMT_SOC.cfg mt6631_fm_v1_patch.bin mt6631_fm_v1_coeff.bin \
		fm_cust.cfg; do
		install -Dm644 "$srcdir/$f" "$pkgdir/lib/firmware/$f"
	done
	install -Dm644 "$srcdir/gsl1680.fw" "$pkgdir/lib/firmware/silead/gsl1680.fw"
	for f in wmt_drv wlan_drv_gen3 mtk_btif_drv t1100_bt gps_drv stk3338; do
		install -Dm644 "$srcdir/$f.ko" "$pkgdir/lib/modules/7.3.6-wifi1/updates/wifi/$f.ko"
	done
	# FocalTech FT9348/FT9391 runtime: Android bionic linker + vendor HAL + TA
	mkdir -p "$pkgdir"/usr/lib/fplus-t800-fp/bin "$pkgdir"/usr/lib/fplus-t800-fp/lib64
	install -Dm755 "$srcdir/fp-linker64" "$pkgdir/usr/lib/fplus-t800-fp/bin/linker64"
	install -Dm755 "$srcdir/fp-sh" "$pkgdir/usr/lib/fplus-t800-fp/bin/sh"
	for l in ld-android.so libbase.so libbinder.so libc.so libc++.so \
		libcgrouprc.so libcutils.so libdl_android.so libdl.so liblog.so \
		liblzma.so libm.so libprocessgroup.so libutils.so libvndksupport.so libz.so; do
		install -Dm644 "$srcdir/fp-$l" "$pkgdir/usr/lib/fplus-t800-fp/lib64/$l"
	done
	install -Dm755 "$srcdir/fp-fingerprint.default.so" "$pkgdir/usr/lib/fplus-t800-fp/fingerprint.default.so"
	install -Dm755 "$srcdir/fp-ff_ta.elf" "$pkgdir/usr/lib/fplus-t800-fp/ff_ta.elf"
	install -Dm644 "$srcdir/fp-halcfg.bin" "$pkgdir/usr/lib/fplus-t800-fp/halcfg.bin"
	# MT6771 VENC runtime: 32-bit bionic linker + stock H.264 encoder HAL
	mkdir -p "$pkgdir"/usr/lib/fplus-t800-venc
	install -Dm755 "$srcdir/venc-linker" "$pkgdir/usr/lib/fplus-t800-venc/linker"
	for l in libc.so libm.so libdl.so libc++.so libvcodecdrv.so \
		libvcodec_utility.so libvcodec_oal.so libmp4enc_sa.ca7.so \
		libvp8dec_sa.ca7.so libvc1dec_sa.ca7.so; do
		install -Dm644 "$srcdir/venc-$l" "$pkgdir/usr/lib/fplus-t800-venc/$l"
	done
}
sha512sums="SKIP"
EOF
cat > "$P/fplus-t800-firmware.post-install" <<'EOF'
#!/bin/sh
depmod -a 7.3.6-wifi1 >/dev/null 2>&1 || depmod 7.3.6-wifi1 >/dev/null 2>&1 || true
exit 0
EOF
chmod +x "$P/fplus-t800-firmware.post-install"
echo "staged $P"
