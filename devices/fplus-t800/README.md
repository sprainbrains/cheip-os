# Fplus T800 (`fplus-t800`)

Fplus T800 / product O621PQ (`tb8788p1_64_bsp`): MediaTek **MT6771V/C**
(Helio P60, 8 cores), 4 GB RAM, 1200×1920 Himax HX8279 panel on DSI0,
Silead gslX680 touch, MT6358 PMIC, MT6370 charger/TCPC/fuel gauge, MT6631
Wi-Fi/Bluetooth/GPS. 64-bit (`aarch64`).

The kernel is mainline **Linux 7.3.6** with the T800 patch set from the
`t800-linux` port (`7.3.6-wifi1`). The userland is Cheip OS (postmarketOS
edge, OpenRC): the shell renders straight on KMS/DRM with the Panfrost
GPU, and the kernel command line keeps the MediaTek `bootopt` option.

## Install

The tested installation keeps the stock T800 partition table: `boot.img`
goes to **`boot_a`** (`p29`, 32 MiB) and the ext4 root filesystem
`fplus-t800-root.img` goes to **`userdata`** (`p50`).  The internal rootfs
is therefore replaced; nothing is repartitioned, and Cheip OS does not
need a microSD card.

1. Back up `boot_a` and `userdata` if you may want to return to the
   stock Android system: `dd if=/dev/block/by-name/boot_a
   of=boot_a-backup.img bs=1M` (and the same for `userdata`).
2. Flash both images, either from fastboot:
   ```sh
   fastboot flash boot_a boot.img
   fastboot flash userdata fplus-t800-root.img
   ```
   or through MediaTek preloader/DA with `mtkclient`:
   ```sh
   mtk.py w boot_a boot.img
   mtk.py w userdata fplus-t800-root.img
   ```
   (`fastboot boot` does not work on the T800 LK; `flash` does.)
3. Reboot. First boot takes about 40–60 seconds.
4. Cheip OS starts `cheip-shell` on the 1200×1920 panel.  The USB gadget
   `Cheip OS` comes up automatically; the device is `172.16.42.1` and
   hands the host a DHCP lease (172.16.42.x).  SSH: user `cheip`,
   password `147147`.

To return to the stock system, restore the saved `boot_a` and `userdata`
images.  `boot-fallback.img` is a rescue boot image (stock 4.14 kernel +
small USB-NCM shell) that can be written to `boot_a` if the mainline
kernel ever fails to boot; it does not touch `userdata`.

The web installer steps are in [`install.json`](install.json).

## What's here

- [`kernel/`](kernel): the 28 T800 kernel patches (panfrost OPP/IRQ fix,
  Silead gslX680 bring-up, MT6771/MT6358 audio including the Hostless_Speech
  modem voice path and its PCM-pointer guard, cpufreq, thermal zones,
  MT6370 gauge/charger, xHCI IPPC, `phy-mtk-tphy` force-device-mode for
  peripheral-only USB, L2CAP compat), the consolidated
  `mt6771-fplus-t800.dts` (valid `/chosen` bootargs, stock EMI/DRAM nodes,
  LK-safe reserved-memory, LK-provided ramoops parameters), the working
  `7.3.6-wifi1` config and `dtbwrap.py` (wraps the FDT in the MediaTek
  DTBO table that LK expects in `boot.img`).
- [`pmaports/linux-fplus-t800/APKBUILD`](pmaports/linux-fplus-t800/APKBUILD):
  mainline kernel package; `build/prepare-aports.sh` copies the patches,
  DTS and config next to it.
