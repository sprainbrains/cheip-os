//! PN553 NFC controller on the Fplus T800 (i2c-3 address 0x28, GPIO VEN 178,
//! FW_DNLD 166, IRQ 8). The kernel has no PN553 driver: this module speaks
//! NCI 2.0 directly over /dev/i2c-3 and /dev/gpiochip0, discovers NFC-A tags
//! in polling mode and decodes their Type 2 (T2T) or ISO-DEP (T4T) NDEF.

#[cfg(feature = "native")]
use crate::i18n::tr;

#[cfg(not(feature = "native"))]
pub fn available() -> bool {
    false
}

#[cfg(feature = "native")]
pub fn available() -> bool {
    let i2c = std::fs::OpenOptions::new().read(true).write(true).open("/dev/i2c-3").is_ok();
    let gpio = std::fs::OpenOptions::new().read(true).write(true).open("/dev/gpiochip0").is_ok();
    i2c && gpio
}

#[cfg(not(feature = "native"))]
pub struct Nci;

#[cfg(not(feature = "native"))]
impl Nci {
    pub fn open() -> Result<Self, String> {
        Err("NFC is not available in the web demo".into())
    }
    pub fn power_off(&mut self) {}
    pub fn poll_tag(&mut self, _timeout_ms: u64) -> Result<Option<TagInfo>, String> {
        Ok(None)
    }
}

/// The lock held by the separate NFC test app while it owns the controller.
/// It lives in the user's runtime directory, so the shell and the app agree
/// without a daemon or a root helper.
#[cfg(feature = "native")]
pub fn test_lock_path() -> std::path::PathBuf {
    std::path::Path::new(&std::env::var("XDG_RUNTIME_DIR").unwrap_or_else(|_| "/tmp".into())).join("cheip-nfc-test.lock")
}

/// Take the NFC test lock (kept open for the lifetime of the test app).
#[cfg(feature = "native")]
pub fn acquire_test_lock() -> Result<std::fs::File, String> {
    use std::os::fd::AsRawFd;
    let path = test_lock_path();
    let f = std::fs::OpenOptions::new().read(true).write(true).create(true).open(&path).map_err(|e| format!("{}: {e}", path.display()))?;
    let r = unsafe { libc::flock(f.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) };
    if r != 0 {
        return Err("another NFC test app is already running".into());
    }
    Ok(f)
}

/// True while an NFC test app holds its lock: the shell releases the GPIOs
/// and I2C bus, and takes the controller back when the app exits or crashes.
#[cfg(feature = "native")]
pub fn test_app_active() -> bool {
    use std::os::fd::AsRawFd;
    let path = test_lock_path();
    let Ok(f) = std::fs::OpenOptions::new().read(true).write(true).create(true).open(&path) else { return false };
    let r = unsafe { libc::flock(f.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) };
    if r == 0 {
        let _ = unsafe { libc::flock(f.as_raw_fd(), libc::LOCK_UN) };
        false
    } else {
        true
    }
}

#[cfg(not(feature = "native"))]
pub fn acquire_test_lock() -> Result<std::fs::File, String> {
    Err("NFC is not available in the web demo".into())
}

#[cfg(not(feature = "native"))]
pub fn test_app_active() -> bool {
    false
}

#[derive(Clone, Debug)]
pub struct TagInfo {
    /// Short line for the notification card, e.g. "NDEF text · 04:A1:..."
    pub summary: String,
    /// Decoded NDEF payload or a description when there is none.
    pub text: String,
    pub uid: String,
    pub tech: String,
    pub title: String,
}

#[cfg(feature = "native")]
pub struct Nci {
    i2c: std::fs::File,
    ven: std::fs::File,
    fw: std::fs::File,
    irq: std::fs::File,
    powered: bool,
    /// Notifications that arrived while waiting for a command response.
    pending: std::collections::VecDeque<Vec<u8>>,
}

#[cfg(feature = "native")]
mod hw {
    use std::os::fd::AsRawFd;

    pub const I2C_RDWR: libc::c_ulong = 0x0707;
    pub const GPIO_GET_LINEHANDLE_IOCTL: libc::c_ulong = 0xC16C_B403;
    pub const GPIOHANDLE_GET_LINE_VALUES_IOCTL: libc::c_ulong = 0xC040_B408;
    pub const GPIOHANDLE_SET_LINE_VALUES_IOCTL: libc::c_ulong = 0xC040_B409;
    pub const GPIOHANDLE_REQUEST_INPUT: u32 = 1 << 0;
    pub const GPIOHANDLE_REQUEST_OUTPUT: u32 = 1 << 1;

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct I2cMsg {
        pub addr: u16,
        pub flags: u16,
        pub len: u16,
        pub buf: *mut u8,
    }

    #[repr(C)]
    pub struct I2cRdwrData {
        pub msgs: *mut I2cMsg,
        pub nmsgs: u32,
    }

    #[repr(C)]
    pub struct GpioHandleRequest {
        pub lineoffsets: [u32; 64],
        pub flags: u32,
        pub default_values: [u8; 64],
        pub consumer_label: [u8; 32],
        pub lines: u32,
        pub fd: i32,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct GpioHandleData {
        pub values: [u8; 64],
    }

    pub fn gpio_line(chip: &std::fs::File, line: u32, flags: u32, default: u8, label: &str) -> std::io::Result<std::fs::File> {
        use std::os::fd::FromRawFd;
        let mut req = GpioHandleRequest {
            lineoffsets: [0; 64],
            flags,
            default_values: [0; 64],
            consumer_label: [0; 32],
            lines: 1,
            fd: -1,
        };
        req.lineoffsets[0] = line;
        req.default_values[0] = default;
        for (i, b) in label.bytes().take(31).enumerate() {
            req.consumer_label[i] = b;
        }
        let r = unsafe { libc::ioctl(chip.as_raw_fd(), GPIO_GET_LINEHANDLE_IOCTL as _, &mut req) };
        if r < 0 {
            return Err(std::io::Error::last_os_error());
        }
        if req.fd < 0 {
            return Err(std::io::Error::other("gpio handle request returned no fd"));
        }
        Ok(unsafe { std::fs::File::from_raw_fd(req.fd) })
    }

