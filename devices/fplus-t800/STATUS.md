# Fplus T800 (`fplus-t800`) port status

Kernel: mainline **7.3.6-wifi1** with the T800 patches (28 patches in
`kernel/`), consolidated DTS `mt6771-fplus-t800.dts` + `t800-camera.dtsi` +
`t800-modem.dtsi`; out-of-tree CONNSYS I2S FM capture, MT6358 ACCDET jack
detection and PN553 NFC userspace.

| Component | Model | Status | Notes |
|---|---|---|---|
| Display | Himax HX8279 1200×1920, DSI0 | Works | `DRM_MEDIATEK` + panel driver built in; `backlight` PWM node in DTS; verified on device with `cheip-shell` on KMS/DRM (linuxkms-femtovg, GPU). |
| Touch | Silead gslX680 / X621, I2C-GPIO 82/83, reset/power GPIO158/56 | Works (with firmware) | Kernel patch runs the vendor-style init; `/lib/firmware/silead/gsl1680.fw` is supplied by `fplus-t800-firmware`. The driver probes before the rootfs is mounted, so `fplus-t800-touch` rebinds `13-0040` after localmount; verified `silead_ts` as `/dev/input/event2`. Calibration rule 99-silead. |
| Fingerprint | FocalTech FT9348/FT9391 (chip ID 0x9391) on SPI0 GPIO bit-bang | Works (with blobs) | CS86, CLK88, MOSI87, MISO85, PWR79, RST162; GPIO bit-bang replaces the vendor trustlet SPI transport. The vendor HAL and TA run under the bundled Android bionic runtime; `cheip-fingerprint` captures 40x196 frames and enrollment stores 15 frames from different finger positions/sides through an animated wizard (with Cancel) and up to 5 fingers can be enrolled, matching against any saved template. Lock screen button and Settings > Security & privacy enrollment use `cheip-helper fingerprint`. Needs `fplus-t800-firmware`. |
| GPU | Mali-G72 MP3 via Panfrost | Works | OPP 698/743/800 MHz, `VSRAM_GPU` fixed 925 mV in DTS; IRQ loop bounded patch; cheip-shell uses the linuxkms-femtovg GPU renderer. The shell now exports `CHEIP_RENDERER=gpu` itself (the plain linuxkms backend does not), so the compositor imports app dmabufs as GL textures and spawns Linux apps with `GSK_RENDERER=gl`; `CHEIP_WL_DMABUF_V4=all` enables linux-dmabuf v4 feedback for every Wayland client, so Mesa/Wayland EGL (GTK 4, Aeri, Skia/Yandex Music) discovers the Panfrost render node instead of falling back to llvmpipe/swrast. Verified: `eglinfo -p wayland` reports `EGL driver name: panfrost` and `Mali-G72 MC3 (Panfrost)`; Text Editor draws via GSK GL with no swrast, Aeri logs `gl: Mali-G72 MC3 (Panfrost)`; shell log `backend linuxkms-femtovg, renderer GPU`. |
| Audio | MT6771 AFE + MT6358 codec, GPIO160 speaker amp | Works | `mt6771-mt6358` machine driver; route set at boot; amp gated to playback; analog mic on AIN0. Volume runs through an ALSA softvol master (`Cheip Master` on the default PCM, -100..0 dB); the service holds the MT6358 `Headphone` stage at +8 dB (18/18, the original top loudness) and `Lineout` at 0 dB (10/18), so the square-root slider is silent at 0 and reaches the original maximum at 100%. `fplus-t800-audio` follows the ACCDET jack: with a plug inserted it uses the `Audio Playback` HPL/HPR path and keeps the speaker amp off; unplugged it uses `LoudSPK Playback` with amp gating. Both the speaker amplifier and the 3.5 mm jack share the same HPL/HPR analog output, so a plugged jack normally selects headphones only (the speaker amp is muted). The shell stores separate speaker and headphone levels and exposes the active channel's level in the notification shade, vertical volume panel and Sound settings, and headphones only appear while a plug is detected. |
| Wi-Fi | MT6631 CONSYS (vendor WMT) | Works (with blobs) | `mtk_btif_drv` → `wmt_drv` → `wlan_drv_gen3`; `fplus-t800-connectivity` loads WLAN after the WMT ROM patch and creates `wlan0`; NetworkManager connects automatically and scans work. The bundled `t1100_bt.ko` is patched so `t1100_bt_close()` no longer calls `mtk_wcn_wmt_func_off`: with Bluetooth off (the default) WMT no longer powers down CONSYS and kills Wi-Fi. Needs `fplus-t800-firmware`. |
| Bluetooth | MT6631 HCI over STP | Works (with blobs) | `fplus-t800-connectivity` loads `t1100_bt` only after `wlan0` exists and starts BlueZ; verified `hci0` and default controller `Powered: yes` / Audio Sink+Source. |
| FM radio | MT6631 classic FM receiver (`/dev/fm`) + CONNSYS I2S/ASRC capture | Works | Out-of-tree GPLv2 vendor FM source built as `fmradio_drv.ko` by `linux-fplus-t800`; `fplus-t800-connectivity` loads it after WMT/CONSYS power-on. Kernel patch 0027 adds the CONNSYS I2S capture DAI, dedicated ASRC and `Capture_FM` (`hw:0,6`); `fplus-t800-audio` routes UL3 to CONNSYS I2S. Verified power-up/tune/RSSI/soft-mute/RDS ioctls, raw 48 kHz stereo PCM capture through `hw:0,6` and GStreamer playback through `audiosink` (the shell's Radio & stations FM page has tuning, seek, presets and RDS). Firmware (`mt6631_fm_v1_patch.bin`, `mt6631_fm_v1_coeff.bin`, `fm_cust.cfg`) comes from `fplus-t800-firmware`. |
| NFC | PN553 NCI on `i2c-3` (`0x28`), GPIO VEN 178 / FW 166 / IRQ 8 | Partial (userspace NCI) | Kernel has no PN553 driver: `cheip-shell` speaks NCI 2.0 over `/dev/i2c-3` and `/dev/gpiochip0`, loads the stock NXP clock/TVDD/core/RF configuration blocks in the stock HAL order (including `NXP_ACT_PROP_EXTN`, A0 07 and the stock XTAL clock config `A0 03=0x08`), maps the polling protocols and decodes Type 2/Type 4 NDEF tags (the Type 4 CC parser was corrected to start TLVs at offset 7 and read the full CCLEN, but neither tag family has been confirmed physically yet). A separate **NFC Test** app (`apps/nfctest`, `cheip-nfctest`) takes an exclusive lock, makes `cheip-shell` release the PN553 GPIOs/I2C, and shows live scanning status, tag UID/technology/NDEF and a log for hands-on antenna/tag testing. The worker delivers UI status and tag events through `invoke_from_event_loop` (the UI handle is thread-local), so Settings > NFC leaves “Starting NFC…” and shows the hold-tag prompt / tag card. `99-fplus-t800-nfc.rules` grants group `video`. Verified on hardware: CORE_RESET/CORE_INIT, all stock CORE_SET_CONFIG blocks, RF_DISCOVER_MAP/RF_DISCOVER status `00`; the earlier PLL setting (`A0 03=0x11`) only emitted the ignored `61 21 00` error every ~2 s. Physical tag/NDEF reading is still unconfirmed: a real ISO 14443-3A monitor-stand tag and a bank card at the front glass and both rear plastic inserts produced no `RF_DISCOVER_NTF`. Enabling the MT6358 XO_NFC buffer manually (`DCXO_CW00` bit 8) with PLL 26 MHz/`A0 04=6` did not help; PN553 antenna self-test returns plausible AGC/TxLDO values, so the remaining issue is likely antenna placement/coupling or board RF configuration. |
| Battery / charger | MT6358 gauge + MT6370 charger | Works | Gauge + fast-charge patches; `mt6370-battery` reports capacity/status, `mt6370-charger` online/charging (verified on device). |
| Flashlight | MT6370 FLED (2 channels, joint torch/strobe) | Works | `CONFIG_LEDS_CLASS_FLASH=y` + `CONFIG_LEDS_MT6370_FLASH=y`; DTS `flashlight/led@0` (`led-sources = <0 1>`, 300 mA torch / 1.2 A strobe / 2.4 s timeout); `/sys/class/leds/white:flash`, writable by `cheip` (verified max brightness 23 and off). |
| Sensors | STK3338 ALS, ICM42607 accel/gyro, MMC5603 compass on i2c-gpio | Works (with blobs for ALS) | IIO drivers; auto-rotate reads the mount matrix from the device-tree `invensense,mount-matrix` property too (fixes the 180° landscape flip) then `in_accel_*`. |
| Thermal | MT8183-compatible auxadc thermal, 6 zones | Works (cold boot + resume) | Patch 0008 registers all six zones (`cpu`, `soc`, `gpu`, `md1`, `cpu-little`, `cpu-big`); patch 0026 re-initializes the AUXADC/thermal blocks on resume because deep suspend resets them (otherwise `temp` is `ENODATA`). Verified on device at cold boot and after `mem` suspend. |
| microSD | MSDC1 `/dev/mmcblk1p1` (ext4/vfat/exfat) | Works (ro fallback) | `fplus-t800-sdcard` OpenRC service + udev rule mounts at `/media/sdcard`; Settings > Storage and Files show the card. The tested card hit UHS write I/O errors on mainline `mtk-sd`, so the service falls back to `ro,noload`. |
| USB | MTU3 gadget (NCM/ACM) via `cheip-usb` | Works (verified) | Peripheral-only DT + `phy-mtk-tphy` `mediatek,force-device-mode` (patch 0018); `cheip-usb` brings up serial + NCM at 172.16.42.1, host DHCP 172.16.42.x, SSH user `cheip`. Deep suspend keeps the gadget bound through suspend (patch 0022); `fplus-t800-suspend` detaches the configfs gadget, triggers the kernel `mtu3_reinit` helper (patch 0023) to re-initialize PHY/controller/CSR state, and re-attaches the gadget to the same UDC on resume. Host OTG is not enabled in this image. |
| Storage | Internal eMMC `userdata` (`p50`); microSD MSDC1 | Works | Rootfs is ext4 on internal `userdata`; `boot_a` (`p29`) holds `boot.img`. Stock GPT is unchanged. microSD works as removable storage. |
| Suspend | deep `mem` / s2idle | Works | `t800-deep-suspend.ko` (SPM/SSPM/MCDI handshake + PSCI CPU_SUSPEND, loaded at boot via `fplus-t800-deep-suspend-load`) selects deep `mem`; falls back to `s2idle` without it. `fplus-t800-suspend` unbinds BTIF/magnetometer before sleep and restores them, re-initializes `mtu3` via `mtu3_reinit` and re-attaches the USB gadget after wake; `cheip-sleep` handles RTC alarms, screen-off state and auto-sleep guards (`no-sleep`, `sleep-plugged`, `sleep-with-ssh`). Verified 10/15/50 s deep sleeps, repeated cycles, `cheip-sleep`, USB/SSH, modem/LTE, shell, backlight and OVL IRQ state after resume. |
| Headphone jack | MT6358 ACCDET | Works | Out-of-tree `t800-accdet` module (built by `linux-fplus-t800`, loaded by `fplus-t800-audio`) reads `ACCDET_CON14` and exposes `/sys/devices/platform/t800-accdet/jack` (`out`/`headphone`/`headset`) plus input switch events; `fplus-t800-audio` switches the codec route automatically (speaker when out, headphones with the speaker amp muted when plugged). The FM page can enable the speaker while the headset stays connected as the FM antenna (both share the HPL/HPR path, so the speaker plays alongside the headset). |
| Camera | IMX214 (rear) + OV8858 (front) + CSI-RX | Works (both cameras, selectable modes) | Baked camera DTB (`t800-camera.dtsi`, sensors `orientation`/`rotation`, 9th `seninf` reg window), built-in `cam_mclk`/`t800_cam_pwr`/`t800_cam_gpio`, and autoloaded `t800_camrx`, `t800_cam`, `imx214`, `ov8858`, `ccs-pll`, `phy-mtk-mipi-csi-0-5` modules from `linux-fplus-t800`. `t800_cam` exposes two V4L2 nodes sharing CAM_A/TG and now switches the sensor mode/SENINF geometry through `t800_camrx_set_sensor_mode` when `S_FMT` selects a supported size. Rear IMX214: 1920×1080 at ~60 fps from the 3840×2160 analog window (184..4023 × 480..2639) with 2×2 BAYER binning and digital crop offsets 0/0 (full field of view; no TG/sensor crop; timing registers `0x3A03=0x08`, `0x3A04=0x08`, `0x3A05=0x04` from the vendor 2×2 binning table instead of the upstream all-pixel `0x04/0xF8/0x02`, which duplicated the last 192 columns of every second row), 3840×2160 at ~30 fps, 4096×2304 and 4208×3120 (13 MP) at ~25 fps; front OV8858: 1632×1224 at 30 fps and 3264×2448 (8 MP) at 15 fps. Real raw frames verified with `camfps2` for all modes. CMA was raised to 192 MB (`CONFIG_CMA_SIZE_MBYTES=192`) so 4K/13MP buffers and the starvation buffer fit. The Camera app has a mode chip (rear `1080p` → `4K` → `13M`, front `2M` → `8M`, persisted per side) that selects the sensor mode for preview and stills; photos use the full-resolution demosaic, previews use the fast 2x2 half demosaic, and all modes are verified with raw capture. Video from the half-resolution preview branch is encoded by the MT6771 hardware H.264 VENC (`t800_venc.ko` exposes `/dev/Vcodec`, the 0x17020000 register mmap, IRQ SPI 247 and IOMMU DMA buffers; the stock 32-bit `libvcodecdrv.so` HAL runs through the 32-bit bionic helper `/usr/lib/fplus-t800-venc/t800-venc-enc` and the GStreamer bridge in `camera.rs`): rear 4K mode records 1920×1080@30, rear 1080p mode 960×540@60, front 2M 816×612@30 and front 8M 1632×1224@15 in both orientations. Frames above the VENC's H.264 level 4.1 limit (8192 macroblocks, e.g. 13M half preview 2104×1560) fall back to openh264enc. The hardware accepts 1920×1080@60 (verified with the helper), 1080×1920 (1088-padded) and 1632×1224, but rejects 3840×2160; true 4K H.264 is not available on this encoder, and true 1080p60 camera recording still needs a full-resolution preview branch (the current demosaic preview is half-resolution). Rear IMX214 has a DW9714 VCM (`i2c-14`, `0x0c`): tap the preview picture to run region contrast AF — the lens starts at its current position, probes direction, climbs and refines around the best point (no snap to 0 and no idle refocus), with a focus ring at the tap; front OV8858 is fixed-focus. The Camera tuning app (`camcfg`) uses a vertical-only Flickable pinned to the card width (no horizontal drift of rows/background) and exposes colour temperature/tint, saturation, gamma and ISO, stored separately for front/rear in prefs. Known front-sensor limits: the mainline and stock vendor OV8858 driver tables only contain 1632×1224 and 3264×2448 2-lane modes; 1080p60/720p90 need OV8858 BSP mode tables not present in the kernel sources or stock driver. Frames complete on `HW_PASS1_DONE` (the first partial frame after STREAMON or resume is dropped), and cacheable non-coherent V4L2 buffers are cleaned+invalidated on all online CPUs in buf_prepare/buf_finish, so photos and previews no longer show empty black bands or stale rows. Cold boot, preview/still and deep-suspend resume verified; SMI LARB MMU bypass fixes zero frames. |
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

- FM radio boots without manual steps: after a reboot `fplus-t800-connectivity`
  logs `FM radio ready` and `fmradio_drv` is bound; udev gives `/dev/fm`
  group `video`; `fplus-t800-audio` leaves the UL3 CONNSYS I2S mixer route
  on; `arecord -D hw:0,6` captured non-zero 48 kHz stereo PCM (RMS ~2.4k)
  with no manual `amixer`/`insmod`. The FM test tool powered up/tuned at
  104.0 MHz, set volume/RDS/RSSI/soft-mute, and a GStreamer `alsasrc` →
  `autoaudiosink` pipeline left both playback (`pcm0p`) and `Capture_FM`
  (`pcm6c`) `RUNNING`.
- NFC PN553 NCI on `i2c-3`/`gpiochip0`: `CORE_RESET` response `40 00 01 00`,
  `CORE_INIT` status `00`, `RF_DISCOVER_MAP` status `00`,
  `RF_DISCOVER` status `00` verified on hardware; udev gives the shell
  group `video` on all three device nodes. After reboot the final
  `cheip-shell` starts with NFC enabled and no NCI re-init errors.
- Rear focus: DW9714 VCM at `i2c-14 0x0c` acknowledges writes and reads
  back the code; with the torch on the raw Bayer centre sharpness changed
  by ~28% across the sweep (8.74M at position 0 to 6.80M at 960), so the
  lens moves. Front OV8858 at `i2c-15` only acknowledges the sensor
  (`0x36`) and `0x21`; five write formats and the sharpness sweep gave
  <1% variation and the stock DT has no front AF node/pinctrl, confirming
  fixed focus.
- Camera throughput and frame correctness on the T800 (all 8 CPUs online):
  the V4L2 queue uses cacheable non-coherent buffers
  (`q->non_coherent_mem = 1`, `q->allow_cache_hints = 1`). Because cache
  maintenance is not broadcast on this SoC (and `DC IVAC` on a dirty line
  writes it back), the driver cleans+invalidates each buffer on every
  online CPU in buf_prepare() and invalidates it again in buf_finish(); frames complete
  on `HW_PASS1_DONE`, and the first partial frame after STREAMON/resume is
  dropped. The shell frame copy is then a cached `memcpy` (~3–5 ms for
  1920×1080 instead of 11–34 ms from uncached CMA), followed by one
  4-thread pass producing the half-resolution LUT-graded RGB frame already
  rotated with no separate turn. `previewfps` on 1080p measured 142–157
  frames in 3.05 s (46.5–51.5 fps); a test build that skipped other-CPU
  cache maintenance gave the same 46.5 fps, so it adds no measurable cost.
  GStreamer captures (`gst_all.py`, `gst_modes.py`) returned full frames in
  every run, cross-CPU threaded reads had no zero tails, `stillonly`
  produced a full 1920×1080 still, and raw capture verified 1080p/4K/13MP
  rear and 2MP/8MP front frames with the 1080p right-strip duplicate check
  at 0/38016. Earlier `camtest` measured 540×960 H.264 video with and
  without AAC at 248–329 preview frames / ~5 s with no dropped encoder
  frames, and full 4208×3120 preview at ~10 fps (42 frames in 4.3 s).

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
- Kernel 7.3.6 + all 28 device patches builds with `Image` + modules + DTB;
  the DTS is compiled and wrapped as a MediaTek DTBO image for LK.
- `device-fplus-t800` package is checked by `tools/device_check.py` and
  built by pmbootstrap.
- Boot image geometry matches the stock T800 `boot.img` (header v2,
  page 2048, base 0x40078000, page offsets, DTBO-wrapped FDT).

## Known limitations

- Volume goes through the ALSA `Cheip Master` softvol (default PCM, -100..0 dB)
  with the MT6358 `Headphone` stage held at +8 dB (18/18) to preserve the
  original maximum loudness and `Lineout` at 0 dB (10/18); a 4-pole headset
  microphone is not routed, the built-in analog microphone on AIN0 stays the
  capture source. The speaker amp and the
  headphone jack share the HPL/HPR analog output, so FM's speaker mode
  plays through the speaker with the headset still connected as antenna.
- Camera: IMX214 modes 1080p60 / 3840×2160 / 4096×2304 / 4208×3120 and
  OV8858 1632×1224 / 3264×2448 are selectable and verified. OV8858
  1080p60/720p90 are not available: neither the mainline nor stock OV8858
  driver contains those 2-lane mode tables (only 2x2-binned 1632×1224 and
  full 3264×2448). Video from the half-resolution preview branch uses the MT6771
  hardware H.264 VENC (1080p in 4K mode, 540p60 in 1080p mode, front
  2M/8M modes fit too). The VENC handles up to H.264 level 4.1 (8192
  macroblocks: 1920×1088 / 1088×1920 / 1632×1224, and 1920×1080@60 was
  verified with the helper); 3840×2160 (4K) exceeds the encoder's limit,
  and the 13M half preview (2104×1560) falls back to openh264enc. True
  1080p60 camera recording would need a full-resolution demosaic branch;
  the encoder itself accepts 1080p60.
- Without the optional firmware package, touch and wireless do not work
  (the kernel and image still boot).
- Hardware video decode remains an open item (see
  `docs/t800-mms-plan.md` in `t800-linux`). Deep suspend resumes with the USB gadget detached and
  re-attached around a kernel `mtu3_reinit`; the host-side link is
  briefly dropped during that resume. Rapidly repeated suspend cycles can
  leave the vendor WMT/Wi-Fi stack without an association until a reboot;
  single resume cycles and the USB/modem path are stable.
