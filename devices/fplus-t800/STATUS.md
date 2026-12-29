# Fplus T800 (`fplus-t800`) port status

Kernel: mainline **7.3.6-wifi1** with the T800 patches (25 patches in
`kernel/`), consolidated DTS `mt6771-fplus-t800.dts` + `t800-camera.dtsi`.

| Component | Model | Status | Notes |
|---|---|---|---|
| Display | Himax HX8279 1200×1920, DSI0 | Works | `DRM_MEDIATEK` + panel driver built in; `backlight` PWM node in DTS; verified on device with `cheip-shell` on KMS/DRM (linuxkms-femtovg, GPU). |
| Touch | Silead gslX680 / X621, I2C-GPIO 82/83, reset/power GPIO158/56 | Works (with firmware) | Kernel patch runs the vendor-style init; `/lib/firmware/silead/gsl1680.fw` is supplied by `fplus-t800-firmware`. The driver probes before the rootfs is mounted, so `fplus-t800-touch` rebinds `13-0040` after localmount; verified `silead_ts` as `/dev/input/event2`. Calibration rule 99-silead. |
| Fingerprint | FocalTech FT9348/FT9391 (chip ID 0x9391) on SPI0 GPIO bit-bang | Works (with blobs) | CS86, CLK88, MOSI87, MISO85, PWR79, RST162; GPIO bit-bang replaces the vendor trustlet SPI transport. The vendor HAL and TA run under the bundled Android bionic runtime; `cheip-fingerprint` captures 40x196 frames and enrollment stores 15 frames from different finger positions/sides through an animated wizard (with Cancel) and up to 5 fingers can be enrolled, matching against any saved template. Lock screen button and Settings > Security & privacy enrollment use `cheip-helper fingerprint`. Needs `fplus-t800-firmware`. |
| GPU | Mali-G72 MP3 via Panfrost | Works | OPP 698/743/800 MHz, `VSRAM_GPU` fixed 925 mV in DTS; IRQ loop bounded patch; cheip-shell uses the GPU renderer. |
| Audio | MT6771 AFE + MT6358 codec, GPIO160 speaker amp | Works | `mt6771-mt6358` machine driver; route set at boot; amp gated to playback; analog mic on AIN0. Volume uses the MT6358 `Headphone` volume control (the `Speaker` control is only a pswitch; the speaker amp is fed from Headphone L/R Ext Spk Amp), so the media/ring sliders and volume keys change the actual level. Jack detection is not enabled. |
| Wi-Fi | MT6631 CONSYS (vendor WMT) | Works (with blobs) | `mtk_btif_drv` → `wmt_drv` → `wlan_drv_gen3`; `fplus-t800-connectivity` loads WLAN after the WMT ROM patch and creates `wlan0`; NetworkManager connects automatically and scans work. The bundled `t1100_bt.ko` is patched so `t1100_bt_close()` no longer calls `mtk_wcn_wmt_func_off`: with Bluetooth off (the default) WMT no longer powers down CONSYS and kills Wi-Fi. Needs `fplus-t800-firmware`. |
| Bluetooth | MT6631 HCI over STP | Works (with blobs) | `fplus-t800-connectivity` loads `t1100_bt` only after `wlan0` exists and starts BlueZ; verified `hci0` and default controller `Powered: yes` / Audio Sink+Source. |
| Battery / charger | MT6358 gauge + MT6370 charger | Works | Gauge + fast-charge patches; `mt6370-battery` reports capacity/status, `mt6370-charger` online/charging (verified on device). |
| Flashlight | MT6370 FLED (2 channels, joint torch/strobe) | Works | `CONFIG_LEDS_CLASS_FLASH=y` + `CONFIG_LEDS_MT6370_FLASH=y`; DTS `flashlight/led@0` (`led-sources = <0 1>`, 300 mA torch / 1.2 A strobe / 2.4 s timeout); `/sys/class/leds/white:flash`, writable by `cheip` (verified max brightness 23 and off). |
| Sensors | STK3338 ALS, ICM42607 accel/gyro, MMC5603 compass on i2c-gpio | Works (with blobs for ALS) | IIO drivers; auto-rotate reads the mount matrix from the device-tree `invensense,mount-matrix` property too (fixes the 180° landscape flip) then `in_accel_*`. |
| Thermal | MT8183-compatible auxadc thermal, 6 zones | Works (cold boot + resume) | Patch 0008 registers all six zones (`cpu`, `soc`, `gpu`, `md1`, `cpu-little`, `cpu-big`); patch 0026 re-initializes the AUXADC/thermal blocks on resume because deep suspend resets them (otherwise `temp` is `ENODATA`). Verified on device at cold boot and after `mem` suspend. |
| microSD | MSDC1 `/dev/mmcblk1p1` (ext4/vfat/exfat) | Works (ro fallback) | `fplus-t800-sdcard` OpenRC service + udev rule mounts at `/media/sdcard`; Settings > Storage and Files show the card. The tested card hit UHS write I/O errors on mainline `mtk-sd`, so the service falls back to `ro,noload`. |
| USB | MTU3 gadget (NCM/ACM) via `cheip-usb` | Works (verified) | Peripheral-only DT + `phy-mtk-tphy` `mediatek,force-device-mode` (patch 0018); `cheip-usb` brings up serial + NCM at 172.16.42.1, host DHCP 172.16.42.x, SSH user `cheip`. Deep suspend keeps the gadget bound through suspend (patch 0022); `fplus-t800-suspend` detaches the configfs gadget, triggers the kernel `mtu3_reinit` helper (patch 0023) to re-initialize PHY/controller/CSR state, and re-attaches the gadget to the same UDC on resume. Host OTG is not enabled in this image. |
| Storage | Internal eMMC `userdata` (`p50`); microSD MSDC1 | Works | Rootfs is ext4 on internal `userdata`; `boot_a` (`p29`) holds `boot.img`. Stock GPT is unchanged. microSD works as removable storage. |
| Suspend | deep `mem` / s2idle | Works | `t800-deep-suspend.ko` (SPM/SSPM/MCDI handshake + PSCI CPU_SUSPEND, loaded at boot via `fplus-t800-deep-suspend-load`) selects deep `mem`; falls back to `s2idle` without it. `fplus-t800-suspend` unbinds BTIF/magnetometer before sleep and restores them, re-initializes `mtu3` via `mtu3_reinit` and re-attaches the USB gadget after wake; `cheip-sleep` handles RTC alarms, screen-off state and auto-sleep guards (`no-sleep`, `sleep-plugged`, `sleep-with-ssh`). Verified 10/15/50 s deep sleeps, repeated cycles, `cheip-sleep`, USB/SSH, modem/LTE, shell, backlight and OVL IRQ state after resume. |
| Headphone jack | MT6358 ACCDET | Not enabled | Jack detection (`t800-accdet`) and automatic speaker/headphone route are not built into this image. |
| Camera | IMX214 (rear) + OV8858 (front) + CSI-RX | Works (both cameras) | Baked camera DTB (`t800-camera.dtsi`, sensors `orientation`/`rotation`, 9th `seninf` reg window), built-in `cam_mclk`/`t800_cam_pwr`/`t800_cam_gpio`, and autoloaded `t800_camrx`, `t800_cam`, `imx214`, `ov8858`, `ccs-pll`, `phy-mtk-mipi-csi-0-5` modules from `linux-fplus-t800`. `t800_cam` exposes two V4L2 nodes sharing CAM_A/TG: rear IMX214 1920x1080 `RG10` (`video0`) and front OV8858 1632x1224 `BG10` (`video1`), with SENINF route selection per active node. The shell takes the full raw Bayer frame and does a fast 2x2 demosaic at half resolution for preview (full field of view, no 720x540 crop) and a full-resolution bilinear demosaic for photos; black levels are 64 (IMX214) and 16 (OV8858), with software grey-world WB for the front sensor. AE runs over I2C (`i2c-14`/`i2c-15`); the Camera tuning app (`camcfg`) exposes colour temperature/tint, saturation, gamma and ISO with live preview and saved defaults. Cold boot, preview/still and deep-suspend resume verified; udev `video`/`v4l-subdev` permissions and an early `video4linux` uevent replay keep `/dev/v4l/by-path` links reliable. SMI LARB MMU bypass fixes zero frames. |
| Modem / LTE | MT6771 modem (CCCI) | Works (mainline 7.3.6) | `t800_ccci`/`t800_ccmni` kernel modules (ccmni0..ccmni7) + standalone `fplus-t800-modemd` (stock `ccci_fsd`/`ccci_mdinit` runtime). `md1:4`, SIM, LTE attach and mobile data over the modem-assigned CCMNI interface work after cold boot: `AT+EGTYPE=1`, `AT+EIFCONFIG=3`, `AT+EIAREG=1`, `AT+EDALLOW=1` and `AT+EIAAPN` before the radio cycle; the APN is taken from prefs or derived from the IMSI/provider table on first boot. `+EIF` selects the matching `ccmniN`, then `AT+EIF=<ifid>,"ifst","up",1`; verified ping/DNS/HTTP on LTE. Incoming/outgoing calls and two-way voice audio work (`+EAIC` approval, `+CLCCS`/`+CLCC` polling, `ATA` retries, number normalization, `Hostless_Speech` voice route) and SMS/MMS transport lives in modemd. Cheip shell shows operator/2G-3G-LTE/bars, Network mode chooser and APN/MMS settings; mode changes apply immediately via `AT+ERAT` + CFUN cycle (no reboot). A fatal MD exception (`ctrl MD_EX` / EE init) now sets `/sys/kernel/ccci/boot` to `md1:5`; the supervisor detects it and restarts the whole modem stack (daemons, CCCI module, modemd) automatically instead of requiring a reboot, and the shell re-establishes mobile data afterwards when `t_dati` is enabled. |
| GPS | MT6631 GNSS + bionic `mnld` | Not working | Needs the Android bionic userspace from t800-linux/gps. |
| Video decode | MTK VDEC | Not working | No mainline VDEC driver; software decode only. |
| HDMI | IT66121 + DPI0 | Partial | Present in DTS; tested to 720p60 on t800-linux (12-bit DPI limits 1080p). |
| ZRAM | zram/zsmalloc modules | Works | Kernel config `CONFIG_ZRAM=m`, `CONFIG_ZSMALLOC=m`; Cheip shell sets it up when enabled. |