    pub fn gpio_get(f: &std::fs::File, line: u32) -> std::io::Result<u8> {
        let _ = line;
        let mut data = GpioHandleData { values: [0; 64] };
        let r = unsafe { libc::ioctl(f.as_raw_fd(), GPIOHANDLE_GET_LINE_VALUES_IOCTL as _, &mut data) };
        if r < 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(data.values[0])
    }

    pub fn gpio_set(f: &std::fs::File, value: u8) -> std::io::Result<()> {
        let mut data = GpioHandleData { values: [0; 64] };
        data.values[0] = value;
        let r = unsafe { libc::ioctl(f.as_raw_fd(), GPIOHANDLE_SET_LINE_VALUES_IOCTL as _, &data) };
        if r < 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(())
    }
}

#[cfg(feature = "native")]
impl Nci {
    /// NXP_EXT_TVDD_CFG_2 from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_EXT_TVDD_CFG_2: &[u8] = &[
        0x20, 0x02, 0x0f, 0x01, 0xa0, 0x0e, 0x0b, 0x11, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x40, 0x00,
        0xd0, 0x0c,
    ];
    /// NXP_CORE_CONF from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_CORE_CONF: &[u8] = &[
        0x20, 0x02, 0x31, 0x0f, 0x85, 0x01, 0x01, 0x28, 0x01, 0x00, 0x21, 0x01, 0x00, 0x30, 0x01, 0x08,
        0x31, 0x01, 0x03, 0x32, 0x01, 0x60, 0x38, 0x01, 0x01, 0x33, 0x04, 0x01, 0x02, 0x03, 0x04, 0x54,
        0x01, 0x06, 0x50, 0x01, 0x02, 0x5b, 0x01, 0x00, 0x80, 0x01, 0x01, 0x81, 0x01, 0x01, 0x82, 0x01,
        0x0e, 0x18, 0x01, 0x01,
    ];
    /// NXP_CORE_CONF_EXTN from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_CORE_CONF_EXTN: &[u8] = &[
        0x20, 0x02, 0x09, 0x02, 0xa0, 0x5e, 0x01, 0x01, 0xa0, 0x40, 0x01, 0x00,
    ];
    /// NXP_NFC_PROFILE_EXTN from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_NFC_PROFILE_EXTN: &[u8] = &[
        0x20, 0x02, 0x05, 0x01, 0xa0, 0x44, 0x01, 0x00,
    ];
    /// NXP_ACT_PROP_EXTN from libnfc-nxp.conf: enables the NXP extensions.
    const CMD_NXP_ACT_PROP_EXTN: &[u8] = &[0x2f, 0x02, 0x00];
    /// NXP proprietary core parameter A0 07 = 03, sent by the stock HAL
    /// right after activation.
    const CFG_NXP_A007: &[u8] = &[0x20, 0x02, 0x05, 0x01, 0xa0, 0x07, 0x01, 0x03];
    /// Clock configuration from the stock T800 libnfc-nxp.conf:
    /// NXP_SYS_CLK_SRC_SEL=1 (XTAL). `check_config_parameter()` maps that
    /// to A0 03 = 0x08, and phNxpNciHal_check_clock_config sends only this
    /// short CORE_SET_CONFIG. The PLL setting (A0 03 = 0x11) made the NFCC
    /// emit the ignored 61 21 00 error notification every ~2 s and did not
    /// detect tags; the stock XTAL setting is silent until a target appears.
    const CFG_NXP_CLOCK_XTAL: &[u8] = &[
        0x20, 0x02, 0x05, 0x01, 0xa0, 0x03, 0x01, 0x08,
    ];
    /// RF_SET_LISTEN_MODE_ROUTING used by the stock HAL after the RF config.
    const CMD_NXP_ROUTING: &[u8] = &[
        0x21, 0x01, 0x07, 0x00, 0x01, 0x01, 0x03, 0x00, 0x01, 0x05,
    ];
    /// NXP_RF_CONF_BLK_1 from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_RF_CONF_BLK_1: &[u8] = &[
        0x20, 0x02, 0x4c, 0x09, 0xa0, 0x0d, 0x03, 0x78, 0x0d, 0x02, 0xa0, 0x0d, 0x03, 0x78, 0x14, 0x02,
        0xa0, 0x0d, 0x06, 0x4c, 0x44, 0x65, 0x09, 0x00, 0x00, 0xa0, 0x0d, 0x06, 0x4c, 0x2d, 0x05, 0x35,
        0x1e, 0x01, 0xa0, 0x0d, 0x06, 0x82, 0x4a, 0x55, 0x07, 0x00, 0x07, 0xa0, 0x0d, 0x06, 0x44, 0x44,
        0x03, 0x04, 0xc4, 0x00, 0xa0, 0x0d, 0x06, 0x46, 0x30, 0x50, 0x00, 0x18, 0x00, 0xa0, 0x0d, 0x06,
        0x48, 0x30, 0x50, 0x00, 0x18, 0x00, 0xa0, 0x0d, 0x06, 0x4a, 0x30, 0x50, 0x00, 0x08, 0x00,
    ];
    /// NXP_RF_CONF_BLK_2 from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_RF_CONF_BLK_2: &[u8] = &[
        0x20, 0x02, 0x1e, 0x03, 0xa0, 0x38, 0x04, 0x24, 0x10, 0x0b, 0x00, 0xa0, 0xaa, 0x04, 0x38, 0x04,
        0x98, 0x08, 0xa0, 0xaf, 0x0c, 0x83, 0xd5, 0x78, 0x80, 0x00, 0x83, 0xd5, 0x78, 0x80, 0x00, 0x77,
        0x08,
    ];
    /// NXP_RF_CONF_BLK_3 from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_RF_CONF_BLK_3: &[u8] = &[
        0x20, 0x02, 0x5b, 0x01, 0xa0, 0x0b, 0x57, 0xf1, 0x91, 0x90, 0x50, 0x0f, 0x4e, 0x00, 0x4b, 0x15,
        0xb7, 0xaa, 0x4b, 0x1f, 0xa7, 0x99, 0x61, 0x9f, 0x97, 0x99, 0x6c, 0x9f, 0x97, 0x99, 0x6f, 0x9f,
        0x97, 0x99, 0x7a, 0x9f, 0x97, 0x00, 0x7c, 0x9f, 0x07, 0x00, 0x87, 0x1f, 0x07, 0x00, 0x8c, 0x9f,
        0x07, 0x00, 0x94, 0x9f, 0x07, 0x00, 0x97, 0x9f, 0x07, 0x00, 0xa2, 0x9f, 0x04, 0x00, 0xa4, 0x9f,
        0x04, 0x00, 0xaf, 0x9f, 0x04, 0x00, 0xb1, 0x9f, 0x04, 0x00, 0xbc, 0x9f, 0x02, 0x00, 0xc5, 0x9f,
        0x00, 0x00, 0xcc, 0x9f, 0x00, 0x00, 0xd7, 0x1f, 0x00, 0x00, 0xe2, 0x1f, 0x00, 0x00,
    ];
    /// NXP_RF_CONF_BLK_4 from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_RF_CONF_BLK_4: &[u8] = &[
        0x20, 0x02, 0x98, 0x01, 0xa0, 0x34, 0x94, 0x23, 0x04, 0x18, 0xcb, 0x00, 0x00, 0x59, 0x01, 0x00,
        0xd9, 0x01, 0x00, 0x44, 0x02, 0x00, 0xa5, 0x02, 0x00, 0x78, 0x03, 0x00, 0x45, 0x04, 0x00, 0x20,
        0x05, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06,
        0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00,
        0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77,
        0x06, 0x00, 0x18, 0xcb, 0x00, 0x00, 0x59, 0x01, 0x00, 0xd9, 0x01, 0x00, 0x44, 0x02, 0x00, 0xa5,
        0x02, 0x00, 0x78, 0x03, 0x00, 0x45, 0x04, 0x00, 0x20, 0x05, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06,
        0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00,
        0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77,
        0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00, 0x77, 0x06, 0x00,
    ];
    /// NXP_RF_CONF_BLK_5 from the stock libnfc-nxp.conf (NCI 2.0 CORE_SET_CONFIG).
    const CFG_NXP_RF_CONF_BLK_5: &[u8] = &[
        0x20, 0x02, 0xa4, 0x01, 0xa0, 0xa9, 0xa0, 0x00, 0xc1, 0x00, 0x0a, 0x01, 0x80, 0x41, 0x0a, 0x02,
        0x81, 0x83, 0x0a, 0x03, 0xc0, 0x42, 0x06, 0x04, 0x80, 0x46, 0x06, 0x05, 0xc3, 0x01, 0x03, 0x06,
        0xc2, 0x05, 0x03, 0x07, 0xc2, 0x4a, 0x03, 0x08, 0x41, 0x00, 0x0a, 0x08, 0xc0, 0xd4, 0x06, 0x08,
        0xc3, 0x8b, 0x03, 0x09, 0x01, 0x82, 0x0a, 0x09, 0xc3, 0x92, 0x03, 0x0a, 0x40, 0x02, 0x06, 0x0a,
        0xc4, 0xcc, 0x03, 0x0b, 0x00, 0x06, 0x06, 0x0b, 0x40, 0xd4, 0x03, 0x0c, 0x44, 0x00, 0x03, 0x0d,
        0x42, 0x04, 0x03, 0x0e, 0x42, 0x48, 0x03, 0x0f, 0x43, 0x50, 0x03, 0x10, 0x43, 0x91, 0x03, 0x11,
        0x44, 0x95, 0x03, 0x12, 0x46, 0x8e, 0x01, 0x13, 0x47, 0xc4, 0x01, 0x14, 0x48, 0xca, 0x01, 0x15,
        0x49, 0xd0, 0x01, 0x16, 0x4b, 0xd4, 0x01, 0x17, 0x4d, 0xd6, 0x01, 0x18, 0x49, 0x72, 0x03, 0x19,
        0x4e, 0x68, 0x01, 0x1a, 0x52, 0x70, 0x01, 0x1b, 0x53, 0x74, 0x01, 0x1c, 0x54, 0xb4, 0x01, 0x1d,
        0x52, 0xea, 0x01, 0x1e, 0x53, 0xf0, 0x01, 0x1f, 0x53, 0xf0, 0x00, 0x1f, 0x53, 0xf0, 0x00, 0x1f,
        0x53, 0xf0, 0x00, 0x1f, 0x53, 0xf0, 0x00,
    ];
    const ADDR: u16 = 0x28;
    const VEN_LINE: u32 = 178;
    const FW_LINE: u32 = 166;
    const IRQ_LINE: u32 = 8;

    pub fn open() -> Result<Self, String> {
        use hw::*;
        let chip = std::fs::OpenOptions::new().read(true).write(true).open("/dev/gpiochip0").map_err(|e| format!("gpiochip0: {e}"))?;
        let ven = gpio_line(&chip, Self::VEN_LINE, GPIOHANDLE_REQUEST_OUTPUT, 0, "cheip-nfc-ven").map_err(|e| format!("VEN gpio: {e}"))?;
        let fw = gpio_line(&chip, Self::FW_LINE, GPIOHANDLE_REQUEST_OUTPUT, 0, "cheip-nfc-fw").map_err(|e| format!("FW gpio: {e}"))?;
        let irq = gpio_line(&chip, Self::IRQ_LINE, GPIOHANDLE_REQUEST_INPUT, 0, "cheip-nfc-irq").map_err(|e| format!("IRQ gpio: {e}"))?;
        let i2c = std::fs::OpenOptions::new().read(true).write(true).open("/dev/i2c-3").map_err(|e| format!("i2c-3: {e}"))?;
        let mut dev = Self { i2c, ven, fw, irq, powered: false, pending: std::collections::VecDeque::new() };
        if let Err(e) = dev.init() {
            dev.power_off();
            return Err(e);
        }
        Ok(dev)
    }

    fn set_power(&mut self, on: bool) {
        let _ = hw::gpio_set(&self.fw, 0);
        let _ = hw::gpio_set(&self.ven, if on { 1 } else { 0 });
        self.powered = on;
    }

    pub fn power_off(&mut self) {
        if self.powered {
            self.set_power(false);
        }
    }

    fn write_raw(&mut self, buf: &[u8]) -> Result<(), String> {
        let mut msg = hw::I2cMsg { addr: Self::ADDR, flags: 0, len: buf.len() as u16, buf: buf.as_ptr() as *mut u8 };
        let mut data = hw::I2cRdwrData { msgs: &mut msg, nmsgs: 1 };
        let r = unsafe { libc::ioctl(std::os::fd::AsRawFd::as_raw_fd(&self.i2c), hw::I2C_RDWR as _, &mut data) };
        if r != 1 {
            return Err(format!("i2c write failed ({r})"));
        }
        Ok(())
    }

    fn read_exact_i2c(&mut self, buf: &mut [u8]) -> Result<(), String> {
        let mut msg = hw::I2cMsg { addr: Self::ADDR, flags: 1, len: buf.len() as u16, buf: buf.as_mut_ptr() };
        let mut data = hw::I2cRdwrData { msgs: &mut msg, nmsgs: 1 };
        let r = unsafe { libc::ioctl(std::os::fd::AsRawFd::as_raw_fd(&self.i2c), hw::I2C_RDWR as _, &mut data) };
        if r != 1 {
            return Err(format!("i2c read failed ({r})"));
        }
        Ok(())
    }

    fn read_packet(&mut self) -> Result<Vec<u8>, String> {
        let mut hdr = [0u8; 3];
        self.read_exact_i2c(&mut hdr)?;
        let plen = hdr[2] as usize;
        let mut pkt = Vec::with_capacity(3 + plen);
        pkt.extend_from_slice(&hdr);
        if plen > 0 {
            let mut body = vec![0u8; plen];
            self.read_exact_i2c(&mut body)?;
            pkt.extend_from_slice(&body);
        }
        Ok(pkt)
    }

    fn irq_high(&self) -> bool {
        hw::gpio_get(&self.irq, Self::IRQ_LINE).unwrap_or(0) != 0
    }

    /// Wait for one NCI packet from the IRQ, up to `timeout_ms`.
    fn wait_packet_raw(&mut self, timeout_ms: u64) -> Result<Option<Vec<u8>>, String> {
        let start = std::time::Instant::now();
        loop {
            if self.irq_high() {
                match self.read_packet() {
                    Ok(p) => return Ok(Some(p)),
                    Err(e) => {
                        // The IRQ can race with the controller withdrawing it; a
                        // short retry usually gets the next packet cleanly.
                        if start.elapsed().as_millis() as u64 > timeout_ms {
                            return Err(e);
                        }
                    }
                }
            }
            if start.elapsed().as_millis() as u64 >= timeout_ms {
                return Ok(None);
            }
            std::thread::sleep(std::time::Duration::from_millis(2));
        }
    }

    /// Wait for one NCI packet, taking notifications buffered while a command
    /// response was awaited first (so a tag notification that raced ahead of
    /// RF_DISCOVER_RSP is not lost).
    fn wait_packet(&mut self, timeout_ms: u64) -> Result<Option<Vec<u8>>, String> {
        if let Some(p) = self.pending.pop_front() {
            return Ok(Some(p));
        }
        self.wait_packet_raw(timeout_ms)
    }

    fn send_cmd(&mut self, gid: u8, oid: u8, payload: &[u8]) -> Result<(), String> {
        let mut pkt = Vec::with_capacity(3 + payload.len());
        pkt.push(0x20 | (gid & 0x0f));
        pkt.push(oid & 0x3f);
        pkt.push(payload.len() as u8);
        pkt.extend_from_slice(payload);
        self.write_raw(&pkt)
    }

    fn wait_rsp(&mut self, gid: u8, oid: u8, timeout_ms: u64) -> Result<u8, String> {
        let start = std::time::Instant::now();
        loop {
            let elapsed = start.elapsed().as_millis() as u64;
            if elapsed >= timeout_ms {
                return Err(format!("NCI response {:02x}{:02x} timeout", gid, oid));
            }
            let Some(p) = self.wait_packet_raw((timeout_ms - elapsed).min(100))? else { continue };
            if p.len() < 3 {
                continue;
            }
            let mt = p[0] >> 5;
            let g = p[0] & 0x0f;
            if mt == 2 && g == gid && p[1] == oid {
                return Ok(*p.get(3).unwrap_or(&0xff));
            }
            // Notifications can arrive asynchronously, even between a command
            // and its response (e.g. a tag found right after RF_DISCOVER_CMD):
            // keep them for poll_tag/wait_activated instead of dropping them.
            self.pending.push_back(p);
        }
    }

    fn send_pkt(&mut self, name: &str, gid: u8, oid: u8, pkt: &[u8]) -> Result<(), String> {
        self.write_raw(pkt)?;
        let st = self.wait_rsp(gid, oid, 800)?;
        if st != 0 {
            return Err(format!("{name} failed: {st:02x}"));
        }
        Ok(())
    }

    fn send_cfg(&mut self, name: &str, pkt: &[u8]) -> Result<(), String> {
        // The stock configuration blocks are complete NCI CORE_SET_CONFIG_CMD
        // packets (header, parameter count and TLVs included): send verbatim.
        self.send_pkt(name, 0, 2, pkt)
    }

    fn init(&mut self) -> Result<(), String> {
        self.set_power(false);
        std::thread::sleep(std::time::Duration::from_millis(25));
        let _ = hw::gpio_set(&self.fw, 0);
        let _ = hw::gpio_set(&self.ven, 1);
        self.powered = true;
        std::thread::sleep(std::time::Duration::from_millis(70));
        // drain anything the chip sent during power-up
        for _ in 0..4 {
            if !self.irq_high() {
                break;
            }
            let _ = self.read_packet();
        }
        // CORE_RESET_CMD without resetting the configuration, like the
        // stock NXP HAL (MinOpen sends 20 00 01 00).
        self.send_cmd(0, 0, &[0x00])?;
        let start = std::time::Instant::now();
        let mut got_rsp = false;
        let mut got_ntf = false;
        while start.elapsed().as_millis() < 2000 && !(got_rsp && got_ntf) {
            let Some(p) = self.wait_packet(150)? else { continue };
            if p.len() < 3 {
                continue;
            }
            let mt = p[0] >> 5;
            let g = p[0] & 0x0f;
            let o = p[1];
            if mt == 2 && g == 0 && o == 0 {
                let st = *p.get(3).unwrap_or(&1);
                if st != 0 {
                    return Err(format!("CORE_RESET failed: {st:02x}"));
                }
                got_rsp = true;
            } else if mt == 3 && g == 0 && o == 0 {
                got_ntf = true;
            }
        }
        if !got_rsp {
            return Err("no CORE_RESET response".into());
        }
        // CORE_INIT_CMD: NCI 2.0 carries two zero feature bytes.
        self.send_cmd(0, 1, &[0x00, 0x00])?;
        let st = self.wait_rsp(0, 1, 1200)?;
        if st != 0 {
            return Err(format!("CORE_INIT failed: {st:02x}"));
        }
        // Clock: the stock T800 config selects XTAL (A0 03 = 0x08). The
        // PLL value (0x11) made the chip emit ignored 61 21 00 errors.
        self.send_cfg("CLOCK", Self::CFG_NXP_CLOCK_XTAL)?;
        // NXP proprietary activation, then the RF/PMU configuration from the
        // stock libnfc-nxp.conf in the same order as the stock HAL.
        self.send_pkt("ACT_PROP", 0x0f, 0x02, Self::CMD_NXP_ACT_PROP_EXTN)?;
        self.send_cfg("A007", Self::CFG_NXP_A007)?;
        self.send_cfg("NFC_PROFILE", Self::CFG_NXP_NFC_PROFILE_EXTN)?;
        self.send_cfg("TVDD", Self::CFG_NXP_EXT_TVDD_CFG_2)?;
        self.send_cfg("CORE", Self::CFG_NXP_CORE_CONF)?;
        self.send_cfg("RF1", Self::CFG_NXP_RF_CONF_BLK_1)?;
        self.send_cfg("RF2", Self::CFG_NXP_RF_CONF_BLK_2)?;
        self.send_cfg("RF3", Self::CFG_NXP_RF_CONF_BLK_3)?;
        self.send_cfg("RF4", Self::CFG_NXP_RF_CONF_BLK_4)?;
        self.send_cfg("RF5", Self::CFG_NXP_RF_CONF_BLK_5)?;
        self.send_cfg("CORE_EXTN", Self::CFG_NXP_CORE_CONF_EXTN)?;
        let _ = self.send_pkt("ROUTING", 1, 1, Self::CMD_NXP_ROUTING);
        // RF_DISCOVER_MAP_CMD: map the polling protocols to their interfaces
        // (mode 0x01 = poll; T1T/T2T/T3T/T5T -> frame, ISO-DEP -> ISO-DEP).
        let map = [0x05u8, 0x01, 0x01, 0x01, 0x02, 0x01, 0x01, 0x03, 0x01, 0x01, 0x04, 0x01, 0x02, 0x06, 0x01, 0x01];
        self.send_cmd(1, 0, &map)?;
        let map_st = self.wait_rsp(1, 0, 800)?;
        if map_st != 0 {
            return Err(format!("RF_DISCOVER_MAP failed: {map_st:02x}"));
        }
        self.start_discovery()?;
        Ok(())
    }

    fn start_discovery(&mut self) -> Result<(), String> {
        // Poll all passive technologies like the stock config's
        // POLLING_TECH_MASK (NFC-A/B/F at 212 and 424 kbps/NFC-V).
        self.send_cmd(1, 3, &[
            0x05, 0x00, 0x01, 0x01, 0x01, 0x02, 0x01, 0x02, 0x02, 0x06, 0x01,
        ])?;
        let st = self.wait_rsp(1, 3, 800)?;
        if st != 0 && st != 0xa0 {
            return Err(format!("RF_DISCOVER failed: {st:02x}"));
        }
        Ok(())
    }

    fn select_target(&mut self, disc_id: u8, protocol: u8) -> Result<(), String> {
        let interface = match protocol {
            0x04 => 0x02,
            0x05 => 0x03,
            _ => 0x01,
        };
        self.send_cmd(1, 4, &[disc_id, protocol, interface])?;
        let st = self.wait_rsp(1, 4, 800)?;
        if st != 0 {
            return Err(format!("RF_DISCOVER_SELECT failed: {st:02x}"));
        }
        Ok(())
    }

    fn wait_activated(&mut self, timeout_ms: u64) -> Result<Option<Vec<u8>>, String> {
        let start = std::time::Instant::now();
        loop {
            let elapsed = start.elapsed().as_millis() as u64;
            if elapsed >= timeout_ms {
                return Ok(None);
            }
            let Some(p) = self.wait_packet((timeout_ms - elapsed).min(100))? else { continue };
            if p.len() < 3 {
                continue;
            }
            let mt = p[0] >> 5;
            let g = p[0] & 0x0f;
            let o = p[1];
            if mt == 3 && g == 1 && o == 5 {
                return Ok(Some(p));
            }
            if mt == 3 && g == 1 && (o == 2 || o == 6) {
                // RF interface error / deactivation while waiting
                return Ok(None);
            }
        }
    }

    fn send_data(&mut self, frame: &[u8]) -> Result<(), String> {
        let mut off = 0usize;
        if frame.is_empty() {
            return self.write_raw(&[0x00, 0x00, 0x00]);
        }
        while off < frame.len() {
            let n = (frame.len() - off).min(240);
            let mut pkt = Vec::with_capacity(3 + n);
            let pbf = if off + n < frame.len() { 0x10 } else { 0x00 };
            pkt.push(pbf);
            pkt.push(0x00);
            pkt.push(n as u8);
            pkt.extend_from_slice(&frame[off..off + n]);
            self.write_raw(&pkt)?;
            off += n;
        }
        Ok(())
    }

    fn recv_data(&mut self, timeout_ms: u64) -> Result<Vec<u8>, String> {
        let start = std::time::Instant::now();
        let mut out = Vec::new();
        loop {
            let elapsed = start.elapsed().as_millis() as u64;
            if elapsed >= timeout_ms {
                return Err("tag did not answer".into());
            }
            let Some(p) = self.wait_packet((timeout_ms - elapsed).min(100))? else { continue };
            if p.len() < 3 {
                continue;
            }
            let mt = p[0] >> 5;
            if mt == 0 {
                let pbf = (p[0] >> 4) & 1;
                let plen = p[2] as usize;
                if p.len() >= 3 + plen {
                    out.extend_from_slice(&p[3..3 + plen]);
                }
                if pbf == 0 {
                    return Ok(out);
                }
            } else if mt == 3 && (p[0] & 0x0f) == 1 && p[1] == 6 {
                return Err("tag was removed".into());
            }
            // ignore responses/notifications interleaved with the data exchange
        }
    }

    fn transceive(&mut self, frame: &[u8], timeout_ms: u64) -> Result<Vec<u8>, String> {
        self.send_data(frame)?;
        self.recv_data(timeout_ms)
    }

    fn deactivate_and_restart(&mut self) {
        let _ = self.send_cmd(1, 6, &[0x00]);
        let start = std::time::Instant::now();
        while start.elapsed().as_millis() < 250 {
            match self.wait_packet(50) {
                Ok(Some(_)) => continue,
                _ => break,
            }
        }
        let _ = self.start_discovery();
    }

    /// Block up to `timeout_ms` for a tag. On success the tag is read,
    /// deactivated and polling is restarted before returning.
    pub fn poll_tag(&mut self, timeout_ms: u64) -> Result<Option<TagInfo>, String> {
        if !self.powered {
            self.init()?;
        }
        let start = std::time::Instant::now();
        let mut found: Vec<(u8, u8, u8, Vec<u8>)> = Vec::new();
        loop {
            let elapsed = start.elapsed().as_millis() as u64;
            if elapsed >= timeout_ms {
                return Ok(None);
            }
            let Some(p) = self.wait_packet((timeout_ms - elapsed).min(80))? else { continue };
            if p.len() < 3 {
                continue;
            }
            let mt = p[0] >> 5;
            let g = p[0] & 0x0f;
            let o = p[1];
            if mt == 3 && g == 1 && o == 3 {
                // RF_DISCOVER_NTF: discovery id, protocol, technology/mode,
                // technology-specific parameters length, parameters, ntf type.
                if p.len() < 8 {
                    continue;
                }
                let disc_id = p[3];
                let protocol = p[4];
                let tech = p[5];
                let tlen = p[6] as usize;
                let end = 7 + tlen;
                if end > p.len() {
                    continue;
                }
                let params = &p[7..end];
                let ntf_type = *p.get(end).unwrap_or(&0);
                let (uid, _sens, _sel) = parse_nfca_params(tech, params);
                eprintln!("cheip-shell: NFC target protocol {protocol:02x} tech {tech:02x} uid {}", fmt_uid(&uid));
                if found.iter().all(|c| c.0 != disc_id || c.1 != protocol) {
                    found.push((disc_id, protocol, tech, params.to_vec()));
                }
                // MORE (0x02): more notifications for the same tag follow.
                if ntf_type == 0x02 {
                    continue;
                }
                // Prefer ISO-DEP when a tag exposes both Type 2 and Type 4.
                if let Some(pos) = found.iter().position(|c| c.1 == 0x04) {
                    found.swap(0, pos);
                }
                let Some((disc_id, protocol, tech, params)) = found.drain(..).next() else {
                    continue;
                };
                let (uid, _, _) = parse_nfca_params(tech, &params);
                if self.select_target(disc_id, protocol).is_err() {
                    self.deactivate_and_restart();
                    continue;
                }
                let Some(act) = self.wait_activated(1200)? else {
                    self.deactivate_and_restart();
                    continue;
                };
                // RF_INTF_ACTIVATED_NTF
                if act.len() < 10 {
                    self.deactivate_and_restart();
                    continue;
                }
                let rf_intf = act[4];
                let rf_prot = act[5];
                let act_tech = act[6];
                let tech_len = act[9] as usize;
                let tech_end = 10 + tech_len;
                if tech_end > act.len() {
                    self.deactivate_and_restart();
                    continue;
                }
                let tech_params = &act[10..tech_end];
                let (uid2, _, _) = parse_nfca_params(act_tech, tech_params);
                let uid = if uid2.is_empty() { uid } else { uid2 };
                let res = self.read_tag(rf_prot, rf_intf, act_tech, &uid);
                self.deactivate_and_restart();
                match res {
                    Ok(tag) => return Ok(Some(tag)),
                    Err(e) => return Err(e),
                }
            } else if mt == 3 && g == 1 && o == 2 {
                // RF interface error notification; restart discovery
                self.deactivate_and_restart();
            }
        }
    }

    fn read_tag(&mut self, protocol: u8, interface: u8, tech: u8, uid: &[u8]) -> Result<TagInfo, String> {
        let uid_s = fmt_uid(uid);
        let tech_s = match protocol {
            0x01 => tr("NFC-A · T1T"),
            0x02 => tr("NFC-A · Type 2"),
            0x03 => tr("NFC-F · Type 3"),
            0x04 => tr("NFC-A/B · ISO-DEP (Type 4)"),
            0x06 => tr("NFC-V · Type 5"),
            _ if tech == 0x00 => tr("NFC-A"),
            _ => format!("NFC protocol {protocol:02x}"),
        };
        if protocol == 0x04 || interface == 0x02 {
            match self.read_type4() {
                Ok(Some(text)) => {
                    let summary = first_line(&text);
                    return Ok(TagInfo { summary, text, uid: uid_s, tech: tech_s, title: tr("NDEF tag") });
                }
                Ok(None) => {
                    return Ok(TagInfo { summary: format!("{} · {}", tr("ISO-DEP tag"), tech_s), text: tr("No readable NDEF message on this tag."), uid: uid_s, tech: tech_s, title: tr("NFC tag") });
                }
                Err(_) => {
                    return Ok(TagInfo { summary: format!("{} · {}", tr("Tag detected"), tech_s), text: tr("Could not read the NDEF message."), uid: uid_s, tech: tech_s, title: tr("NFC tag") });
                }
            }
        }
        if interface == 0x01 {
            // Type 2 tag: READ pages 4.. until the NDEF TLV is complete.
            match self.read_type2() {
                Ok(Some(text)) => {
                    let summary = first_line(&text);
                    return Ok(TagInfo { summary, text, uid: uid_s, tech: tech_s, title: tr("NDEF tag") });
                }
                Ok(None) => {
                    return Ok(TagInfo { summary: format!("{} · {}", tr("NFC tag"), uid_s), text: tr("No NDEF message on this tag."), uid: uid_s, tech: tech_s, title: tr("NFC tag") });
                }
                Err(_) => {
                    return Ok(TagInfo { summary: format!("{} · {}", tr("NFC tag"), uid_s), text: tr("Tag detected. Hold it still to read its content."), uid: uid_s, tech: tech_s, title: tr("NFC tag") });
                }
            }
        }
        Ok(TagInfo { summary: format!("{} · {}", tr("NFC tag"), uid_s), text: tr("Tag detected."), uid: uid_s, tech: tech_s, title: tr("NFC tag") })
    }

    fn read_type2(&mut self) -> Result<Option<String>, String> {
        let mut mem: Vec<u8> = Vec::new();
        let mut page = 4u8;
        for _chunk in 0..16 {
            let cmd = [0x30, page];
            let resp = self.transceive(&cmd, 400)?;
            if resp.len() < 16 {
                if resp.len() >= 4 {
                    mem.extend_from_slice(&resp);
                } else {
                    break;
                }
            } else {
                mem.extend_from_slice(&resp[..16]);
            }
            page = page.wrapping_add(4);
            if let Some(ndef) = extract_tlv_ndef(&mem) {
                if let Some(txt) = decode_ndef(ndef) {
                    return Ok(Some(txt));
                }
                return Ok(None);
            }
            // all zeros / end marker: empty tag
            if mem.len() >= 4 && mem[0] == 0 && mem[1] == 0 && mem[2] == 0 && mem[3] == 0 {
                break;
            }
            if mem.first() == Some(&0xFE) {
                break;
            }
        }
        if let Some(ndef) = extract_tlv_ndef(&mem) {
            return Ok(decode_ndef(ndef));
        }
        Ok(None)
    }

    fn read_type4(&mut self) -> Result<Option<String>, String> {
        // SELECT NDEF application (D2760000850101)
        let sel_app = [0x00u8, 0xA4, 0x04, 0x00, 0x07, 0xD2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x01, 0x00];
        let r = self.transceive(&sel_app, 900)?;
        if !apdu_ok(&r) {
            return Ok(None);
        }
        // SELECT CC file E103
        let sel_cc = [0x00u8, 0xA4, 0x00, 0x0C, 0x02, 0xE1, 0x03];
        let r = self.transceive(&sel_cc, 900)?;
        if !apdu_ok(&r) {
            return Ok(None);
        }
        // Capacity Container (CC) file E103: CCLEN(2), Mapping Version(1),
        // MLe(2), MLc(2), then TLVs from offset 7. Read the full CCLEN so
        // extra TLVs before the NDEF File Control TLV are not cut off.
        let cc_len_resp = self.transceive(&[0x00, 0xB0, 0x00, 0x00, 0x02], 900)?;
        if !apdu_ok(&cc_len_resp) || cc_len_resp.len() < 4 {
            return Ok(None);
        }
        let cc_len = ((cc_len_resp[0] as usize) << 8) | cc_len_resp[1] as usize;
        if cc_len < 7 || cc_len > 0xFFFE {
            return Ok(None);
        }
        let mut data = Vec::with_capacity(cc_len);
        let mut off = 0usize;
        while off < cc_len {
            let chunk = (cc_len - off).min(0xF0);
            let cmd = [0x00, 0xB0, ((off >> 8) & 0x7f) as u8, (off & 0xff) as u8, chunk as u8];
            let r = self.transceive(&cmd, 900)?;
            if !apdu_ok(&r) || r.len() < 2 {
                return Ok(None);
            }
            let body = &r[..r.len() - 2];
            if body.is_empty() {
                break;
            }
            data.extend_from_slice(body);
            off += body.len();
        }
        if data.len() < 7 {
            return Ok(None);
        }
        let mut file_id: Option<u16> = None;
        let mut max_size: usize = 0;
        let mut pos = 7usize;
        while pos + 2 <= data.len() {
            let t = data[pos];
            let l = data[pos + 1] as usize;
            pos += 2;
            if pos + l > data.len() {
                break;
            }
            if t == 0x04 && l >= 6 {
                file_id = Some(((data[pos + 2] as u16) << 8) | data[pos + 3] as u16);
                max_size = (((data[pos + 4] as usize) << 8) | data[pos + 5] as usize).min(0xFFFE);
            }
            pos += l;
        }
        let Some(fid) = file_id else { return Ok(None) };
        let mut sel_ndef = vec![0x00, 0xA4, 0x00, 0x0C, 0x02, (fid >> 8) as u8, fid as u8];
        let r = self.transceive(&sel_ndef, 900)?;
        if !apdu_ok(&r) {
            return Ok(None);
        }
        let read_len = self.transceive(&[0x00, 0xB0, 0x00, 0x00, 0x02], 900)?;
        if !apdu_ok(&read_len) || read_len.len() < 4 {
            return Ok(None);
        }
        let nlen = ((read_len[0] as usize) << 8) | read_len[1] as usize;
        if nlen == 0 || nlen > max_size.max(0x1000) || nlen > 0xFFFE {
            return Ok(None);
        }
        let mut ndef = Vec::with_capacity(nlen);
        let mut off = 0usize;
        while off < nlen {
            let chunk = (nlen - off).min(0xF0);
            let cmd = [0x00, 0xB0, ((off >> 8) & 0x7f) as u8, (off & 0xff) as u8, chunk as u8];
            let r = self.transceive(&cmd, 900)?;
            if !apdu_ok(&r) || r.len() < 2 {
                return Ok(None);
            }
            let body = &r[..r.len() - 2];
            ndef.extend_from_slice(body);
            if body.is_empty() {
                break;
            }
            off += body.len();
        }
        let _ = sel_ndef.drain(..);
        Ok(decode_ndef(&ndef[..ndef.len().min(nlen)]))
    }
}