- [`device-fplus-t800/`](device-fplus-t800): `device-fplus-t800` package:
  `deviceinfo` (fastboot/v2 geometry matching stock T800), Silead
  calibration rule, boot-time touch rebind (`fplus-t800-touch`), audio
  route + speaker-amp gate service, Wi-Fi/BT bring-up service (vendor WMT
  order plus the `t1100-wifi-func-on` helper that triggers WMT FUNC_ON so
  `wlan_drv_gen3` creates `wlan0`; Bluetooth HCI is loaded after `wlan0`),
  `shell.env`, `cheip-fingerprint` (fast MMIO GPIO bit-bang capture plus
  FocalTech FT9348/FT9391 multi-finger template enroll/match through the
  vendor HAL and TA under the bundled bionic runtime; used by the lock
  screen and Settings > Security & privacy via `cheip-helper
  fingerprint`), and the `fplus-t800-sdcard` service/udev rule that mounts
  the microSD card at `/media/sdcard`. The kernel config also builds the
  MT6370 LED flash driver and the DTS provides the MT6370 flashlight node
  for the torch.  Camera bring-up is built in: patches 0024/0025 add the
  MT6771 CSI-RX PHY compatible plus built-in `cam_mclk`, `t800_cam_pwr` and
  `t800_cam_gpio`; `t800-camera.dtsi` appends the sensor/CSI/CAM nodes
  (keeping `i2c-14`/`i2c-15` bus numbering), and the kernel config builds
  `imx214`, `ov8858`, `ccs-pll` and `phy-mtk-mipi-csi-0-5` as modules;
  `linux-fplus-t800` also builds/installs `t800_cam`/`t800_camrx`, so the
  rear IMX214 and front OV8858 V4L2 capture nodes appear automatically on
  boot with no runtime overlays or Python scripts. The shell preview uses
  the full Bayer frame with a fast 2x2 demosaic and LUT colour grade; the
  V4L2 queue allocates cacheable non-coherent buffers (vb2 cache
  maintenance), so the frame copy is a cached `memcpy`, then demosaic and
  display rotation run in one cached 4-thread pass (no extra RGBA turn), and
  the Camera tuning app (`camcfg`, vertical-only scroll pinned to the card
  width) stores colour/gamma/ISO defaults separately for the front and rear
  camera in prefs. The Camera app has a sensor-mode chip: IMX214 1080p60,
  3840×2160 4K and 4208×3120 13 MP; OV8858 1632×1224 and 3264×2448 8 MP.
  `t800_camrx_set_sensor_mode` (driven from `t800_cam` `S_FMT`) switches
  the sensor and TG geometry, with CMA raised to 192 MB for the larger raw
  buffers. Video recording from the raw Bayer preview uses the MT6771
  hardware H.264 VENC (`t800_venc.ko` + `/dev/Vcodec`, stock 32-bit
  `libvcodecdrv.so` through the 32-bit bionic helper built from
  `device-fplus-t800/venc/`), with openh264enc as fallback for frames
  beyond H.264 level 4.1. The VENC accepts 1920×1080@60, 1080×1920 (1088-padded) and
  1632×1224 but not 3840×2160; the preview/demosaic branch stays
  half-resolution (1080p30 from 4K mode, 540p60 from 1080p mode).
  The 1920×1080 IMX214 mode uses the 3840×2160 analog window
  (`184..4023 × 480..2639`), 2×2 BAYER binning and zero digital crop
  offsets, preserving the full 16:9 field of view. The 1080p mode also uses
  the vendor 2×2-binning timing registers (`0x3A03=0x08`, `0x3A04=0x08`,
  `0x3A05=0x04`), fixing the duplicated right 192 columns of every second
  row. Frames complete on `HW_PASS1_DONE` (the first partial frame after
  STREAMON/resume is dropped) and the cacheable non-coherent V4L2 buffers
  are cleaned/invalidated on all online CPUs in buf_prepare()/buf_finish() so
  photos and previews stay complete.
  The rear IMX214 has a DW9714 VCM (`i2c-14`, `0x0c`): tap the preview picture to run contrast
  autofocus over that region (a focus ring marks the tap); the front OV8858
  is fixed-focus and the UI says so.  Classic FM
  radio uses the out-of-tree MT6631 `fmradio_drv` module, the kernel's
  CONNSYS I2S/ASRC `Capture_FM` PCM (patch 0027) and the Radio & stations
  app; the PN553 NFC reader is driven in userspace over `i2c-3` and
  `gpiochip0` with Settings > NFC, a quick toggle and tag cards (udev rule
  `99-fplus-t800-nfc.rules`). A separate **NFC Test** app
  (`apps/nfctest`, installed as `/usr/bin/cheip-nfctest`) takes an
  exclusive lock so the shell releases the PN553, and shows live scanning,
  tag UID/technology/NDEF and a log for hands-on tag tests; the shell
  reopens NFC when the app closes. `fplus-t800-audio` also routes CONNSYS I2S
  into UL3, and `fplus-t800-connectivity` loads `fmradio_drv` at boot
  after WMT/CONSYS power-on. The MT6358 headphone jack is detected by the
  out-of-tree `t800-accdet` module (built by `linux-fplus-t800` and loaded
  by `fplus-t800-audio`); `fplus-t800-audio` routes headphones or speaker
  automatically according to the jack (a plug mutes the speaker amp; the
  two share the same HPL/HPR analog output); the FM page can keep the
  headset as antenna and enable the speaker as well. Volume runs through
  an ALSA softvol master (100 dB range, silent at zero) with the codec
  headphone stage at its +8 dB top gain so 100% reaches the original maximum
  loudness; the notification center, vertical volume panel and Settings >
  Sound expose the active channel's level, stored separately for speaker and
  headphones.
  Front-camera preview mirrors along the screen-correct axis in landscape,
  so the selfie is not upside down.
  The `fplus-t800-modem-supervisor` / `fplus-t800-modem-restart` runtime restarts
  the modem stack automatically when CCCI reports a fatal MD exception
  (`md1:5`), so mobile network recovers without a reboot.