## Verified on hardware

- Booted 2026-12-22 on Fplus T800 (4 GB RAM, stock GPT) from `boot_a`:
  Linux `7.3.6-wifi1` (final image SHA-256
  `5d2ae8001498133528c5dff991f1ebe78fba42bc89f8f9fa842ffefc610b4cb5`)
  with rootfs on `userdata` (`/dev/mmcblk0p50` ext4).
- `cheip-shell` started (linuxkms-femtovg, GPU renderer, 1200×1920,
  DSI-1 connected/enabled).
- `silead_ts` bound to `/dev/input/event2` automatically via
  `fplus-t800-touch` after `fplus-t800-firmware` installed the firmware.
- USB gadget `1d6b:0104` / `Cheip OS` enumerated; DHCP + SSH works
  (`cheip@172.16.42.1`, password `147147`); `mt6370-battery` charging.
- Wi-Fi: `fplus-t800-connectivity` + `t1100-wifi-func-on` bring up
  `wlan0` automatically after reboot; NetworkManager reports
  `wlan0:wifi:connected`.
- Bluetooth: `t1100_bt` loaded after `wlan0`; `hci0` registered and
  BlueZ default controller is `Powered: yes` with Audio Sink/Source
  roles.
- Wi-Fi associated to the saved network and passes traffic (`ping
  1.1.1.1` succeeds).
