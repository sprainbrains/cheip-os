//! MediaTek MT6631 FM receiver through /dev/fm (vendor fmradio_drv ioctls)
//! plus the ALSA Capture_FM PCM exposed by the kernel's CONNSYS I2S path.

#[cfg(not(feature = "native"))]
pub fn available() -> bool {
    false
}

#[cfg(feature = "native")]
pub fn available() -> bool {
    std::path::Path::new("/dev/fm").exists()
}

/// Tunable range in 10 kHz units (87.5 – 108.0 MHz), 100 kHz spacing.
pub const FREQ_MIN: u16 = 8750;
pub const FREQ_MAX: u16 = 10800;
pub const FREQ_STEP: u16 = 10;

pub fn format_freq(freq: u16) -> String {
    format!("{:.1}", freq as f32 / 100.0)
}

pub fn parse_freq_mhz(mhz: f32) -> u16 {
    ((mhz * 100.0).round() as i32).clamp(FREQ_MIN as i32, FREQ_MAX as i32) as u16
}

#[derive(Clone, Debug, Default)]
pub struct RdsInfo {
    pub ps: String,
    pub rt: String,
    pub pty: u8,
    pub stereo: bool,
}

/// Fields of `struct rds_t` (size 688 on arm64, verified from fm_rds.h).
/// We only need PS, RT, PI/PTY/flags, so read the raw struct and pick the
/// fixed offsets instead of mirroring every nested struct.
pub fn parse_rds(buf: &[u8]) -> Option<RdsInfo> {
    if buf.len() < 688 {
        return None;
    }
    let clean = |b: &[u8]| -> String {
        let end = b.iter().position(|&c| c == 0).unwrap_or(b.len());
        let s = String::from_utf8_lossy(&b[..end]).trim_matches([' ', '\0']).trim().to_string();
        s.chars().filter(|c| !c.is_control() || *c == ' ').collect()
    };
    // PS_Data.PS[3] (offset 272..280) is the confirmed 8-char program name.
    let ps = clean(&buf[272..280]);
    // RT_Data.TextData[3] (offset 482..546) with TextLength at 548.
    let rt_len = buf[548] as usize;
    let rt_raw = if rt_len > 0 && rt_len <= 64 { &buf[482..482 + rt_len] } else { &buf[482..546] };
    let rt = clean(rt_raw);
    let flags = u32::from_le_bytes([buf[20], buf[21], buf[22], buf[23]]);
    Some(RdsInfo { ps, rt, pty: buf[27], stereo: flags & 0x0008 != 0 })
}

#[cfg(not(feature = "native"))]
pub struct FmDevice;

#[cfg(not(feature = "native"))]
impl FmDevice {
    pub fn open() -> Result<Self, String> { Err("FM is not available in the web demo".into()) }
    pub fn power_up(&mut self, _freq: u16) -> Result<(), String> { Err("unavailable".into()) }
    pub fn power_down(&mut self) {}
    pub fn tune(&mut self, _freq: u16) -> Result<(), String> { Err("unavailable".into()) }
    pub fn soft_mute_tune(&mut self, _freq: u16) -> Option<(bool, i32)> { None }
    pub fn read_rds(&mut self) -> Option<RdsInfo> { None }
    pub fn rssi(&mut self) -> Option<i32> { None }
}

#[cfg(feature = "native")]
pub struct FmDevice {
    file: std::fs::File,
    powered: bool,
}

#[cfg(feature = "native")]
mod ioctl {
    pub const POWERUP: libc::c_ulong = 0xC008_F500;
    pub const POWERDOWN: libc::c_ulong = 0xC008_F501;
    pub const TUNE: libc::c_ulong = 0xC008_F502;
    pub const SETVOL: libc::c_ulong = 0xC008_F504;
    pub const MUTE: libc::c_ulong = 0xC008_F506;
    pub const GETRSSI: libc::c_ulong = 0xC008_F507;
    pub const RDS_ONOFF: libc::c_ulong = 0xC008_F512;
    pub const IS_POWERED_UP: libc::c_ulong = 0xC008_F518;
    pub const RDS_GET_LOG: libc::c_ulong = 0xC008_F523;
    pub const SOFT_MUTE_TUNE: libc::c_ulong = 0xC008_F53F;
    pub const ANA_SWITCH: libc::c_ulong = 0xC008_F51E;

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct FmTuneParm {
        pub err: u8,
        pub band: u8,
        pub space: u8,
        pub hilo: u8,
        pub deemphasis: u8,
        pub freq: u16,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct FmSoftMuteTune {
        pub rssi: i32,
        pub freq: u16,
        pub valid: i32,
    }
}

#[cfg(feature = "native")]
impl FmDevice {
    pub fn open() -> Result<Self, String> {
        let file = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .open("/dev/fm")
            .map_err(|e| format!("/dev/fm: {e}"))?;
        Ok(Self { file, powered: false })
    }