- [`build.sh`](build.sh): builds the kernel and device package with
  `pmbootstrap`.
- [`STATUS.md`](STATUS.md): per-component status and known limits.

## Vendor firmware and modules (not in git)

The MT6631 Wi-Fi/Bluetooth and the Silead touch firmware are vendor blobs
and cannot be committed here. They are the same files used by the
`t800-linux` port. Create an ignored `blobs/` directory with the files
from the tablet's own stock system (or from a trusted `t800-linux` dump):

```
blobs/modules/  wmt_drv.ko wlan_drv_gen3.ko mtk_btif_drv.ko t1100_bt.ko
                gps_drv.ko stk3338.ko
blobs/firmware/ WIFI_RAM_CODE_6759 ROMv4_be_patch_1_1_hdr.bin
                ROMv4_be_patch_1_0_hdr.bin soc3_0_ram_mcu_e1_hdr.bin
                soc3_0_ram_bt_1_1_hdr.bin soc3_0_ram_bt_1a_1_hdr.bin
                BT_FW.cfg WMT_SOC.cfg
                mt6631_fm_v1_patch.bin mt6631_fm_v1_coeff.bin fm_cust.cfg
blobs/silead/   gsl1680.fw        (stock Silead X621_8_HT_GG.fw)
blobs/fingerprint/
                bin/linker64 bin/sh
                lib64/*.so        (Android bionic libs used by the vendor HAL)
                fingerprint.default.so ff_ta.elf halcfg.bin
blobs/venc/
                linker libc.so libm.so libdl.so libc++.so
                libvcodecdrv.so libvcodec_utility.so libvcodec_oal.so
                libmp4enc_sa.ca7.so libvp8dec_sa.ca7.so libvc1dec_sa.ca7.so
                (32-bit bionic runtime + stock MT6771 VENC HAL)
```

The optional `fplus-t800-firmware` package (built locally from `blobs/`,
not committed) installs all of them into `/lib/firmware` and
`/lib/modules/7.3.6-wifi1/updates/wifi/` and runs `depmod`; it also
installs the fingerprint runtime under `/usr/lib/fplus-t800-fp/` and the
32-bit VENC runtime under `/usr/lib/fplus-t800-venc/`. The matching 32-bit
shim libraries and `t800-venc-enc` helper are built from the GPL sources in
`device-fplus-t800/venc/` by the `device-fplus-t800` package.
Without it Cheip OS still boots; the touchscreen stays unconfigured (no
firmware), Wi-Fi/Bluetooth/GPS/fingerprint are unavailable, and camera
recording falls back to software openh264enc (no hardware VENC runtime)
until the package is installed.

Fingerprint from a root shell (or through
`doas /usr/libexec/cheip/cheip-helper fingerprint ...`):