#[cfg(feature = "native")]
fn parse_nfca_params(tech: u8, p: &[u8]) -> (Vec<u8>, u16, u8) {
    if (tech & 0x7f) != 0x00 || p.len() < 4 {
        return (Vec::new(), 0, 0);
    }
    let sens = (p[0] as u16) | ((p[1] as u16) << 8);
    let ulen = p[2] as usize;
    if 3 + ulen > p.len() {
        return (Vec::new(), sens, 0);
    }
    let uid = p[3..3 + ulen].to_vec();
    // After NFCID1 comes a single SEL_RES byte (not length-prefixed).
    let sel = *p.get(3 + ulen).unwrap_or(&0);
    (uid, sens, sel)
}

#[cfg(feature = "native")]
fn fmt_uid(uid: &[u8]) -> String {
    uid.iter().map(|b| format!("{b:02X}")).collect::<Vec<_>>().join(":")
}

#[cfg(feature = "native")]
fn apdu_ok(r: &[u8]) -> bool {
    r.len() >= 2 && r[r.len() - 2] == 0x90 && r[r.len() - 1] == 0x00
}

#[cfg(feature = "native")]
fn first_line(s: &str) -> String {
    let l = s.lines().find(|x| !x.trim().is_empty()).unwrap_or(s).trim();
    if l.chars().count() > 72 {
        format!("{}…", l.chars().take(71).collect::<String>())
    } else {
        l.to_string()
    }
}

