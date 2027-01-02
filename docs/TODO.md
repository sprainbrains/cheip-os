# Cheip OS: what's next

Order = priority. Updated with every release (last: 0.6.35).

## 1. Every device
- [ ] The shared system built for 64-bit phones too (aarch64), next to armv7
- [ ] Nothing Lumia-only in `system/`: those steps run only on the Lumia or move to its folder
- [ ] One image and one update channel per device (release matrix over `devices/`, docs/OTA.md)
- [ ] The installer reads each device's `install.json`
- [ ] Hardware Home, Back and Menu keys; a camera app on phones with libcamera
- [ ] Translations: a way to add a language without touching the code

## 2. Lumia 735 hardware
- [x] Modem: the Windows modem image decrypted on the phone itself (TrustZone SSD command 8, one segment at a time as Windows does, `kernel/ssd/ssdtool.py modem`) and booted: ModemManager sees the Nokia 735 modem and its IMEI (09/12)
- [ ] Modem: SIM on the 735 ("SIM busy"); calls, SMS and GPS tested
- [x] Modem: SIM, LTE and mobile data (`cheip-sim-start`, Lumia 830)
- [x] Modem: the firmware decrypted by itself at the first starts (`cheip-modem-firmware`, tested on a Lumia 830)
- [ ] GPU IOMMU: let the Adreno use ordinary RAM instead of a fixed carveout (needs the secure page table setup through the Lumia's TrustZone)
- [ ] Display driver: MDP5 + DSI with the 735 panel, so the screen really turns off (the main battery drain at night) and brightness is real
- [ ] Deep sleep: cpuidle with power collapse, then suspend with wake on power key, calls and alarms. Goal: less drain than Windows 10 Mobile
- [ ] Camera: CAMSS for msm8226 and the two sensors
- [ ] NFC: PN547 on I2C5 (data in CONTRIBUTING.md)
- [x] Sound: speaker, earpiece, headphones, a volume that really moves the codec (0.6.31)
- [x] GPU memory: buffers that do not fit in the carveout come from CMA (0.6.31)
- [x] Wi-Fi power save with the screen off

## 3. Apps
- [ ] Browser: smooth scrolling on the GPU on every page, a new tabs menu
- [ ] Android: one app at a time runs smoothly on 737 MB (GPU drawing, RAM given back when no Android app is open: 0.6.31; nothing started at boot unless Ready at start is on: 0.6.34). Next: a faster cold start
- [ ] Linux apps: every app in the Store opens and takes touch
- [ ] New system apps: Maps, a native YouTube app
- [ ] Mail: Outlook and Hotmail (Microsoft sign-in), new mail notifications
- [x] Mail: Gmail, iCloud, Yahoo, Libero, any IMAP mailbox (0.6.34)
- [x] YouTube in the browser: light home and search, videos in under a second (0.6.34)
- [ ] Telegram client (TDLib, own api_id), Signal (linked device), WhatsApp and Reddit over their web versions

## 4. The system
- [ ] Motion: Material 3 Expressive everywhere (0.6.31: app close, icon press, sheets)
- [x] Landscape: sheets scroll, home gesture, every app laid out sideways and on tablets
- [x] System sounds: soft lock ticks, charger in and out, low battery, ringtones, notifications, alarms with their own volume
- [x] Swap: compressed in RAM up to 1 GB, no file on the microSD

## 5. Devices
The live list is on the site and in [devices/](../devices/). Requests and votes: the issues with the `device` label.

## 6. Site and shop
- [ ] Real photos of the Cheip 735 (Founder and VIP) for the shop

## 7. Fplus T800 camera
- [x] Hardware H.264 video encoding: MT6771 VENC (`t800_venc.ko` +
  `/dev/Vcodec` + stock 32-bit `libvcodecdrv.so` through the bionic helper
  `t800-venc-enc`) encodes the half-resolution preview branch (1080p30 from
  4K mode, 540p60 from 1080p mode, front 2M/8M; openh264enc fallback above
  H.264 level 4.1). The VENC itself accepts 1920x1080@60, 1080x1920 (1088-padded)
  and 1632x1224 but not 3840x2160; true 4K/1080p60 camera recording still needs
  a full-resolution demosaic preview branch.
- [ ] Camera limitations to keep in mind: IMX214 stills/preview work up to
  4208×3120 with 1080p at 3840×2160 analog window + 2×2 BAYER binning (no
  digital/TG crop); OV8858 front only has 1632×1224 and 3264×2448 2-lane
  modes because the 1080p60/720p90 BSP tables are absent from mainline and
  stock kernel sources.
