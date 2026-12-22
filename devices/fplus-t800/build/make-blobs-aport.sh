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
	firmware/BT_FW.cfg firmware/WMT_SOC.cfg silead/gsl1680.fw; do
	[ -f "$B/$f" ] || { echo "missing blobs/$f" >&2; exit 1; }
done

rm -rf "$P"; mkdir -p "$P"
cp "$B"/modules/*.ko "$B"/firmware/* "$B"/silead/gsl1680.fw "$P"/
cat > "$P/APKBUILD" <<'EOF'
# Maintainer: sprainbrains <sprainbrains@users.noreply.github.com>
# Local-only package: vendor blobs from the T800; never commit them.
pkgname=fplus-t800-firmware
pkgver=1
pkgrel=0
pkgdesc="Fplus T800 MT6631 Wi-Fi/BT/GPS firmware, Silead touch firmware and WMT modules"
url="https://github.com/sprainbrains/cheip-os"
arch="aarch64"
license="proprietary"
options="!check !strip !tracedeps !archcheck"
install="$pkgname.post-install"
source="wmt_drv.ko wlan_drv_gen3.ko mtk_btif_drv.ko t1100_bt.ko gps_drv.ko stk3338.ko
	WIFI_RAM_CODE_6759 ROMv4_be_patch_1_1_hdr.bin ROMv4_be_patch_1_0_hdr.bin
	soc3_0_ram_mcu_e1_hdr.bin soc3_0_ram_bt_1_1_hdr.bin soc3_0_ram_bt_1a_1_hdr.bin
	BT_FW.cfg WMT_SOC.cfg gsl1680.fw fplus-t800-firmware.post-install"
build() { :; }
package() {
	mkdir -p "$pkgdir"/lib/firmware "$pkgdir"/lib/modules/7.3.6-wifi1/updates/wifi
	for f in WIFI_RAM_CODE_6759 ROMv4_be_patch_1_1_hdr.bin ROMv4_be_patch_1_0_hdr.bin \
		soc3_0_ram_mcu_e1_hdr.bin soc3_0_ram_bt_1_1_hdr.bin soc3_0_ram_bt_1a_1_hdr.bin \
		BT_FW.cfg WMT_SOC.cfg; do
		install -Dm644 "$srcdir/$f" "$pkgdir/lib/firmware/$f"
	done
	install -Dm644 "$srcdir/gsl1680.fw" "$pkgdir/lib/firmware/silead/gsl1680.fw"
	for f in wmt_drv wlan_drv_gen3 mtk_btif_drv t1100_bt gps_drv stk3338; do
		install -Dm644 "$srcdir/$f.ko" "$pkgdir/lib/modules/7.3.6-wifi1/updates/wifi/$f.ko"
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