/// Pull the NDEF Message TLV (0x03) out of a Type 2 memory image.
#[cfg(feature = "native")]
fn extract_tlv_ndef(buf: &[u8]) -> Option<&[u8]> {
    let mut pos = 0usize;
    while pos < buf.len() {
        let t = buf[pos];
        pos += 1;
        if t == 0x00 {
            continue;
        }
        if t == 0xFE {
            return None;
        }
        if pos >= buf.len() {
            return None;
        }
        let mut len = buf[pos] as usize;
        pos += 1;
        if len == 0xFF {
            if pos + 2 > buf.len() {
                return None;
            }
            len = ((buf[pos] as usize) << 8) | buf[pos + 1] as usize;
            pos += 2;
        }
        if pos + len > buf.len() {
            return None;
        }
        if t == 0x03 {
            return Some(&buf[pos..pos + len]);
        }
        pos += len;
    }
    None
}

/// Decode a single or multi-record NDEF message into user text.
#[cfg(feature = "native")]
pub fn decode_ndef(buf: &[u8]) -> Option<String> {
    const PREFIX: [&str; 36] = [
        "", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
        "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://", "nfs://",
        "ftp://", "dav://", "news:", "telnet://", "imap:", "rtsp://", "urn:", "pop:", "sip:",
        "sips:", "tftp:", "btspp://", "btl2cap://", "btgoep://", "tcpobex://", "irdaobex://",
        "file://", "urn:epc:id:", "urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:", "urn:nfc:",
    ];
    let mut out: Vec<String> = Vec::new();
    let mut off = 0usize;
    while off + 2 <= buf.len() {
        let flags = buf[off];
        let tnf = flags & 0x07;
        let sr = (flags >> 4) & 1 != 0;
        let il = (flags >> 3) & 1 != 0;
        let me = (flags >> 6) & 1 != 0;
        off += 1;
        let type_len = buf[off] as usize;
        off += 1;
        let payload_len = if sr {
            if off >= buf.len() { break; }
            let v = buf[off] as usize;
            off += 1;
            v
        } else {
            if off + 4 > buf.len() { break; }
            let v = ((buf[off] as usize) << 24) | ((buf[off + 1] as usize) << 16) | ((buf[off + 2] as usize) << 8) | buf[off + 3] as usize;
            off += 4;
            v
        };
        let id_len = if il {
            if off >= buf.len() { break; }
            let v = buf[off] as usize;
            off += 1;
            v
        } else { 0 };
        if off + type_len + id_len + payload_len > buf.len() {
            break;
        }
        let typ = &buf[off..off + type_len];
        off += type_len + id_len;
        let payload = &buf[off..off + payload_len];
        off += payload_len;
        let text = match (tnf, typ) {
            (0x01, t) if t == b"T" => {
                if payload.is_empty() { None } else {
                    let status = payload[0];
                    let lang_len = (status & 0x3f) as usize;
                    let enc = if status & 0x80 != 0 { "utf-16" } else { "utf-8" };
                    let body = payload.get(1 + lang_len..).unwrap_or(&[]);
                    let s = if enc == "utf-16" {
                        let mut v = Vec::new();
                        let mut i = 0;
                        while i + 1 < body.len() {
                            let c = u16::from_le_bytes([body[i], body[i + 1]]);
                            if let Some(ch) = char::from_u32(c as u32) { v.push(ch); }
                            i += 2;
                        }
                        v.into_iter().collect::<String>()
                    } else {
                        String::from_utf8_lossy(body).to_string()
                    };
                    Some(s)
                }
            }
            (0x01, t) if t == b"U" => {
                if payload.is_empty() { None } else {
                    let idx = payload[0] as usize;
                    let pre = *PREFIX.get(idx).unwrap_or(&"");
                    Some(format!("{}{}", pre, String::from_utf8_lossy(&payload[1..])))
                }
            }
            (0x01, t) if t == b"Sp" => decode_smart_poster(payload),
            (0x04, t) => {
                let name = String::from_utf8_lossy(t);
                let body = String::from_utf8_lossy(payload);
                Some(format!("{name}: {body}"))
            }
            (0x02, _) => Some(format!("MIME: {}", String::from_utf8_lossy(payload))),
            _ => None,
        };
        if let Some(t) = text {
            if !t.trim().is_empty() {
                out.push(t.trim().to_string());
            }
        }
        if me || off >= buf.len() {
            break;
        }
    }
    if out.is_empty() {
        None
    } else {
        Some(out.join("\n"))
    }
}