    fn call<T>(&self, req: libc::c_ulong, arg: &mut T) -> Result<(), String> {
        let r = unsafe { libc::ioctl(std::os::fd::AsRawFd::as_raw_fd(&self.file), req as _, arg as *mut T) };
        if r < 0 {
            Err(format!("ioctl {req:#x}: {}", std::io::Error::last_os_error()))
        } else {
            Ok(())
        }
    }

    pub fn power_up(&mut self, freq: u16) -> Result<(), String> {
        let mut p = ioctl::FmTuneParm { err: 0, band: 1, space: 1, hilo: 0, deemphasis: 0, freq };
        self.call(ioctl::POWERUP, &mut p)?;
        if p.err != 0 {
            return Err(format!("FM power up failed ({})", p.err));
        }
        self.powered = true;
        // Chip volume to maximum; the shell's media volume scales the ALSA
        // Capture_FM pipeline so the two do not fight.
        let mut vol: u32 = 15;
        let _ = self.call(ioctl::SETVOL, &mut vol);
        let mut mute: u32 = 0;
        let _ = self.call(ioctl::MUTE, &mut mute);
        let mut rds: u16 = 1;
        let _ = self.call(ioctl::RDS_ONOFF, &mut rds);
        // Long antenna by default.
        let mut ana: i32 = 0;
        let _ = self.call(ioctl::ANA_SWITCH, &mut ana);
        Ok(())
    }

    pub fn power_down(&mut self) {
        if self.powered {
            let mut ty: i32 = 0;
            let _ = self.call(ioctl::POWERDOWN, &mut ty);
            self.powered = false;
        }
    }

    pub fn tune(&mut self, freq: u16) -> Result<(), String> {
        let mut p = ioctl::FmTuneParm { err: 0, band: 1, space: 1, hilo: 0, deemphasis: 0, freq };
        self.call(ioctl::TUNE, &mut p)?;
        if p.err != 0 {
            return Err(format!("FM tune failed ({})", p.err));
        }
        Ok(())
    }

    /// Check whether a channel has a valid broadcast without retuning the
    /// audible receiver (used by seek). Returns (valid, rssi).
    pub fn soft_mute_tune(&mut self, freq: u16) -> Option<(bool, i32)> {
        let mut p = ioctl::FmSoftMuteTune { rssi: 0, freq, valid: 0 };
        if self.call(ioctl::SOFT_MUTE_TUNE, &mut p).is_err() {
            return None;
        }
        Some((p.valid != 0, p.rssi))
    }

    pub fn rssi(&mut self) -> Option<i32> {
        let mut v: i32 = 0;
        if self.call(ioctl::GETRSSI, &mut v).is_ok() {
            Some(v)
        } else {
            None
        }
    }

    /// Non-blocking read of the RDS state kept by the driver.
    pub fn read_rds(&mut self) -> Option<RdsInfo> {
        let mut buf = [0u8; 688];
        let n = std::io::Read::read(&mut self.file, &mut buf).ok()?;
        if n < buf.len() {
            return None;
        }
        parse_rds(&buf)
    }
}

#[cfg(feature = "native")]
impl Drop for FmDevice {
    fn drop(&mut self) {
        self.power_down();
    }
}

/// Find the ALSA hardware PCM of the kernel's Capture_FM front end.
pub fn capture_pcm_device() -> Option<String> {
    let text = std::fs::read_to_string("/proc/asound/pcm").ok()?;
    for line in text.lines() {
        if line.contains("Capture_FM") {
            let head = line.split(':').next()?; // "00-02"
            let (card, dev) = head.split_once('-')?;
            let c: u32 = card.trim().parse().ok()?;
            let d: u32 = dev.trim().parse().ok()?;
            return Some(format!("hw:{c},{d}"));
        }
    }
    None
}