- Flashlight: `/sys/class/leds/white:flash` (`max_brightness` 23),
  owned by `cheip`; writing 23 then 0 to `brightness` succeeds with the
  new kernel/DTB.
- Fingerprint sensor (FocalTech FT9348/FT9391, chip ID `0x9391` on
  SPI0 GPIO bit-bang): real finger capture on the live T800; an empty
  frame is rejected (exit 3). The Settings enrollment wizard (animated,
  15 steps with prompts to move the finger) saved 15 frames for
  Fingerprint 1 and 15 frames for Fingerprint 2, and the lock-screen
  fingerprint button unlocked the PIN lock with the enrolled finger.
  Up to 5 fingers are listed and removed individually; verification
  accepts a match against any saved template of any finger. The vendor
  HAL and `ff_ta.elf` algorithm run under the bundled Android bionic
  runtime.
- `boot_a` geometry: header v2, page 2048, base `0x40078000`, kernel
  `0x40200000` (mainline `text_offset=0`), ramdisk `0x55000000`,
  DTBO-wrapped DTB at `0x54000000`; DTB has valid `/chosen/bootargs`,
  stock EMI/DRAM nodes, only LK-safe reserved-memory nodes, and relies
  on LK's `ramoops.mem_address=0x54410000` cmdline parameters.