/// Smart Poster: nested NDEF records (text and URI).
#[cfg(feature = "native")]
fn decode_smart_poster(buf: &[u8]) -> Option<String> {
    let mut out = Vec::new();
    let mut off = 0usize;
    while off + 2 <= buf.len() {
        let flags = buf[off];
        let tnf = flags & 7;
        let sr = (flags >> 4) & 1 != 0;
        let il = (flags >> 3) & 1 != 0;
        let me = (flags >> 6) & 1 != 0;
        off += 1;
        let tl = buf[off] as usize;
        off += 1;
        let pl = if sr { let v = buf[off] as usize; off += 1; v } else {
            if off + 4 > buf.len() { break; }
            let v = u32::from_be_bytes([buf[off], buf[off+1], buf[off+2], buf[off+3]]) as usize;
            off += 4; v
        };
        let idl = if il { let v = buf[off] as usize; off += 1; v } else { 0 };
        if off + tl + idl + pl > buf.len() { break; }
        let typ = &buf[off..off + tl];
        off += tl + idl;
        let p = &buf[off..off + pl];
        off += pl;
        if tnf == 1 && typ == b"T" && !p.is_empty() {
            let ll = (p[0] & 0x3f) as usize;
            out.push(String::from_utf8_lossy(p.get(1 + ll..).unwrap_or(&[])).to_string());
        } else if tnf == 1 && typ == b"U" && !p.is_empty() {
            let idx = p[0] as usize;
            const PREFIX: [&str; 11] = ["", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:", "ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://"];
            out.push(format!("{}{}", PREFIX.get(idx).unwrap_or(&""), String::from_utf8_lossy(&p[1..])));
        }
        if me { break; }
    }
    if out.is_empty() { None } else { Some(out.join("\n")) }
}