```sh
cheip-fingerprint enroll    # 15 frames: touch and move the finger each step
cheip-fingerprint verify    # exit 0 = match
cheip-fingerprint list      # enrolled finger slots
cheip-fingerprint remove N  # remove one finger (no argument: all)
cheip-fingerprint status    # ready | no-template | unavailable
```

On the lock screen a fingerprint button appears when templates are
enrolled; Settings > Security & privacy lists each enrolled finger (up
to 5) and has Add fingerprint / remove. Enrollment opens an animated
wizard, takes 15 fast frames (about 15 s) and shows the step and what to
do (`1 / 15` ... `15 / 15`): touch with the centre, move slightly
up/down/left/right, rotate, use the fingertip edge (like Android/GNOME
enrollment), keeping the finger on the sensor between steps; Cancel
aborts it. Each frame becomes a template under
`/var/lib/cheip/fp/fingers/<slot>/` and verification loads all templates
of all fingers in one pass, accepting any match.

## Language and keyboard

The interface language is switched in Settings > System > Languages
(English, Italiano, Русский); the on-screen keyboard follows it. The
keyboard also has its own layout switch: the `EN`/`РУ` key on the bottom
row (and Settings > Keyboard > Keyboard language) switches between Latin
QWERTY and Cyrillic ЙЦУКЕН, and the space bar shows the active layout.
Russian letters support Shift and hold-е for ё.

## microSD card

The microSD card (`/dev/mmcblk1p1`) is mounted automatically by
`fplus-t800-sdcard` (OpenRC service + udev rule) at `/media/sdcard` and
shown in Settings > Storage and Files. If the card rejects writes in UHS
mode on mainline `mtk-sd`, the service falls back to a read-only
(`ro,noload`) mount so its contents remain visible and readable.

## Build

With pmbootstrap initialised for `fplus-t800` (pmaports on edge):

```sh
sh devices/fplus-t800/build.sh                     # kernel + device package
# Cheip OS packages (official prebuilt aarch64 shell or your cross build)
sh scripts/pmaports-cheip.sh                       # when building from this repo
pmbootstrap build --arch aarch64 cheip-shell postmarketos-ui-cheip
# optional, if devices/fplus-t800/blobs/ has the vendor files:
sh devices/fplus-t800/build/make-blobs-aport.sh
pmbootstrap checksum fplus-t800-firmware
pmbootstrap build --arch aarch64 fplus-t800-firmware
pmbootstrap -y install --zap --password 147147 --add fplus-t800-firmware
pmbootstrap export out
```

The prebuilt shell used for the local image is the official aarch64
`cheip-shell` package from the Cheip OS OTA repository (the release
workflow builds the shell from `shell/` on CI).  `boot.img` is produced by
`boot-deploy` from the kernel package's `vmlinuz` and compressed initramfs
and the `mt6771-fplus-t800.dtb` wrapped by `dtbwrap.py`.

## Status

See [`STATUS.md`](STATUS.md). Verified on a real T800: the kernel boots
from `boot_a` with the stock partition table, the rootfs lives on
`userdata`, `cheip-shell` renders on the DSI panel through GPU
linuxkms/femtovg, touch binds automatically, Wi-Fi connects and passes
traffic, Bluetooth and the MT6370 flashlight work, battery charging is
reported, the FocalTech fingerprint sensor captures, enrolls and verifies
a finger and unlocks the lock screen with the optional runtime blobs, and
the `Cheip OS` NCM/ACM gadget provides SSH at 172.16.42.1. Deep suspend
and resume (RTC wake, USB gadget detach/`mtu3_reinit`/re-attach, modem/LTE and shell) work
through the `t800-deep-suspend` module and `fplus-t800-suspend`/
`cheip-sleep`; SMS/MMS, LTE data and calls with two-way voice run through
`fplus-t800-modemd`. Display, touch, GPU, Wi-Fi/Bluetooth, flashlight,
battery/charging, speaker/mic route, USB gadget, ambient light,
fingerprint, FM radio, NFC and auto-rotate are wired; host OTG,
GPS and hardware video decode/encode are not enabled (4K hardware video
encoding is tracked in [`docs/TODO.md`](../../docs/TODO.md)).