## Build-verified parts

- Deep suspend verified on the T800: `fplus-t800-suspend test` and
  `cheip-sleep` (screen-off policy) wake on the RTC alarm, all 8 CPUs
  return online at the same boot ID, `suspend_stats/success` increments,
  USB gadget re-enumerates through `mtu3_reinit` and SSH works again,
  modem stays `ready` with LTE data up, shell/backlight survive and the
  secondary OVL IRQ stays static with no DRM timeouts. Earlier 10/15/50 s
  deep-sleep timing tests also passed; five consecutive userspace UDC
  detach/`mtu3_reinit`/re-attach cycles were verified. The 45 s resume
  watchdog and hardware WDT guard the recovery path.
- Camera: cold boot on the T800 brings up `i2c-14`/`i2c-15` camera buses,
  both sensors, SENINF/ANA/CSI and both `/dev/v4l/by-path` capture nodes
  automatically (rear IMX214 1920x1080 and front OV8858 1632x1224); V4L2 and
  shell preview/still return non-zero frames for both cameras with the stock
  `CHEIP_CAMERA_*` environment. Deep sleep (`mem`) with the camera stack
  loaded resumes USB/SSH and capture for both sensors (sensor stream +
  SENINF/ANA/CSI + CAMSYS/LARB are re-initialized in resume callbacks).
- Kernel 7.3.6 + all 25 device patches builds with `Image` + modules + DTB;
  the DTS is compiled and wrapped as a MediaTek DTBO image for LK.
- `device-fplus-t800` package is checked by `tools/device_check.py` and
  built by pmbootstrap.
- Boot image geometry matches the stock T800 `boot.img` (header v2,
  page 2048, base 0x40078000, page offsets, DTBO-wrapped FDT).

## Known limitations

- The shell's ALSA volume control looks for `Master`/`Speaker` controls;
  on this card the hardware gain is `Headphone`/`Lineout` (set to 10/18
  by the device service). Playback works; moving the volume slider to
  0 does not mute the analog amp.
- Without the optional firmware package, touch and wireless do not work
  (the kernel and image still boot).
- Jack detection and hardware video decode are open items (see
  `docs/t800-voice-audio-plan.md` and `docs/t800-mms-plan.md` in
  `t800-linux`). Deep suspend resumes with the USB gadget detached and
  re-attached around a kernel `mtu3_reinit`; the host-side link is
  briefly dropped during that resume. Rapidly repeated suspend cycles can
  leave the vendor WMT/Wi-Fi stack without an association until a reboot;
  single resume cycles and the USB/modem path are stable.
