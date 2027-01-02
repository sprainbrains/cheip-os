//! Camera: libcamera through GStreamer (libcamerasrc). The phone's sensors
//! come from the device tree (each one says where it faces and how it is
//! turned on the board), the picture is turned upright here before it goes
//! to the interface, to the photo or to the video file.
//!
//! Preview: 1280x960 frames (less from a smaller sensor), turned, to an
//! appsink in RGBA.
//! Photo: the preview stops, the camera runs once more at the sensor's full
//! size for a few frames (the exposure settles), the last one is saved as
//! JPEG in ~/Pictures.
//! Video: the same preview with a second branch to H.264 + AAC in MP4, in
//! ~/Videos.
//!
//! A camera with its own ISP that libcamera has no pipeline for (the
//! Galaxy S4's m10mo gives finished NV21 frames on a plain capture node) is
//! read with v4l2src instead: the device names that node in its shell.env
//! with CHEIP_CAMERA_DEV, for its rear camera (and CHEIP_CAMERA_ROTATE,
//! degrees clockwise, when its frames do not come the way the device tree
//! rotation says). CHEIP_CAMERA_TURN=90, 180 or 270 turns the pictures of
//! every camera that much more, clockwise.

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU32, Ordering};

/// Current digital zoom percentage (100 = 1x, 200 = 2x, 400 = 4x)
static ZOOM_PCT: AtomicU32 = AtomicU32::new(100);

pub fn set_zoom(pct: u32) {
    ZOOM_PCT.store(pct.clamp(100, 400), Ordering::Relaxed);
}

pub fn zoom() -> u32 {
    ZOOM_PCT.load(Ordering::Relaxed)
}

/// Selected capture resolution (sensor mode) for the camera app. 0 means the
/// camera's default (its biggest frame-size advertisement).
static CAPTURE_SIZE: std::sync::Mutex<(u32, u32)> = std::sync::Mutex::new((0, 0));

pub fn set_capture_size(w: u32, h: u32) {
    if let Ok(mut c) = CAPTURE_SIZE.lock() {
        *c = (w & !1, h & !1);
    }
}

pub fn capture_size() -> Option<(u32, u32)> {
    let c = *CAPTURE_SIZE.lock().unwrap_or_else(|e| e.into_inner());
    (c.0 >= 16 && c.1 >= 16).then_some(c)
}

fn effective_size(cam: &CamInfo) -> (u32, u32) {
    capture_size().unwrap_or((cam.max.0.max(2) & !1, cam.max.1.max(2) & !1))
}


/// Tap-to-focus point in normalized raw sensor coordinates (0..1). `FOCUS_GEN`
/// wakes the running preview and restarts the contrast sweep around the point.
static FOCUS_POINT: std::sync::Mutex<(f32, f32)> = std::sync::Mutex::new((0.5, 0.5));
static FOCUS_GEN: AtomicU32 = AtomicU32::new(0);

pub fn focus_at(u: f32, v: f32) {
    if let Ok(mut p) = FOCUS_POINT.lock() {
        *p = (u.clamp(0.0, 1.0), v.clamp(0.0, 1.0));
    }
    FOCUS_GEN.fetch_add(1, Ordering::Relaxed);
}

pub fn focus_point() -> (f32, f32) {
    *FOCUS_POINT.lock().unwrap_or_else(|e| e.into_inner())
}

pub fn focus_available(cam: &CamInfo) -> bool {
    // The rear IMX214 module has a DW9714 VCM; the front OV8858 is fixed.
    !cam.front
}

/// Move the rear VCM. DW9714 takes a 16-bit big-endian code (position << 4).
#[cfg(feature = "native")]
pub(crate) fn focus_apply(cam: &CamInfo, pos: u32) {
    use std::os::fd::AsRawFd;
    if !focus_available(cam) {
        return;
    }
    let dev = std::env::var("CHEIP_CAMERA_AF_I2C").ok().filter(|v| !v.is_empty()).unwrap_or_else(|| "/dev/i2c-14".into());
    let addr = std::env::var("CHEIP_CAMERA_AF_ADDR")
        .ok()
        .and_then(|v| {
            let v = v.trim();
            if let Some(h) = v.strip_prefix("0x") { u16::from_str_radix(h, 16).ok() } else { v.parse().ok() }
        })
        .unwrap_or(0x0c);
    let Ok(mut f) = std::fs::OpenOptions::new().read(true).write(true).open(&dev) else { return };
    if unsafe { libc::ioctl(f.as_raw_fd(), 0x0706 as _, addr as libc::c_long) } != 0 {
        return;
    }
    use std::io::Write;
    let code = (pos.min(1023) << 4) as u16;
    let _ = f.write_all(&[(code >> 8) as u8, code as u8]);
}

#[cfg(not(feature = "native"))]
pub(crate) fn focus_apply(_cam: &CamInfo, _pos: u32) {}

/// Camera colour/gamma/ISO tuning, edited in the Camera tuning app. The
/// defaults match the old fixed pipeline (neutral colour, gamma 2.2, auto ISO).
/// Saved values are stored in the shell preferences and loaded at start-up.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Tuning {
    /// 0..100, 50 neutral (higher = warmer, lower = cooler)
    pub temperature: f32,
    /// 0..100, 50 neutral (higher = magenta, lower = green)
    pub tint: f32,
    /// 0..200, 100 neutral
    pub saturation: f32,
    /// display gamma, 0.5..3.5 (2.2 is the old fixed value)
    pub gamma: f32,
    /// 0 = auto, otherwise ISO 100..1600 (sensor gain = ISO / 100)
    pub iso: u32,
}

impl Default for Tuning {
    fn default() -> Self {
        Self { temperature: 50.0, tint: 50.0, saturation: 100.0, gamma: 2.2, iso: 0 }
    }
}

static TUNING: std::sync::Mutex<Tuning> = std::sync::Mutex::new(Tuning {
    temperature: 50.0,
    tint: 50.0,
    saturation: 100.0,
    gamma: 2.2,
    iso: 0,
});

/// Current tuning (the live values while the tuning app is open, or the
/// saved defaults otherwise)
pub fn tuning() -> Tuning {
    *TUNING.lock().unwrap_or_else(|e| e.into_inner())
}

pub fn set_tuning(t: Tuning) {
    let mut g = TUNING.lock().unwrap_or_else(|e| e.into_inner());
    g.temperature = t.temperature.clamp(0.0, 100.0);
    g.tint = t.tint.clamp(0.0, 100.0);
    g.saturation = t.saturation.clamp(0.0, 200.0);
    g.gamma = t.gamma.clamp(0.5, 3.5);
    g.iso = match t.iso {
        0 => 0,
        v => v.clamp(100, 1600),
    };
}

/// Center-crop RGBA buffer by `zoom_pct` percent (>= 100) for crisp digital zoom
pub fn apply_zoom_rgba(w: u32, h: u32, rgba: Vec<u8>, zoom_pct: u32) -> (u32, u32, Vec<u8>) {
    if zoom_pct <= 100 || w < 8 || h < 8 {
        return (w, h, rgba);
    }
    let nw = ((w * 100 / zoom_pct) & !1).max(2);
    let nh = ((h * 100 / zoom_pct) & !1).max(2);
    if nw >= w || nh >= h {
        return (w, h, rgba);
    }
    let x0 = ((w - nw) / 2) as usize;
    let y0 = ((h - nh) / 2) as usize;
    let src_stride = w as usize * 4;
    let dst_stride = nw as usize * 4;
    let mut out = vec![0u8; dst_stride * nh as usize];
    for y in 0..nh as usize {
        let s = (y0 + y) * src_stride + x0 * 4;
        let d = y * dst_stride;
        if let Some(slice) = rgba.get(s..s + dst_stride) {
            out[d..d + dst_stride].copy_from_slice(slice);
        }
    }
    (nw, nh, out)
}

#[derive(Clone, Debug, PartialEq)]
pub struct CamInfo {
    /// libcamera's camera id: the sensor's device tree path
    pub id: String,
    pub front: bool,
    /// Degrees clockwise the picture needs to stand upright on the phone
    pub rotation: u32,
    /// "imx363", "s5k3m3"... from the compatible
    pub model: String,
    /// Largest frame the sensor gives (0 when unknown)
    pub max: (u32, u32),
    /// A V4L2 capture node read directly, without libcamera (CHEIP_CAMERA_DEV)
    pub dev: Option<String>,
    /// The sensor subdevice when it exposes V4L2_CID_FOCUS_ABSOLUTE
    pub focus_dev: Option<PathBuf>,
}

impl CamInfo {
    /// Rear lenses by what they are, as a zoom label
    pub fn lens_label(&self) -> &'static str {
        match self.model.as_str() {
            "s5k3m3" => "0.5×",
            _ => "1×",
        }
    }
    /// Megapixels of a photo
    pub fn mp(&self) -> u32 {
        ((self.max.0 as u64 * self.max.1 as u64 + 500_000) / 1_000_000) as u32
    }
}

/// Sensors from the V4L2 subdevices that carry a device tree "orientation"
/// (the camera sensors; the camss blocks have none). Rear first, the main
/// lens before the others.
pub fn list() -> Vec<CamInfo> {
    let mut out = Vec::new();
    let Ok(dir) = std::fs::read_dir("/sys/class/video4linux") else { return out };
    for e in dir.flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        if !name.starts_with("v4l-subdev") {
            continue;
        }
        let Ok(node) = std::fs::canonicalize(e.path().join("device/of_node")) else { continue };
        let Some(orient) = read_u32(&node.join("orientation")) else { continue };
        let node_s = node.to_string_lossy().to_string();
        let Some(i) = node_s.find("/devicetree/base/") else { continue };
        let id = format!("/base/{}", &node_s[i + "/devicetree/base/".len()..]);
        let model = std::fs::read(node.join("compatible"))
            .ok()
            .and_then(|c| c.split(|b| *b == 0).next().map(|s| String::from_utf8_lossy(s).to_string()))
            .map(|c| c.rsplit(',').next().unwrap_or("").to_string())
            .unwrap_or_default();
        let subdev = Path::new("/dev").join(&name);
        let max = max_size(&subdev).unwrap_or((0, 0));
        let focus_dev = has_focus(&subdev).then_some(subdev);
        out.push(CamInfo { id, front: orient == 0, rotation: read_u32(&node.join("rotation")).unwrap_or(0) % 360, model, max, dev: None, focus_dev });
    }
    // Where the pictures of every camera come out turned (#265: the device
    // tree's degrees are counter-clockwise, and some ports already make up for
    // it in their own), the device's shell.env adds the degrees missing
    let turn = std::env::var("CHEIP_CAMERA_TURN").ok().and_then(|v| v.trim().parse::<u32>().ok());
    if let Some(t) = turn {
        for c in &mut out {
            c.rotation = turned(c.rotation, t);
        }
    }
    {
        let mut assign = |front: bool, dev_env: &str, rotate_env: &str, model_env: &str| {
            let Some(dev) = std::env::var(dev_env).ok().filter(|d| !d.is_empty() && Path::new(d).exists()) else {
                return;
            };
            let rotate = std::env::var(rotate_env).ok().and_then(|v| v.trim().parse::<u32>().ok());
            let max = v4l2_pix_fmt(Path::new(&dev)).map(|(w, h, _)| (w, h));
            if let Some(c) = out.iter_mut().find(|c| c.front == front) {
                c.dev = Some(dev);
                if let Some((w, h)) = max {
                    c.max = (w, h);
                }
                // the module's ISP may already turn the frames: then the device
                // tree rotation (calibrated for libcamera) is off, and the device
                // gives the right one, degrees clockwise
                if let Some(r) = rotate {
                    c.rotation = r % 360 / 90 * 90;
                }
            } else {
                // No camera subdevice carries the device-tree orientation (the
                // T800 runtime overlay only adds the bare sensor nodes).  The
                // explicitly named capture node is still a usable camera; its
                // size comes from VIDIOC_G_FMT and the board shell.env gives the
                // rotation.
                let max = max.unwrap_or((0, 0));
                let mut rotation = rotate.map(|r| r % 360 / 90 * 90).unwrap_or(0);
                if let Some(t) = turn {
                    rotation = turned(rotation, t);
                }
                let model = std::env::var(model_env).unwrap_or_else(|_| "v4l2".into());
                out.push(CamInfo { id: dev.clone(), front, rotation, model, max, dev: Some(dev), focus_dev: None });
            }
        };
        assign(false, "CHEIP_CAMERA_DEV", "CHEIP_CAMERA_ROTATE", "CHEIP_CAMERA_MODEL");
        assign(true, "CHEIP_CAMERA_DEV_FRONT", "CHEIP_CAMERA_ROTATE_FRONT", "CHEIP_CAMERA_MODEL_FRONT");
    }
    out.sort_by_key(|c: &CamInfo| (c.front, c.lens_label() != "1×", c.id.clone()));
    out
}

/// Current pixel format of a V4L2 capture node: width, height and fourcc.
#[cfg(feature = "native")]
fn v4l2_pix_fmt(dev: &Path) -> Option<(u32, u32, u32)> {
    use std::os::fd::AsRawFd;
    // _IOWR('V', 4, struct v4l2_format), sizeof = 208 on 64-bit
    const VIDIOC_G_FMT: u32 = (3 << 30) | (208 << 16) | (0x56 << 8) | 4;
    let f = std::fs::File::open(dev).ok()?;
    let mut buf = [0u8; 208];
    buf[..4].copy_from_slice(&1u32.to_ne_bytes()); // V4L2_BUF_TYPE_VIDEO_CAPTURE
    // SAFETY: buf is large enough for struct v4l2_format (208 bytes)
    if unsafe { libc::ioctl(f.as_raw_fd(), VIDIOC_G_FMT as _, buf.as_mut_ptr()) } != 0 {
        return None;
    }
    let w = u32::from_ne_bytes(buf[8..12].try_into().ok()?);
    let h = u32::from_ne_bytes(buf[12..16].try_into().ok()?);
    let pf = u32::from_ne_bytes(buf[16..20].try_into().ok()?);
    // Prefer the largest frame the node can be switched to: the default
    // format may be a preview crop left by an earlier stream.
    // _IOWR('V', 74, struct v4l2_frmsizeenum), sizeof = 44 on 64-bit
    const ENUM_FRAMESIZES: u32 = (3 << 30) | (44 << 16) | (0x56 << 8) | 74;
    let mut fs = [0u8; 44];
    fs[4..8].copy_from_slice(&pf.to_ne_bytes());
    // SAFETY: fs is the kernel's 44-byte v4l2_frmsizeenum layout
    if unsafe { libc::ioctl(f.as_raw_fd(), ENUM_FRAMESIZES as _, fs.as_mut_ptr()) } == 0 {
        let ty = u32::from_ne_bytes(fs[8..12].try_into().ok()?);
        let (mw, mh) = if ty == 3 {
            (u32::from_ne_bytes(fs[16..20].try_into().ok()?), u32::from_ne_bytes(fs[28..32].try_into().ok()?))
        } else if ty == 1 {
            (u32::from_ne_bytes(fs[12..16].try_into().ok()?), u32::from_ne_bytes(fs[16..20].try_into().ok()?))
        } else {
            (0, 0)
        };
        if mw > 0 && mh > 0 {
            return Some((mw, mh, pf));
        }
    }
    Some((w, h, pf))
}

#[cfg(not(feature = "native"))]
fn v4l2_pix_fmt(_dev: &Path) -> Option<(u32, u32, u32)> {
    None
}

/// Whether the V4L2 subdevice has an absolute focus control
#[cfg(feature = "native")]
fn has_focus(dev: &Path) -> bool {
    use std::os::fd::AsRawFd;
    #[repr(C)]
    struct QueryCtrl {
        id: u32,
        type_: u32,
        name: [u8; 32],
        minimum: i32,
        maximum: i32,
        step: i32,
        default_value: i32,
        flags: u32,
        reserved: [u32; 2],
    }
    // _IOWR('V', 36, struct v4l2_queryctrl)
    const QUERYCTRL: u64 = 0xc0445624;
    const FOCUS_ABSOLUTE: u32 = 0x009a090a;
    let Ok(f) = std::fs::OpenOptions::new().read(true).write(true).open(dev) else { return false };
    let mut q = QueryCtrl { id: FOCUS_ABSOLUTE, type_: 0, name: [0; 32], minimum: 0, maximum: 0, step: 0, default_value: 0, flags: 0, reserved: [0; 2] };
    // SAFETY: the structure matches the kernel's struct v4l2_queryctrl
    unsafe { libc::ioctl(f.as_raw_fd(), QUERYCTRL as _, &mut q) == 0 }
}

#[cfg(not(feature = "native"))]
fn has_focus(_dev: &Path) -> bool {
    false
}

/// Move the lens to an absolute focus position (sensor driver units)
#[cfg(feature = "native")]
pub fn set_focus(cam: &CamInfo, position: i32) -> bool {
    use std::os::fd::AsRawFd;
    let Some(dev) = &cam.focus_dev else { return false };
    let Ok(f) = std::fs::OpenOptions::new().read(true).write(true).open(dev) else { return false };
    #[repr(C)]
    struct Control {
        id: u32,
        value: i32,
    }
    // _IOWR('V', 28, struct v4l2_control)
    const S_CTRL: u64 = 0xc008561c;
    const FOCUS_ABSOLUTE: u32 = 0x009a090a;
    let mut ctrl = Control { id: FOCUS_ABSOLUTE, value: position };
    // SAFETY: the structure matches the kernel's struct v4l2_control
    unsafe { libc::ioctl(f.as_raw_fd(), S_CTRL as _, &mut ctrl) == 0 }
}

#[cfg(not(feature = "native"))]
pub fn set_focus(_cam: &CamInfo, _position: i32) -> bool {
    false
}

/// Contrast score of a preview frame for contrast-detect autofocus: 8x8
/// block-averaged luminance gradients over the central area, normalised by
/// mean luminance so AGC gain changes do not bias the scan.  The large
/// blocks average out the high sensor noise at max gain, where 2x2 blocks
/// were dominated by noise instead of focus.
pub fn focus_score(w: u32, h: u32, rgba: &[u8]) -> u32 {
    let (w, h) = (w as usize, h as usize);
    const B: usize = 8;
    if w < 32 || h < 32 || rgba.len() < w * h * 4 {
        return 0;
    }
    let x0 = w / 5;
    let x1 = (w * 4 / 5).max(x0 + B);
    let y0 = h / 5;
    let y1 = (h * 4 / 5).max(y0 + B);
    let mut sum_diff = 0u64;
    let mut sum_luma = 0u64;
    let mut prev_row: Vec<u32> = Vec::new();
    let mut y = y0;
    while y + B <= y1 {
        let mut row: Vec<u32> = Vec::new();
        let mut prev_x: Option<u32> = None;
        let mut x = x0;
        while x + B <= x1 {
            let mut s = 0u32;
            for dy in 0..B {
                let base = ((y + dy) * w + x) * 4;
                for dx in 0..B {
                    let i = base + dx * 4;
                    s += (rgba[i] as u32 + 2 * rgba[i + 1] as u32 + rgba[i + 2] as u32) >> 2;
                }
            }
            let l = s / (B * B) as u32;
            sum_luma += l as u64;
            if let Some(p) = prev_x {
                sum_diff += l.abs_diff(p) as u64;
            }
            if let Some(&up) = prev_row.get(row.len()) {
                sum_diff += l.abs_diff(up) as u64;
            }
            row.push(l);
            prev_x = Some(l);
            x += B;
        }
        prev_row = row;
        y += B;
    }
    if sum_luma == 0 {
        return 0;
    }
    (sum_diff.saturating_mul(10_000) / sum_luma) as u32
}

/// Degrees clockwise, plus a quarter, half or three quarter turn
fn turned(rotation: u32, by: u32) -> u32 {
    (rotation + by % 360 / 90 * 90) % 360
}

/// A big-endian u32 device tree property
fn read_u32(p: &Path) -> Option<u32> {
    let b = std::fs::read(p).ok()?;
    Some(u32::from_be_bytes(b.get(..4)?.try_into().ok()?))
}

/// The largest frame size the sensor lists on its pad 0
#[cfg(feature = "native")]
fn max_size(dev: &Path) -> Option<(u32, u32)> {
    use std::os::fd::AsRawFd;
    #[repr(C)]
    #[derive(Default)]
    struct CodeEnum {
        index: u32,
        pad: u32,
        code: u32,
        which: u32,
        flags: u32,
        stream: u32,
        reserved: [u32; 6],
    }
    #[repr(C)]
    #[derive(Default)]
    struct SizeEnum {
        index: u32,
        pad: u32,
        code: u32,
        min_width: u32,
        max_width: u32,
        min_height: u32,
        max_height: u32,
        which: u32,
        stream: u32,
        reserved: [u32; 7],
    }
    // _IOWR('V', 2, struct v4l2_subdev_mbus_code_enum), _IOWR('V', 74, struct v4l2_subdev_frame_size_enum)
    const ENUM_CODE: u32 = (3 << 30) | ((std::mem::size_of::<CodeEnum>() as u32) << 16) | (0x56 << 8) | 2;
    const ENUM_SIZE: u32 = (3 << 30) | ((std::mem::size_of::<SizeEnum>() as u32) << 16) | (0x56 << 8) | 74;
    const WHICH_ACTIVE: u32 = 1;
    let f = std::fs::File::open(dev).ok()?;
    let mut best = (0u32, 0u32);
    for ci in 0..16 {
        let mut c = CodeEnum { index: ci, which: WHICH_ACTIVE, ..Default::default() };
        // SAFETY: the struct matches the kernel's layout for this ioctl
        if unsafe { libc::ioctl(f.as_raw_fd(), ENUM_CODE as _, &mut c) } != 0 {
            break;
        }
        for si in 0..16 {
            let mut s = SizeEnum { index: si, code: c.code, which: WHICH_ACTIVE, ..Default::default() };
            // SAFETY: as above
            if unsafe { libc::ioctl(f.as_raw_fd(), ENUM_SIZE as _, &mut s) } != 0 {
                break;
            }
            if s.max_width as u64 * s.max_height as u64 > best.0 as u64 * best.1 as u64 {
                best = (s.max_width, s.max_height);
            }
        }
    }
    (best.0 > 0).then_some(best)
}

#[cfg(not(feature = "native"))]
fn max_size(_dev: &Path) -> Option<(u32, u32)> {
    None
}

/// The preview's size: 1280x960, or what a smaller sensor gives (the software
/// ISP leaves a few columns out at the edge, and scales nothing up)
#[cfg(any(feature = "native", test))]
fn preview_size((w, h): (u32, u32)) -> (u32, u32) {
    if w == 0 {
        return (1280, 960);
    }
    (((w - 8) & !3).min(1280), (h & !1).min(960))
}

/// videoflip method for `deg` clockwise, then a left-right mirror
pub fn flip_method(deg: u32, mirror: bool) -> &'static str {
    match (deg % 360, mirror) {
        (0, false) => "none",
        (90, false) => "clockwise",
        (180, false) => "rotate-180",
        (270, false) => "counterclockwise",
        (0, true) => "horizontal-flip",
        (90, true) => "upper-left-diagonal",
        (180, true) => "vertical-flip",
        _ => "upper-right-diagonal",
    }
}

/// Mirror axis in the frame's output coordinates. A selfie preview has to be
/// mirrored in the device's upright frame, which after the per-screen
/// rotation means left-right at 0/180 and top-bottom at 90/270.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mirror {
    None,
    Horizontal,
    Vertical,
}

/// Map a normalized point of the displayed upright preview frame back to the
/// normalized coordinates of the raw sensor frame, accounting for the digital
/// zoom crop, the rotation and the preview mirror.
pub fn preview_point_to_raw(cam: &CamInfo, rot: u32, mirror: Mirror, zoom_pct: u32, u: f32, v: f32) -> (f32, f32) {
    let z = (zoom_pct.max(100) as f32) / 100.0;
    let ou = 0.5 + (u.clamp(0.0, 1.0) - 0.5) / z;
    let ov = 0.5 + (v.clamp(0.0, 1.0) - 0.5) / z;
    let (mw, mh) = effective_size(cam);
    let (mw, mh) = (mw as f32, mh as f32);
    let (ow, oh) = ((mw / 2.0).max(1.0), (mh / 2.0).max(1.0));
    let rot = (rot / 90 * 90) % 360;
    let (dw, dh) = if rot == 90 || rot == 270 { (oh, ow) } else { (ow, oh) };
    let ox = (ou.clamp(0.0, 1.0) * dw).min(dw - 1.0);
    let oy = (ov.clamp(0.0, 1.0) * dh).min(dh - 1.0);
    let ux = if mirror == Mirror::Horizontal { dw - 1.0 - ox } else { ox };
    let uy = if mirror == Mirror::Vertical { dh - 1.0 - oy } else { oy };
    let (sx, sy) = match rot {
        90 => (uy, oh - 1.0 - ux),
        180 => (ow - 1.0 - ux, oh - 1.0 - uy),
        270 => (ow - 1.0 - uy, ux),
        _ => (ux, uy),
    };
    (((sx + 0.5) / ow).clamp(0.0, 1.0), ((sy + 0.5) / oh).clamp(0.0, 1.0))
}

/// Turn an RGBA frame `deg` clockwise, then mirror along `mirror`.
/// In small squares: a quarter turn that walks whole lines misses the cache
/// at every pixel, and on a slow CPU that alone held the preview at 4 fps.
pub fn turn(w: u32, h: u32, rgba: Vec<u8>, deg: u32, mirror: Mirror) -> (u32, u32, Vec<u8>) {
    let deg = deg % 360;
    let (sw, sh) = (w as usize, h as usize);
    if (deg == 0 && mirror == Mirror::None) || sw == 0 || sh == 0 || rgba.len() != sw * sh * 4 {
        return (w, h, rgba);
    }
    let (dw, dh) = if deg == 90 || deg == 270 { (sh, sw) } else { (sw, sh) };
    // the source pixel of the top left corner, and the steps from there to
    // the next one on the right and to the one below
    let (iw, ih) = (sw as isize, sh as isize);
    let (mut first, mut right, mut down) = match deg {
        90 => ((ih - 1) * iw, -iw, 1),
        180 => (ih * iw - 1, -1, -iw),
        270 => (iw - 1, iw, -1),
        _ => (0, 1, iw),
    };
    match mirror {
        Mirror::Horizontal => {
            first += right * (dw as isize - 1);
            right = -right;
        }
        Mirror::Vertical => {
            first += down * (dh as isize - 1);
            down = -down;
        }
        Mirror::None => {}
    }
    let mut out = vec![0u8; rgba.len()];
    const B: usize = 16;
    for by in (0..dh).step_by(B) {
        for bx in (0..dw).step_by(B) {
            let ex = (bx + B).min(dw);
            for y in by..(by + B).min(dh) {
                let mut from = first + right * bx as isize + down * y as isize;
                for px in out[(y * dw + bx) * 4..(y * dw + ex) * 4].chunks_exact_mut(4) {
                    let i = from as usize * 4;
                    px.copy_from_slice(&rgba[i..i + 4]);
                    from += right;
                }
            }
        }
    }
    (dw as u32, dh as u32, out)
}

/// ~/Pictures/IMG_20261207_153012.jpg (a _2, _3... when taken in the same second)
pub fn new_path(dir: &str, prefix: &str, ext: &str) -> PathBuf {
    let d = crate::files::home().join(dir);
    let _ = std::fs::create_dir_all(&d);
    let stamp = chrono::Local::now().format("%Y%m%d_%H%M%S").to_string();
    let mut p = d.join(format!("{prefix}_{stamp}.{ext}"));
    let mut n = 2;
    while p.exists() {
        p = d.join(format!("{prefix}_{stamp}_{n}.{ext}"));
        n += 1;
    }
    p
}

/// The newest photo or video the camera saved, for the thumbnail
pub fn latest() -> Option<PathBuf> {
    let mut best: Option<(std::time::SystemTime, PathBuf)> = None;
    for (dir, pre) in [("Pictures", "IMG_"), ("Videos", "VID_")] {
        let Ok(rd) = std::fs::read_dir(crate::files::home().join(dir)) else { continue };
        for e in rd.flatten() {
            if !e.file_name().to_string_lossy().starts_with(pre) {
                continue;
            }
            let Ok(t) = e.metadata().and_then(|m| m.modified()) else { continue };
            if best.as_ref().is_none_or(|(bt, _)| t > *bt) {
                best = Some((t, e.path()));
            }
        }
    }
    best.map(|(_, p)| p)
}

/// The torch/flash LED (white:flash on the G8X), with its top brightness
pub fn torch_led() -> Option<(PathBuf, u32)> {
    let rd = std::fs::read_dir("/sys/class/leds").ok()?;
    for e in rd.flatten() {
        let n = e.file_name().to_string_lossy().to_lowercase();
        if n.contains("flash") || n.contains("torch") {
            let max = std::fs::read_to_string(e.path().join("max_brightness")).ok()?.trim().parse().ok()?;
            return Some((e.path(), max));
        }
    }
    None
}

pub fn set_torch(on: bool) {
    if let Some((p, max)) = torch_led() {
        let _ = std::fs::write(p.join("brightness"), if on { max.to_string() } else { "0".into() });
    }
}

/// The middle of a frame at 16:9 (the sensor gives 4:3): the long side
/// stays, the short one is cut
pub fn crop_16_9(w: u32, h: u32, rgba: Vec<u8>) -> (u32, u32, Vec<u8>) {
    let Some(img) = image::RgbaImage::from_raw(w, h, rgba.clone()) else { return (w, h, rgba) };
    let (nw, nh) = if w >= h { (w, (w * 9 / 16).min(h)) } else { ((h * 9 / 16).min(w), h) };
    if nw == w && nh == h {
        return (w, h, rgba);
    }
    let cut = image::imageops::crop_imm(&img, (w - nw) / 2, (h - nh) / 2, nw, nh).to_image();
    (nw, nh, cut.into_raw())
}

/// Turn a captured RGBA frame upright and save it as JPEG; gives back a
/// small RGBA thumbnail of it
pub fn save_jpeg(w: u32, h: u32, rgba: Vec<u8>, rot: u32, dst: &Path) -> Result<(u32, u32, Vec<u8>), String> {
    let img = image::RgbaImage::from_raw(w, h, rgba).ok_or("bad frame")?;
    let rgb = image::DynamicImage::ImageRgba8(img).to_rgb8();
    let rgb = match rot % 360 {
        90 => image::imageops::rotate90(&rgb),
        180 => image::imageops::rotate180(&rgb),
        270 => image::imageops::rotate270(&rgb),
        _ => rgb,
    };
    let tmp = dst.with_extension("part");
    let f = std::fs::File::create(&tmp).map_err(|e| e.to_string())?;
    let mut wr = std::io::BufWriter::new(f);
    image::codecs::jpeg::JpegEncoder::new_with_quality(&mut wr, 92).encode_image(&rgb).map_err(|e| e.to_string())?;
    drop(wr);
    std::fs::rename(&tmp, dst).map_err(|e| e.to_string())?;
    let t = image::DynamicImage::ImageRgb8(rgb).thumbnail(160, 160).to_rgba8();
    Ok((t.width(), t.height(), t.into_raw()))
}

#[cfg(feature = "native")]
pub use real::{Preview, Rec, Still};

#[cfg(feature = "native")]
mod real {
    use super::{flip_method, tuning, turn, CamInfo, Mirror, Tuning};
    use crate::media;
    use gstreamer as gst;
    use gstreamer::prelude::*;
    use gstreamer_app as gst_app;
    use std::os::fd::AsRawFd;
    use std::path::Path;
    use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};
    use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    /// Software white balance for the front OV8858 (sensor white balance
    /// registers do not apply in the 1632x1224 mode): packed 8.8 fixed point
    /// R/B gains, 1.0 = 0x0100.
    static FRONT_WB: AtomicU64 = AtomicU64::new((256u64 << 16) | 256);

    fn pack_wb(r: f64, b: f64) -> u64 {
        let rq = (r * 256.0).round().clamp(1.0, 65535.0) as u64;
        let bq = (b * 256.0).round().clamp(1.0, 65535.0) as u64;
        (rq << 16) | bq
    }

    fn front_wb() -> (f32, f32) {
        let wb = FRONT_WB.load(Ordering::Relaxed);
        (((wb >> 16) & 0xffff) as f32 / 256.0, (wb & 0xffff) as f32 / 256.0)
    }

    #[derive(Clone, Copy, Debug, PartialEq, Eq)]
    enum BayerPattern {
        Rggb,
        Grbg,
        Gbrg,
        Bggr,
    }

    impl BayerPattern {
        fn from_fourcc(fourcc: u32) -> Option<Self> {
            let fcc = |a: u8, b: u8, c: u8, d: u8| -> u32 {
                (a as u32) | ((b as u32) << 8) | ((c as u32) << 16) | ((d as u32) << 24)
            };
            if fourcc == fcc(b'R', b'G', b'1', b'0') {
                Some(Self::Rggb)
            } else if fourcc == fcc(b'B', b'A', b'1', b'0') {
                Some(Self::Grbg)
            } else if fourcc == fcc(b'G', b'B', b'1', b'0') {
                Some(Self::Gbrg)
            } else if fourcc == fcc(b'B', b'G', b'1', b'0') {
                Some(Self::Bggr)
            } else {
                None
            }
        }

        fn gst_name(self) -> &'static str {
            match self {
                Self::Rggb => "rggb10le",
                Self::Grbg => "grbg10le",
                Self::Gbrg => "gbrg10le",
                Self::Bggr => "bggr10le",
            }
        }

        /// Channel at a pixel: 0 = red, 1 = green, 2 = blue
        fn color(self, x: usize, y: usize) -> u8 {
            let p = (x & 1) | ((y & 1) << 1);
            match (self, p) {
                (Self::Rggb, 0) | (Self::Grbg, 1) | (Self::Gbrg, 2) | (Self::Bggr, 3) => 0,
                (Self::Rggb, 3) | (Self::Grbg, 2) | (Self::Gbrg, 1) | (Self::Bggr, 0) => 2,
                _ => 1,
            }
        }
    }

    fn bayer_pattern(cam: &CamInfo) -> Option<BayerPattern> {
        let dev = cam.dev.as_deref()?;
        let (_, _, pf) = super::v4l2_pix_fmt(Path::new(dev))?;
        BayerPattern::from_fourcc(pf)
    }

    fn make(name: &str) -> Result<gst::Element, String> {
        gst::ElementFactory::make(name).build().map_err(|_| format!("GStreamer element {name} missing"))
    }

    fn source(cam: &CamInfo, _size: Option<(u32, u32)>) -> Result<gst::Element, String> {
        if let Some(dev) = &cam.dev {
            // A bare V4L2 node with finished frames (raw Bayer sensors take
            // the dedicated raw_source/demosaic path above) or an ISP node.
            let desc = format!("v4l2src device={dev} ! videoscale n-threads=4 ! videoconvert n-threads=4");
            return gst::parse::bin_from_description(&desc, true).map(|b| b.upcast()).map_err(|e| format!("camera {dev}: {e}"));
        }
        let src = make("libcamerasrc")?;
        src.set_property("camera-name", &cam.id);
        Ok(src)
    }

    /// Raw Bayer frames straight from the T800 V4L2 capture node: the shell
    /// demosaics and grades them itself, so the preview shows the full sensor
    /// field of view (no 720x540 crop) and colour/gamma/ISO are live controls.
    fn bayer_caps(pat: BayerPattern, w: u32, h: u32) -> gst::Caps {
        gst::Caps::builder("video/x-bayer")
            .field("format", pat.gst_name())
            .field("width", w as i32)
            .field("height", h as i32)
            .build()
    }

    fn raw_source(cam: &CamInfo, pat: BayerPattern, w: u32, h: u32) -> Result<gst::Element, String> {
        let dev = cam.dev.as_deref().ok_or_else(|| "missing capture device".to_string())?;
        let caps = format!("video/x-bayer,format={},width={w},height={h}", pat.gst_name());
        // The trailing queue gives the binary a real element after the caps
        // filter (gst_parse needs an element, not bare caps, at the end).
        let desc = format!("v4l2src device={dev} ! {caps} ! queue");
        gst::parse::bin_from_description(&desc, true).map(|b| b.upcast()).map_err(|e| format!("camera {dev}: {e}"))
    }

    fn sample_bayer(sample: &gst::Sample) -> Option<(u32, u32, Vec<u8>)> {
        let caps = sample.caps()?;
        let s = caps.structure(0)?;
        let w = s.get::<i32>("width").ok()? as u32;
        let h = s.get::<i32>("height").ok()? as u32;
        let buf = sample.buffer()?;
        let map = buf.map_readable().ok()?;
        let len = w as usize * h as usize * 2;
        if w < 2 || h < 2 || map.len() < len {
            return None;
        }
        Some((w, h, map[..len].to_vec()))
    }

    /// Contrast-detection autofocus for the rear DW9714 VCM. It starts at
    /// the current lens position, probes for the focus direction, climbs to
    /// the best contrast and refines around it; no reset to 0, no idle drift.
    struct Focuser {
        front: bool,
        started: bool,
        gen: u32,
        /// 0 idle, 1 anchor/direction probe, 2 coarse climb,
        /// 3 fine scan, 4 micro scan.
        phase: u8,
        /// Current VCM position (persisted between taps: a new tap starts
        /// from where the lens already is instead of snapping back to 0).
        pos: i32,
        dir: i32,
        step: i32,
        anchor_pos: i32,
        anchor_score: u64,
        probe: u8,
        scan_pos: i32,
        scan_end: i32,
        best_pos: i32,
        best_score: u64,
        last_score: u64,
        settle: u8,
    }

    impl Focuser {
        fn new(cam: &super::CamInfo) -> Self {
            Self {
                front: !super::focus_available(cam),
                started: false,
                gen: u32::MAX,
                phase: 0,
                pos: 0,
                dir: 1,
                step: 128,
                anchor_pos: 0,
                anchor_score: 0,
                probe: 0,
                scan_pos: 0,
                scan_end: 0,
                best_pos: 0,
                best_score: 0,
                last_score: 0,
                settle: 0,
            }
        }

        fn move_to(&mut self, cam: &super::CamInfo, pos: i32) {
            self.pos = pos.clamp(0, 1023);
            self.settle = 1;
            super::focus_apply(cam, self.pos as u32);
        }

        fn begin_scan(&mut self, cam: &super::CamInfo, phase: u8, center: i32, radius: i32, step: i32) {
            self.phase = phase;
            self.step = step;
            self.scan_pos = (center - radius).clamp(0, 1023);
            self.scan_end = (center + radius).clamp(0, 1023);
            self.move_to(cam, self.scan_pos);
        }

        fn start_sweep(&mut self, cam: &super::CamInfo) {
            // Keep the current lens position and first probe toward + then
            // -: the focus motor moves smoothly to the subject instead of
            // resetting the whole frame to 0 every tap.
            self.phase = 1;
            self.dir = 1;
            self.step = 128;
            self.probe = 0;
            self.anchor_pos = self.pos;
            self.anchor_score = 0;
            self.best_pos = self.pos;
            self.best_score = 0;
            self.last_score = 0;
            self.move_to(cam, self.pos);
        }

        fn update(&mut self, cam: &super::CamInfo, raw: &[u8], w: u32, h: u32, pat: BayerPattern) {
            if self.front {
                return;
            }
            let _ = pat;
            let gen = super::FOCUS_GEN.load(Ordering::Relaxed);
            if !self.started || self.gen != gen {
                self.started = true;
                self.gen = gen;
                self.start_sweep(cam);
                return;
            }
            if self.settle > 0 {
                self.settle -= 1;
                return;
            }
            let score = raw_sharpness(raw, w, h, super::focus_point());
            match self.phase {
                1 => {
                    // anchor, then +step, then -step if + did not improve
                    if self.probe == 0 {
                        self.anchor_pos = self.pos;
                        self.anchor_score = score;
                        self.best_pos = self.pos;
                        self.best_score = score;
                        self.last_score = score;
                        self.probe = 1;
                        let up = (self.pos + self.step).min(1023);
                        if up > self.pos {
                            self.dir = 1;
                            self.move_to(cam, up);
                        } else {
                            self.probe = 2;
                            let down = (self.pos - self.step).max(0);
                            if down < self.pos {
                                self.dir = -1;
                                self.move_to(cam, down);
                            } else {
                                self.begin_scan(cam, 3, self.best_pos, 96, 24);
                            }
                        }
                    } else if self.probe == 1 {
                        if score > self.anchor_score {
                            self.dir = 1;
                            self.last_score = score;
                            if score > self.best_score {
                                self.best_score = score;
                                self.best_pos = self.pos;
                            }
                            self.phase = 2;
                            let next = self.pos + self.step;
                            if next <= 1023 {
                                self.move_to(cam, next);
                            } else {
                                self.begin_scan(cam, 3, self.best_pos, 96, 24);
                            }
                        } else {
                            self.probe = 2;
                            let down = (self.anchor_pos - self.step).max(0);
                            if down < self.anchor_pos {
                                self.dir = -1;
                                self.move_to(cam, down);
                            } else {
                                self.begin_scan(cam, 3, self.best_pos, 96, 24);
                            }
                        }
                    } else {
                        // evaluated -step; start climbing only if it is
                        // better than the anchor, else anchor is the peak
                        if score > self.anchor_score {
                            if score > self.best_score {
                                self.best_score = score;
                                self.best_pos = self.pos;
                            }
                            self.dir = -1;
                            self.last_score = score;
                            self.phase = 2;
                            let next = self.pos - self.step;
                            if next >= 0 {
                                self.move_to(cam, next);
                            } else {
                                self.begin_scan(cam, 3, self.best_pos, 96, 24);
                            }
                        } else {
                            self.begin_scan(cam, 3, self.best_pos, 96, 24);
                        }
                    }
                }
                2 => {
                    if score > self.best_score {
                        self.best_score = score;
                        self.best_pos = self.pos;
                    }
                    if score >= self.last_score {
                        self.last_score = score;
                        let next = self.pos + self.dir * self.step;
                        if (0..=1023).contains(&next) {
                            self.move_to(cam, next);
                        } else {
                            self.begin_scan(cam, 3, self.best_pos, 96, 24);
                        }
                    } else {
                        // passed the peak: refine around the best coarse point
                        self.begin_scan(cam, 3, self.best_pos, 96, 24);
                    }
                }
                3 | 4 => {
                    if score > self.best_score {
                        self.best_score = score;
                        self.best_pos = self.pos;
                    }
                    let next = self.scan_pos + self.step;
                    if next <= self.scan_end {
                        self.scan_pos = next;
                        self.move_to(cam, next);
                    } else if self.phase == 3 {
                        // finer pass around the best point found so far
                        self.begin_scan(cam, 4, self.best_pos, 24, 8);
                    } else {
                        self.phase = 0;
                        self.move_to(cam, self.best_pos);
                    }
                }
                _ => {}
            }
        }
    }

    /// Contrast score inside the focus rectangle centred on the tapped raw
    /// point (normalized 0..1). Same-colour neighbours (2 px Bayer period)
    /// are compared horizontally and vertically so the score tracks focus,
    /// not the colour pattern of the scene.
    #[inline]
    fn raw_sharpness(raw: &[u8], w: u32, h: u32, point: (f32, f32)) -> u64 {
        let ws = w as usize;
        let hs = h as usize;
        if ws < 16 || hs < 16 || raw.len() < ws * hs * 2 {
            return 0;
        }
        let cx = (point.0.clamp(0.0, 1.0) * ws as f32) as usize;
        let cy = (point.1.clamp(0.0, 1.0) * hs as f32) as usize;
        let half = (ws.min(hs) / 8).max(24);
        let x0 = cx.saturating_sub(half).max(1);
        let x1 = cx.saturating_add(half).min(ws - 1);
        let y0 = cy.saturating_sub(half).max(1);
        let y1 = cy.saturating_add(half).min(hs - 1);
        if x1 <= x0 + 2 || y1 <= y0 + 2 {
            return 0;
        }
        #[inline(always)]
        unsafe fn val(raw: &[u8], idx: usize) -> i32 {
            ((raw.as_ptr().add(idx * 2) as *const u16).read_unaligned() & 0x3ff) as i32
        }
        let mut sum = 0u64;
        let mut y = y0;
        while y < y1 {
            let row = y * ws;
            let mut x = x0;
            while x + 2 < x1 {
                let d = unsafe { val(raw, row + x) - val(raw, row + x + 2) };
                sum += d.unsigned_abs() as u64;
                x += 2;
            }
            y += 2;
        }
        let mut x = x0;
        while x < x1 {
            let mut y = y0;
            while y + 2 < y1 {
                let d = unsafe { val(raw, y * ws + x) - val(raw, (y + 2) * ws + x) };
                sum += d.unsigned_abs() as u64;
                y += 2;
            }
            x += 2;
        }
        sum
    }

    fn raw_appsink<F>(pat: BayerPattern, w: u32, h: u32, on_bayer: F) -> gst_app::AppSink
    where
        F: Fn(u32, u32, &[u8]) + Send + Sync + 'static,
    {
        // The V4L2 queue allocates cacheable non-coherent buffers with vb2
        // cache maintenance (see t800_cam_v4l2.c); copy once into a reusable
        // cached Vec and demosaic/rotate from there.
        let frame_buf = Mutex::new(Vec::<u8>::new());
        let sink = gst_app::AppSink::builder()
            .caps(&bayer_caps(pat, w, h))
            .max_buffers(1)
            .drop(true)
            .sync(false)
            .build();
        sink.set_callbacks(
            gst_app::AppSinkCallbacks::builder()
                .new_sample(move |s| {
                    let sample = s.pull_sample().map_err(|_| gst::FlowError::Eos)?;
                    let caps = sample.caps().ok_or(gst::FlowError::Eos)?;
                    let st = caps.structure(0).ok_or(gst::FlowError::Eos)?;
                    let fw = st.get::<i32>("width").map_err(|_| gst::FlowError::Eos)? as u32;
                    let fh = st.get::<i32>("height").map_err(|_| gst::FlowError::Eos)? as u32;
                    let buf = sample.buffer().ok_or(gst::FlowError::Eos)?;
                    let map = buf.map_readable().map_err(|_| gst::FlowError::Eos)?;
                    let len = fw as usize * fh as usize * 2;
                    if fw >= 2 && fh >= 2 && map.len() >= len {
                        let mut cached = frame_buf.lock().unwrap_or_else(|e| e.into_inner());
                        if cached.len() != len {
                            cached.resize(len, 0);
                        }
                        cached.copy_from_slice(&map[..len]);
                        drop(map);
                        on_bayer(fw, fh, &cached);
                    }
                    Ok(gst::FlowSuccess::Ok)
                })
                .build(),
        );
        sink
    }

    /// One raw10 sample, converted to a normalized linear value through a
    /// 1024-entry table. The IMX214 has a black pedestal of 64, the OV8858
    /// of 16 (its BLC target is 0x10).
    fn lin_lut(black: f32) -> [f32; 1024] {
        let inv = 1.0_f32 / (1023.0 - black);
        let mut t = [0f32; 1024];
        for (i, v) in t.iter_mut().enumerate() {
            *v = ((i as f32 - black) * inv).clamp(0.0, 1.0);
        }
        t
    }

    #[inline(always)]
    fn raw_idx(raw: &[u8], idx: usize) -> usize {
        // SAFETY: callers ensure idx + 1 is within the raw buffer (checked once
        // per frame); unaligned read is explicit and aarch64 is little-endian.
        let v = unsafe { (raw.as_ptr().add(idx * 2) as *const u16).read_unaligned() };
        u16::from_le(v).min(1023) as usize
    }

    /// Per-frame colour grade: tuning gains are resolved once and gamma is a
    /// 1024-entry lookup table, so the per-pixel preview path has no powf.
    struct Grade {
        tr: f32,
        tg: f32,
        tb: f32,
        sat: f32,
        needs_sat: bool,
        lut: [u8; 1024],
    }

    impl Grade {
        fn new(t: &Tuning) -> Self {
            let warm = ((t.temperature - 50.0) / 50.0).clamp(-1.0, 1.0);
            let tint = ((t.tint - 50.0) / 50.0).clamp(-1.0, 1.0);
            let tr = (1.0_f32 + warm * 0.35).clamp(0.5, 2.0);
            let tg = (1.0_f32 - tint * 0.35).clamp(0.5, 2.0);
            let tb = (1.0_f32 - warm * 0.35).clamp(0.5, 2.0);
            let inv = 1.0 / t.gamma.clamp(0.5, 3.5);
            let mut lut = [0u8; 1024];
            for (i, v) in lut.iter_mut().enumerate() {
                *v = (((i as f32) / 1023.0).powf(inv) * 255.0 + 0.5) as u8;
            }
            let sat = (t.saturation / 100.0).clamp(0.0, 2.0);
            Self { tr, tg, tb, sat, needs_sat: (sat - 1.0).abs() > 0.001, lut }
        }

        #[inline(always)]
        fn pixel(&self, r: f32, g: f32, b: f32) -> [u8; 3] {
            let mut r = r * self.tr;
            let mut g = g * self.tg;
            let mut b = b * self.tb;
            if self.needs_sat {
                let lum = 0.299 * r + 0.587 * g + 0.114 * b;
                let k = self.sat - 1.0;
                r += (r - lum) * k;
                g += (g - lum) * k;
                b += (b - lum) * k;
            }
            let enc = |v: f32| -> u8 { self.lut[(v.clamp(0.0, 1.0) * 1023.0) as usize] };
            [enc(r), enc(g), enc(b)]
        }
    }

    /// Precomputed per-channel linear tables for the half-resolution
    /// preview. Values are post-black-level, post-gain and post-WB in 0..65535;
    /// the gamma table maps 0..1023 back to 8-bit display values.
    struct HalfLuts {
        r: [u16; 1024],
        g: [u16; 1024],
        b: [u16; 1024],
        gamma: [u8; 1024],
        needs_sat: bool,
        sat_k: i32,
    }

    impl HalfLuts {
        fn new(black: f32, front: bool, wbr: f32, wbb: f32, t: &Tuning) -> Self {
            let warm = ((t.temperature - 50.0) / 50.0).clamp(-1.0, 1.0);
            let tint = ((t.tint - 50.0) / 50.0).clamp(-1.0, 1.0);
            let tr = (1.0_f32 + warm * 0.35).clamp(0.5, 2.0);
            let tg = (1.0_f32 - tint * 0.35).clamp(0.5, 2.0);
            let tb = (1.0_f32 - warm * 0.35).clamp(0.5, 2.0);
            let gain_r = tr * if front { wbr } else { 1.0 };
            let gain_b = tb * if front { wbb } else { 1.0 };
            let inv = 1.0_f32 / (1023.0 - black);
            let mut r = [0u16; 1024];
            let mut g = [0u16; 1024];
            let mut b = [0u16; 1024];
            for i in 0..1024 {
                let v = ((i as f32 - black) * inv).clamp(0.0, 1.0);
                r[i] = ((v * gain_r).clamp(0.0, 1.0) * 65535.0 + 0.5) as u16;
                g[i] = ((v * tg).clamp(0.0, 1.0) * 65535.0 + 0.5) as u16;
                b[i] = ((v * gain_b).clamp(0.0, 1.0) * 65535.0 + 0.5) as u16;
            }
            let inv_gamma = 1.0 / t.gamma.clamp(0.5, 3.5);
            let mut gamma = [0u8; 1024];
            for (i, out) in gamma.iter_mut().enumerate() {
                *out = (((i as f32 / 1023.0).powf(inv_gamma) * 255.0 + 0.5) as u8).min(255);
            }
            let sat = (t.saturation / 100.0).clamp(0.0, 2.0);
            Self { r, g, b, gamma, needs_sat: (sat - 1.0).abs() > 0.001, sat_k: ((sat - 1.0) * 256.0) as i32 }
        }

        #[inline(always)]
        fn enc(&self, v: i32) -> u8 {
            let v = v.clamp(0, 65535) as usize;
            unsafe { *self.gamma.get_unchecked(v >> 6) }
        }

        #[inline(always)]
        fn rgb(&self, r: u16, g: u16, b: u16) -> [u8; 3] {
            let (mut ri, mut gi, mut bi) = (r as i32, g as i32, b as i32);
            if self.needs_sat {
                let lum = (77 * ri + 150 * gi + 29 * bi) >> 8;
                let k = self.sat_k;
                ri = (ri + (((ri - lum) * k) >> 8)).clamp(0, 65535);
                gi = (gi + (((gi - lum) * k) >> 8)).clamp(0, 65535);
                bi = (bi + (((bi - lum) * k) >> 8)).clamp(0, 65535);
            }
            [self.enc(ri), self.enc(gi), self.enc(bi)]
        }
    }

    fn collect_half_stats(raw: &[u8], ws: usize, ow: usize, oh: usize, pat: BayerPattern, st: &AeStats) {
        let (mut sr, mut sg, mut sb, mut sn) = (0u64, 0u64, 0u64, 0u64);
        let black = 64.0f32;
        let inv = 1.0 / (1023.0 - black);
        let row_step = if oh >= 32 { 8 } else { 1 };
        let col_step = if ow >= 32 { 8 } else { 1 };
        let mut y = 0;
        while y < oh {
            let row = y * 2 * ws;
            let next = row + ws;
            let mut x = 0;
            while x < ow {
                let i = row + x * 2;
                let v00 = ((raw_idx(raw, i) as f32 - black) * inv).clamp(0.0, 1.0);
                let v01 = ((raw_idx(raw, i + 1) as f32 - black) * inv).clamp(0.0, 1.0);
                let v10 = ((raw_idx(raw, next + x * 2) as f32 - black) * inv).clamp(0.0, 1.0);
                let v11 = ((raw_idx(raw, next + x * 2 + 1) as f32 - black) * inv).clamp(0.0, 1.0);
                let (r, g1, g2, b) = match pat {
                    BayerPattern::Rggb => (v00, v01, v10, v11),
                    BayerPattern::Grbg => (v01, v00, v11, v10),
                    BayerPattern::Gbrg => (v10, v00, v11, v01),
                    BayerPattern::Bggr => (v11, v01, v10, v00),
                };
                let g = (g1 + g2) * 0.5;
                sr += (r.clamp(0.0, 1.0) * 255.0) as u64;
                sg += (g.clamp(0.0, 1.0) * 255.0) as u64;
                sb += (b.clamp(0.0, 1.0) * 255.0) as u64;
                sn += 1;
                x += col_step;
            }
            y += row_step;
        }
        if sn > 0 {
            st.add_sums(sr, sg, sb, sn);
        }
    }

    /// Fast preview demosaic at half resolution: every 2x2 sensor cell
    /// (one R, two G, one B) becomes one RGB pixel. The per-channel linear
    /// tables are built once per frame, then all rows are processed in
    /// parallel so the T800 preview keeps up with the sensor.
    fn process_bayer_half(
        raw: &[u8],
        w: u32,
        h: u32,
        pat: BayerPattern,
        front: bool,
        t: &Tuning,
        stats: Option<&AeStats>,
    ) -> Option<(u32, u32, Vec<u8>)> {
        let ws = w as usize;
        let hs = h as usize;
        if ws < 2 || hs < 2 || raw.len() < ws * hs * 2 {
            return None;
        }
        let (ow, oh) = (w / 2, h / 2);
        if ow == 0 || oh == 0 {
            return None;
        }
        let mut out = vec![0u8; ow as usize * oh as usize * 4];
        let black = if front { 16.0 } else { 64.0 };
        let (wbr, wbb) = if front { front_wb() } else { (1.0, 1.0) };
        let luts = HalfLuts::new(black, front, wbr, wbb, t);
        let ow_s = ow as usize;
        let threads = std::thread::available_parallelism().map_or(1, |n| n.get()).min(4).min(oh as usize).max(1);
        let rows_per = (oh as usize + threads - 1) / threads;
        let row_bytes = ow_s * 4;
        let raw_ref = raw;
        let luts_ref = &luts;
        std::thread::scope(|scope| {
            for (band, chunk) in out.chunks_mut(rows_per * row_bytes).enumerate() {
                let y0 = band * rows_per;
                scope.spawn(move || {
                    let rows = chunk.len() / row_bytes;
                    for local_y in 0..rows {
                        let oy = y0 + local_y;
                        let y = oy * 2;
                        let row = y * ws;
                        let next = row + ws;
                        let o_row = local_y * row_bytes;
                        let mut o = o_row;
                        for ox in 0..ow_s {
                            let x = ox * 2;
                            let i = row + x;
                            let r00 = raw_idx(raw_ref, i);
                            let r01 = raw_idx(raw_ref, i + 1);
                            let r10 = raw_idx(raw_ref, next + x);
                            let r11 = raw_idx(raw_ref, next + x + 1);
                            let (rr, g1, g2, bb) = match pat {
                                BayerPattern::Rggb => (r00, r01, r10, r11),
                                BayerPattern::Grbg => (r01, r00, r11, r10),
                                BayerPattern::Gbrg => (r10, r00, r11, r01),
                                BayerPattern::Bggr => (r11, r01, r10, r00),
                            };
                            let r = unsafe { *luts_ref.r.get_unchecked(rr) };
                            let ga = unsafe { *luts_ref.g.get_unchecked(g1) } as u32;
                            let gb = unsafe { *luts_ref.g.get_unchecked(g2) } as u32;
                            let g = ((ga + gb + 1) >> 1) as u16;
                            let b = unsafe { *luts_ref.b.get_unchecked(bb) };
                            let rgb = luts_ref.rgb(r, g, b);
                            unsafe {
                                *chunk.get_unchecked_mut(o) = rgb[0];
                                *chunk.get_unchecked_mut(o + 1) = rgb[1];
                                *chunk.get_unchecked_mut(o + 2) = rgb[2];
                                *chunk.get_unchecked_mut(o + 3) = 255;
                            }
                            o += 4;
                        }
                    }
                });
            }
        });
        if let Some(st) = stats {
            collect_half_stats(raw, ws, ow_s, oh as usize, pat, st);
        }
        Some((ow, oh, out))
    }

    fn saturation_neutral(t: &Tuning) -> bool {
        let sat = (t.saturation / 100.0).clamp(0.0, 2.0);
        (sat - 1.0).abs() <= 0.001
    }

    /// Per-channel 8-bit tables for neutral saturation: black level, white
    /// balance, tuning gains and display gamma collapse into one lookup.
    struct FastLuts {
        r: [u8; 1024],
        g: [u8; 1024],
        b: [u8; 1024],
    }

    impl FastLuts {
        fn new(black: f32, front: bool, wbr: f32, wbb: f32, t: &Tuning) -> Self {
            let warm = ((t.temperature - 50.0) / 50.0).clamp(-1.0, 1.0);
            let tint = ((t.tint - 50.0) / 50.0).clamp(-1.0, 1.0);
            let tr = (1.0_f32 + warm * 0.35).clamp(0.5, 2.0);
            let tg = (1.0_f32 - tint * 0.35).clamp(0.5, 2.0);
            let tb = (1.0_f32 - warm * 0.35).clamp(0.5, 2.0);
            let gain_r = tr * if front { wbr } else { 1.0 };
            let gain_b = tb * if front { wbb } else { 1.0 };
            let inv = 1.0_f32 / (1023.0 - black);
            let inv_gamma = 1.0_f32 / t.gamma.clamp(0.5, 3.5);
            let mut gamma = [0u8; 1024];
            for (i, out) in gamma.iter_mut().enumerate() {
                *out = ((((i as f32 / 1023.0).powf(inv_gamma)) * 255.0) + 0.5) as u8;
            }
            let mut r = [0u8; 1024];
            let mut g = [0u8; 1024];
            let mut b = [0u8; 1024];
            for i in 0..1024 {
                let v = ((i as f32 - black) * inv).clamp(0.0, 1.0);
                let rq = ((v * gain_r).clamp(0.0, 1.0) * 65535.0 + 0.5) as usize;
                let gq = ((v * tg).clamp(0.0, 1.0) * 65535.0 + 0.5) as usize;
                let bq = ((v * gain_b).clamp(0.0, 1.0) * 65535.0 + 0.5) as usize;
                r[i] = gamma[(rq >> 6).min(1023)];
                g[i] = gamma[(gq >> 6).min(1023)];
                b[i] = gamma[(bq >> 6).min(1023)];
            }
            Self { r, g, b }
        }
    }

    #[inline(always)]
    fn map_source(ox: usize, oy: usize, ow: usize, oh: usize, rot: u32, mirror: Mirror) -> (isize, isize) {
        let (dw, dh) = if rot == 90 || rot == 270 { (oh, ow) } else { (ow, oh) };
        let ux = if mirror == Mirror::Horizontal { dw - 1 - ox } else { ox };
        let uy = if mirror == Mirror::Vertical { dh - 1 - oy } else { oy };
        match rot {
            90 => (uy as isize, (oh - 1 - ux) as isize),
            180 => ((ow - 1 - ux) as isize, (oh - 1 - uy) as isize),
            270 => ((ow - 1 - uy) as isize, ux as isize),
            _ => (ux as isize, uy as isize),
        }
    }

    /// Half-resolution demosaic plus rotation (and optional mirror) in one
    /// pass. Output rows are split into bands across threads and written in
    /// contiguous tiles, so the expensive extra RGBA turn pass disappears.
    fn process_bayer_fast_turned(
        raw: &[u8],
        w: u32,
        h: u32,
        pat: BayerPattern,
        front: bool,
        t: &Tuning,
        rot: u32,
        mirror: Mirror,
    ) -> Option<(u32, u32, Vec<u8>)> {
        let ws = w as usize;
        let ow = (w / 2) as usize;
        let oh = (h / 2) as usize;
        if ow == 0 || oh == 0 {
            return None;
        }
        let rot = match rot % 360 {
            90 => 90,
            180 => 180,
            270 => 270,
            _ => 0,
        };
        let (dw, dh) = if rot == 90 || rot == 270 { (oh, ow) } else { (ow, oh) };
        let mut out = vec![0u8; dw * dh * 4];
        let black = if front { 16.0 } else { 64.0 };
        let (wbr, wbb) = if front { front_wb() } else { (1.0, 1.0) };
        let luts = FastLuts::new(black, front, wbr, wbb, t);
        // Source step for one output pixel to the right (affine transform).
        let (sx0, sy0) = map_source(0, 0, ow, oh, rot, mirror);
        let (sx1, sy1) = map_source(1, 0, ow, oh, rot, mirror);
        let step = (sx1 - sx0) * 2 + (sy1 - sy0) * 2 * ws as isize;
        let threads = std::thread::available_parallelism().map_or(1, |n| n.get()).min(4).min(dh).max(1);
        let rows_per = ((dh + threads - 1) / threads + 15) / 16 * 16;
        let row_bytes = dw * 4;
        let luts_ref = &luts;
        std::thread::scope(|scope| {
            for (band, chunk) in out.chunks_mut(rows_per * row_bytes).enumerate() {
                let y0 = band * rows_per;
                scope.spawn(move || {
                    let raw_ptr = raw.as_ptr();
                    let rows = chunk.len() / row_bytes;
                    const BY: usize = 16;
                    const BX: usize = 64;
                    for by in (0..rows).step_by(BY) {
                        let by_end = (by + BY).min(rows);
                        for bx in (0..dw).step_by(BX) {
                            let bx_end = (bx + BX).min(dw);
                            for ly in by..by_end {
                                let oy = y0 + ly;
                                let (sx, sy) = map_source(bx, oy, ow, oh, rot, mirror);
                                let mut off = sy * 2 * ws as isize + sx * 2;
                                let dbase = ly * row_bytes + bx * 4;
                                for lx in 0..(bx_end - bx) {
                                    let p0 = off as usize * 2;
                                    let p1 = (off + ws as isize) as usize * 2;
                                    let w0 = unsafe { (raw_ptr.add(p0) as *const u32).read_unaligned() };
                                    let w1 = unsafe { (raw_ptr.add(p1) as *const u32).read_unaligned() };
                                    let (rr, g1, g2, bb) = match pat {
                                        BayerPattern::Rggb => ((w0 & 0x3ff) as usize, ((w0 >> 16) & 0x3ff) as usize, (w1 & 0x3ff) as usize, ((w1 >> 16) & 0x3ff) as usize),
                                        BayerPattern::Grbg => (((w0 >> 16) & 0x3ff) as usize, (w0 & 0x3ff) as usize, ((w1 >> 16) & 0x3ff) as usize, (w1 & 0x3ff) as usize),
                                        BayerPattern::Gbrg => ((w1 & 0x3ff) as usize, (w0 & 0x3ff) as usize, ((w1 >> 16) & 0x3ff) as usize, ((w0 >> 16) & 0x3ff) as usize),
                                        BayerPattern::Bggr => (((w1 >> 16) & 0x3ff) as usize, ((w0 >> 16) & 0x3ff) as usize, (w1 & 0x3ff) as usize, (w0 & 0x3ff) as usize),
                                    };
                                    let r = unsafe { *luts_ref.r.get_unchecked(rr) };
                                    let ga = unsafe { *luts_ref.g.get_unchecked(g1) } as u32;
                                    let gb = unsafe { *luts_ref.g.get_unchecked(g2) } as u32;
                                    let b = unsafe { *luts_ref.b.get_unchecked(bb) };
                                    let d = dbase + lx * 4;
                                    unsafe {
                                        *chunk.get_unchecked_mut(d) = r;
                                        *chunk.get_unchecked_mut(d + 1) = ((ga + gb + 1) >> 1) as u8;
                                        *chunk.get_unchecked_mut(d + 2) = b;
                                        *chunk.get_unchecked_mut(d + 3) = 255;
                                    }
                                    off += step;
                                }
                            }
                        }
                    }
                });
            }
        });
        Some((dw as u32, dh as u32, out))
    }

    fn mirror_rgba(w: u32, h: u32, rgba: &[u8], mirror: Mirror) -> Vec<u8> {
        let w = w as usize;
        let h = h as usize;
        let mut out = vec![0u8; w * h * 4];
        let needed = w * h * 4;
        if mirror == Mirror::None || rgba.len() < needed {
            let mut out = vec![0u8; needed];
            let n = rgba.len().min(needed);
            out[..n].copy_from_slice(&rgba[..n]);
            return out;
        }
        for y in 0..h {
            let row = y * w * 4;
            let drow = match mirror {
                Mirror::Vertical => (h - 1 - y) * w * 4,
                _ => row,
            };
            for x in 0..w {
                let sx = if mirror == Mirror::Horizontal { w - 1 - x } else { x };
                let s = row + sx * 4;
                let d = drow + x * 4;
                unsafe {
                    let v = (rgba.as_ptr().add(s) as *const u32).read_unaligned();
                    (out.as_mut_ptr().add(d) as *mut u32).write_unaligned(v);
                }
            }
        }
        out
    }

    /// Preview decode used by the raw Bayer path, rotating while demosaicing.
    /// Returns the image already in the requested orientation.
    fn process_bayer_half_turned(
        raw: &[u8],
        w: u32,
        h: u32,
        pat: BayerPattern,
        front: bool,
        t: &Tuning,
        stats: Option<&AeStats>,
        rot: u32,
        mirror: Mirror,
    ) -> Option<(u32, u32, Vec<u8>)> {
        let ws = w as usize;
        let hs = h as usize;
        if ws < 2 || hs < 2 || raw.len() < ws * hs * 2 {
            return None;
        }
        if saturation_neutral(t) {
            let res = process_bayer_fast_turned(raw, w, h, pat, front, t, rot, mirror)?;
            if let Some(st) = stats {
                collect_half_stats(raw, ws, (w / 2) as usize, (h / 2) as usize, pat, st);
            }
            Some(res)
        } else {
            let (ow, oh, data) = process_bayer_half(raw, w, h, pat, front, t, stats)?;
            let (w2, h2, d2) = turn(ow, oh, data, rot, mirror);
            Some((w2, h2, d2))
        }
    }

    /// Full-resolution bilinear demosaic for photos, with the same colour
    /// processing as the preview.
    fn process_bayer_full(
        raw: &[u8],
        w: u32,
        h: u32,
        pat: BayerPattern,
        front: bool,
        t: &Tuning,
    ) -> Option<(u32, u32, Vec<u8>)> {
        let ws = w as usize;
        let hs = h as usize;
        if ws < 2 || hs < 2 || raw.len() < ws * hs * 2 {
            return None;
        }
        let black = if front { 16.0 } else { 64.0 };
        let lin = lin_lut(black);
        let (wbr, wbb) = if front {
            front_wb()
        } else {
            (1.0, 1.0)
        };
        let grade = Grade::new(t);
        let mut out = vec![0u8; ws * hs * 4];
        for y in 0..hs {
            let ym = if y > 0 { y - 1 } else { y + 1 };
            let yp = if y + 1 < hs { y + 1 } else { y - 1 };
            for x in 0..ws {
                let xm = if x > 0 { x - 1 } else { x + 1 };
                let xp = if x + 1 < ws { x + 1 } else { x - 1 };
                let own = lin[raw_idx(raw, y * ws + x)];
                let (mut r, g, mut b) = match pat.color(x, y) {
                    0 => {
                        let g = (lin[raw_idx(raw, y * ws + xm)]
                            + lin[raw_idx(raw, y * ws + xp)]
                            + lin[raw_idx(raw, ym * ws + x)]
                            + lin[raw_idx(raw, yp * ws + x)])
                            * 0.25;
                        let b = (lin[raw_idx(raw, ym * ws + xm)]
                            + lin[raw_idx(raw, ym * ws + xp)]
                            + lin[raw_idx(raw, yp * ws + xm)]
                            + lin[raw_idx(raw, yp * ws + xp)])
                            * 0.25;
                        (own, g, b)
                    }
                    2 => {
                        let g = (lin[raw_idx(raw, y * ws + xm)]
                            + lin[raw_idx(raw, y * ws + xp)]
                            + lin[raw_idx(raw, ym * ws + x)]
                            + lin[raw_idx(raw, yp * ws + x)])
                            * 0.25;
                        let r = (lin[raw_idx(raw, ym * ws + xm)]
                            + lin[raw_idx(raw, ym * ws + xp)]
                            + lin[raw_idx(raw, yp * ws + xm)]
                            + lin[raw_idx(raw, yp * ws + xp)])
                            * 0.25;
                        (r, g, own)
                    }
                    _ => {
                        let h = (lin[raw_idx(raw, y * ws + xm)]
                            + lin[raw_idx(raw, y * ws + xp)])
                            * 0.5;
                        let v = (lin[raw_idx(raw, ym * ws + x)]
                            + lin[raw_idx(raw, yp * ws + x)])
                            * 0.5;
                        if pat.color(xm, y) == 0 {
                            (h, own, v)
                        } else {
                            (v, own, h)
                        }
                    }
                };
                if front {
                    r *= wbr;
                    b *= wbb;
                }
                let rgb = grade.pixel(r, g, b);
                let o = (y * ws + x) * 4;
                out[o] = rgb[0];
                out[o + 1] = rgb[1];
                out[o + 2] = rgb[2];
                out[o + 3] = 255;
            }
        }
        Some((w, h, out))
    }

    /// Per-frame RGB sums from the linear preview frames, consumed by the
    /// auto-exposure/white-balance thread.
    struct AeStats {
        r: AtomicU64,
        g: AtomicU64,
        b: AtomicU64,
        n: AtomicU64,
    }

    impl AeStats {
        fn new() -> Self {
            Self { r: AtomicU64::new(0), g: AtomicU64::new(0), b: AtomicU64::new(0), n: AtomicU64::new(0) }
        }

        fn add_sums(&self, sr: u64, sg: u64, sb: u64, n: u64) {
            self.r.fetch_add(sr, Ordering::Relaxed);
            self.g.fetch_add(sg, Ordering::Relaxed);
            self.b.fetch_add(sb, Ordering::Relaxed);
            self.n.fetch_add(n, Ordering::Relaxed);
        }

        fn take(&self) -> Option<(f64, f64, f64)> {
            let n = self.n.swap(0, Ordering::Relaxed);
            let r = self.r.swap(0, Ordering::Relaxed);
            let g = self.g.swap(0, Ordering::Relaxed);
            let b = self.b.swap(0, Ordering::Relaxed);
            (n > 0).then(|| (r as f64 / n as f64, g as f64 / n as f64, b as f64 / n as f64))
        }
    }

    struct Imx214 {
        file: std::fs::File,
    }

    impl Imx214 {
        fn open(dev: &str, addr: u16) -> std::io::Result<Self> {
            use std::os::fd::AsRawFd;
            let file = std::fs::OpenOptions::new().read(true).write(true).open(dev)?;
            // I2C_SLAVE_FORCE: the IMX214 is already bound to the mainline
            // driver, so plain I2C_SLAVE is refused with EBUSY
            let rc = unsafe { libc::ioctl(file.as_raw_fd(), 0x0706 as _, addr as libc::c_long) };
            if rc != 0 {
                return Err(std::io::Error::last_os_error());
            }
            Ok(Self { file })
        }

        fn write_reg(&mut self, reg: u16, val: u16) -> std::io::Result<()> {
            use std::io::Write;
            let b = [(reg >> 8) as u8, reg as u8, (val >> 8) as u8, val as u8];
            self.file.write_all(&b)
        }
    }

    struct Ov8858 {
        file: std::fs::File,
    }

    impl Ov8858 {
        fn open(dev: &str, addr: u16) -> std::io::Result<Self> {
            use std::os::fd::AsRawFd;
            let file = std::fs::OpenOptions::new().read(true).write(true).open(dev)?;
            // I2C_SLAVE_FORCE: the OV8858 is already bound to the mainline
            // driver, so plain I2C_SLAVE is refused with EBUSY
            let rc = unsafe { libc::ioctl(file.as_raw_fd(), 0x0706 as _, addr as libc::c_long) };
            if rc != 0 {
                return Err(std::io::Error::last_os_error());
            }
            Ok(Self { file })
        }

        fn write_reg8(&mut self, reg: u16, val: u8) -> std::io::Result<()> {
            use std::io::Write;
            let b = [(reg >> 8) as u8, reg as u8, val];
            self.file.write_all(&b)
        }

        fn write_reg16(&mut self, reg: u16, val: u16) -> std::io::Result<()> {
            use std::io::Write;
            let b = [(reg >> 8) as u8, reg as u8, (val >> 8) as u8, val as u8];
            self.file.write_all(&b)
        }
    }

    const AE_MAX_EXPOSURE: u32 = 1960;
    /// OV8858 1632x1224 @ 30fps: VTS 1244, 4 lines exposure margin.
    const OV_MAX_EXPOSURE: u32 = 1232;

    #[derive(Clone, Copy)]
    struct AeState {
        exp: u32,
        gr: f64,
        gg: f64,
        gb: f64,
    }

    static AE_STATE: Mutex<Option<AeState>> = Mutex::new(None);
    static OV_AE_STATE: Mutex<Option<AeState>> = Mutex::new(None);

    fn gain_reg(g: f64) -> u16 {
        (g * 256.0).round().clamp(256.0, 4095.0) as u16
    }

    struct Ae {
        stop: Arc<AtomicBool>,
        handle: Option<std::thread::JoinHandle<()>>,
    }

    impl Drop for Ae {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::Relaxed);
            if let Some(h) = self.handle.take() {
                let _ = h.join();
            }
        }
    }

    fn ov_gain_reg(g: f64) -> u16 {
        // 0x80 = 1x, 0x7ff = 15.99x
        (g * 128.0).round().clamp(128.0, 2047.0) as u16
    }

    fn ov_write_exposure(sensor: &mut Ov8858, exp: u16) -> std::io::Result<()> {
        let v = (exp as u32) << 4;
        sensor.write_reg8(0x3500, ((v >> 16) & 0x0f) as u8)?;
        sensor.write_reg8(0x3501, ((v >> 8) & 0xff) as u8)?;
        sensor.write_reg8(0x3502, (v & 0xf0) as u8)
    }

    /// Auto exposure for the OV8858 front sensor through its I2C bus
    /// (CHEIP_CAMERA_I2C_FRONT, default /dev/i2c-15, address 0x36).
    /// Exposure (0x3500..0x3502) and analogue gain (0x3508/9) control
    /// brightness; grey-world white balance is applied in software
    /// (`FRONT_WB`) to the decoded frames because the sensor WB registers
    /// have no effect in this mode.
    fn start_ae_ov8858() -> Option<(Ae, Arc<AeStats>)> {
        let dev = std::env::var("CHEIP_CAMERA_I2C_FRONT")
            .ok()
            .filter(|v| !v.is_empty())
            .unwrap_or_else(|| "/dev/i2c-15".into());
        let addr = std::env::var("CHEIP_CAMERA_I2C_FRONT_ADDR")
            .ok()
            .and_then(|v| {
                let v = v.trim();
                if let Some(h) = v.strip_prefix("0x") {
                    u16::from_str_radix(h, 16).ok()
                } else {
                    v.parse().ok()
                }
            })
            .unwrap_or(0x36);
        let mut sensor = match Ov8858::open(&dev, addr) {
            Ok(s) => s,
            Err(e) => {
                eprintln!("camera: front sensor I2C {dev}: {e}");
                return None;
            }
        };
        let (exp_q, g_q, wb_r0, wb_b0) = {
            let mut st = OV_AE_STATE.lock().ok()?;
            let s = st.get_or_insert(AeState { exp: OV_MAX_EXPOSURE, gr: 1.0, gg: 1.0, gb: 1.0 });
            let exp_q = s.exp.clamp(1, OV_MAX_EXPOSURE) as u16;
            let g_q = ov_gain_reg(s.gg);
            let gg = g_q as f64 / 128.0;
            let wb_r = s.gr.clamp(0.25, 4.0);
            let wb_b = s.gb.clamp(0.25, 4.0);
            *s = AeState { exp: exp_q as u32, gr: wb_r, gg, gb: wb_b };
            (exp_q, g_q, wb_r, wb_b)
        };
        FRONT_WB.store(pack_wb(wb_r0, wb_b0), Ordering::Relaxed);
        let _ = ov_write_exposure(&mut sensor, exp_q);
        let _ = sensor.write_reg16(0x3508, g_q);
        let stats = Arc::new(AeStats::new());
        let stop = Arc::new(AtomicBool::new(false));
        let stats_t = stats.clone();
        let stop_t = stop.clone();
        let handle = std::thread::spawn(move || {
            let mut exp = exp_q as f64;
            let mut gg = g_q as f64 / 128.0;
            let mut wb_r = wb_r0;
            let mut wb_b = wb_b0;
            let (mut last_exp, mut last_g) = (exp_q, g_q);
            loop {
                for _ in 0..15 {
                    if stop_t.load(Ordering::Relaxed) {
                        return;
                    }
                    std::thread::sleep(Duration::from_millis(10));
                }
                let Some((r, g, b)) = stats_t.take() else { continue };
                if r < 0.01 || g < 0.01 || b < 0.01 {
                    continue;
                }
                // Green is the grey-world reference: the front OV8858 raw
                // output has a green cast and its sensor WB registers do
                // nothing in this mode, so pull R and B to G in software.
                wb_r = (wb_r * (g / r).powf(0.65)).clamp(0.25, 4.0);
                wb_b = (wb_b * (g / b).powf(0.65)).clamp(0.25, 4.0);
                let y = (0.299 * r + 0.587 * g + 0.114 * b).max(0.01);
                let ratio = (65.0 / y).powf(0.55).clamp(0.45, 2.2);
                let iso = tuning().iso;
                if iso > 0 {
                    // Manual ISO: fix the analogue gain and let AE move the
                    // exposure only, like a camera in M mode.
                    gg = (iso as f64 / 100.0).clamp(1.0, 15.99);
                    if ratio > 1.0 {
                        exp = (exp * ratio).min(OV_MAX_EXPOSURE as f64);
                    } else {
                        exp = (exp * ratio).max(1.0);
                    }
                } else if ratio > 1.0 {
                    if exp < OV_MAX_EXPOSURE as f64 - 0.5 {
                        exp = (exp * ratio).min(OV_MAX_EXPOSURE as f64);
                    } else {
                        gg = (gg * ratio).clamp(1.0, 15.99);
                    }
                } else if exp > 1.0 {
                    exp = (exp * ratio).max(1.0);
                } else {
                    gg = (gg * ratio).clamp(1.0, 15.99);
                }
                let exp_q = exp.round().clamp(1.0, OV_MAX_EXPOSURE as f64) as u16;
                let g_q = ov_gain_reg(gg);
                if exp_q != last_exp {
                    let _ = ov_write_exposure(&mut sensor, exp_q);
                    last_exp = exp_q;
                }
                if g_q != last_g {
                    let _ = sensor.write_reg16(0x3508, g_q);
                    last_g = g_q;
                }
                exp = exp_q as f64;
                gg = g_q as f64 / 128.0;
                FRONT_WB.store(pack_wb(wb_r, wb_b), Ordering::Relaxed);
                if let Ok(mut st) = OV_AE_STATE.lock() {
                    *st = Some(AeState { exp: exp_q as u32, gr: wb_r, gg, gb: wb_b });
                }
            }
        });
        Some((Ae { stop, handle: Some(handle) }, stats))
    }

    /// Auto exposure and grey-world white balance for the IMX214 through its
    /// I2C bus (CHEIP_CAMERA_I2C, default address 0x10). The sensor streams
    /// without an ISP, so exposure and the R/G/B digital gains are the only
    /// brightness and colour controls. AeState stores (exp, R/G ratio, gain,
    /// B/G ratio) so ISO can pin the gain while WB stays independent.
    fn start_ae(cam: &CamInfo) -> Option<(Ae, Arc<AeStats>)> {
        if cam.front {
            return start_ae_ov8858();
        }
        let dev = std::env::var("CHEIP_CAMERA_I2C").ok().filter(|v| !v.is_empty())?;
        let addr = std::env::var("CHEIP_CAMERA_I2C_ADDR")
            .ok()
            .and_then(|v| {
                let v = v.trim();
                if let Some(h) = v.strip_prefix("0x") {
                    u16::from_str_radix(h, 16).ok()
                } else {
                    v.parse().ok()
                }
            })
            .unwrap_or(0x10);
        let mut sensor = match Imx214::open(&dev, addr) {
            Ok(s) => s,
            Err(e) => {
                eprintln!("camera: sensor I2C {dev}: {e}");
                return None;
            }
        };
        let (exp_q, g_q, r_q, b_q, wr0, wb0) = {
            let mut st = AE_STATE.lock().ok()?;
            let s = st.get_or_insert(AeState { exp: AE_MAX_EXPOSURE, gr: 1.0, gg: 1.0, gb: 1.0 });
            let exp_q = s.exp.clamp(1, AE_MAX_EXPOSURE) as u16;
            let g_q = gain_reg(s.gg);
            let wr = s.gr.clamp(0.125, 8.0);
            let wb = s.gb.clamp(0.125, 8.0);
            let r_q = gain_reg((s.gg * wr).clamp(1.0, 15.99));
            let b_q = gain_reg((s.gg * wb).clamp(1.0, 15.99));
            *s = AeState { exp: exp_q as u32, gr: wr, gg: g_q as f64 / 256.0, gb: wb };
            (exp_q, g_q, r_q, b_q, wr, wb)
        };
        for (reg, val) in [(0x0204u16, 0u16), (0x0202, exp_q), (0x020e, g_q), (0x0214, g_q), (0x0210, r_q), (0x0212, b_q)] {
            if let Err(e) = sensor.write_reg(reg, val) {
                eprintln!("camera: sensor write {reg:#06x}: {e}");
            }
        }
        let stats = Arc::new(AeStats::new());
        let stop = Arc::new(AtomicBool::new(false));
        let stats_t = stats.clone();
        let stop_t = stop.clone();
        let handle = std::thread::spawn(move || {
            let mut exp = exp_q as f64;
            let mut gg = g_q as f64 / 256.0;
            let mut wr = wr0;
            let mut wb = wb0;
            let (mut last_exp, mut last_g, mut last_r, mut last_b) = (exp_q, g_q, r_q, b_q);
            loop {
                for _ in 0..15 {
                    if stop_t.load(Ordering::Relaxed) {
                        return;
                    }
                    std::thread::sleep(Duration::from_millis(10));
                }
                let Some((r, g, b)) = stats_t.take() else { continue };
                if r < 0.01 || g < 0.01 || b < 0.01 {
                    continue;
                }
                // White balance relative to green; also works when the
                // sensor's gains include the manual ISO gain.
                wr = (wr * (g / r).powf(0.65)).clamp(0.125, 8.0);
                wb = (wb * (g / b).powf(0.65)).clamp(0.125, 8.0);
                let y = (0.299 * r + 0.587 * g + 0.114 * b).max(0.01);
                let ratio = (65.0 / y).powf(0.55).clamp(0.45, 2.2);
                let iso = tuning().iso;
                if iso > 0 {
                    gg = (iso as f64 / 100.0).clamp(1.0, 15.99);
                    if ratio > 1.0 {
                        exp = (exp * ratio).min(AE_MAX_EXPOSURE as f64);
                    } else {
                        exp = (exp * ratio).max(1.0);
                    }
                } else if ratio > 1.0 {
                    if exp < AE_MAX_EXPOSURE as f64 - 0.5 {
                        exp = (exp * ratio).min(AE_MAX_EXPOSURE as f64);
                    } else {
                        gg = (gg * ratio).clamp(1.0, 15.99);
                    }
                } else if exp > 1.0 {
                    exp = (exp * ratio).max(1.0);
                } else {
                    gg = (gg * ratio).clamp(1.0, 15.99);
                }
                let exp_q = exp.round().clamp(1.0, AE_MAX_EXPOSURE as f64) as u16;
                let g_q = gain_reg(gg);
                let r_q = gain_reg((gg * wr).clamp(1.0, 15.99));
                let b_q = gain_reg((gg * wb).clamp(1.0, 15.99));
                if exp_q != last_exp {
                    let _ = sensor.write_reg(0x0202, exp_q);
                    last_exp = exp_q;
                }
                if g_q != last_g {
                    let _ = sensor.write_reg(0x020e, g_q);
                    let _ = sensor.write_reg(0x0214, g_q);
                    last_g = g_q;
                }
                if r_q != last_r {
                    let _ = sensor.write_reg(0x0210, r_q);
                    last_r = r_q;
                }
                if b_q != last_b {
                    let _ = sensor.write_reg(0x0212, b_q);
                    last_b = b_q;
                }
                exp = exp_q as f64;
                gg = g_q as f64 / 256.0;
                if let Ok(mut st) = AE_STATE.lock() {
                    *st = Some(AeState { exp: exp_q as u32, gr: wr, gg, gb: wb });
                }
            }
        });
        Some((Ae { stop, handle: Some(handle) }, stats))
    }

    type RecSender = Arc<Mutex<Option<std::sync::mpsc::SyncSender<Arc<Vec<u8>>>>>>;

    struct RawFrame(Arc<Vec<u8>>);
    impl AsRef<[u8]> for RawFrame {
        fn as_ref(&self) -> &[u8] {
            self.0.as_slice()
        }
    }

    const VENC_DIR: &str = "/usr/lib/fplus-t800-venc";

    fn hw_venc_available() -> bool {
        const FILES: [&str; 20] = [
            "linker", "t800-venc-enc", "libc.so", "libm.so", "libdl.so",
            "libc++.so", "libvcodecdrv.so", "libvcodec_utility.so",
            "libvcodec_oal.so", "libmp4enc_sa.ca7.so", "libvp8dec_sa.ca7.so",
            "libvc1dec_sa.ca7.so", "libcutils.so", "liblog.so", "libbwc.so",
            "libmtk_drvb.so", "libpowerhalwrap_vendor.so",
            "libmtkperf_client_vendor.so", "libion.so", "libion_mtk.so",
        ];
        Path::new("/dev/Vcodec").exists() && FILES.iter().all(|f| Path::new(VENC_DIR).join(f).exists())
    }

    /// H.264 level 4.1: at most 8192 macroblocks (1920x1088, 1088x1920,
    /// 1632x1224, ...). The MT6771 VENC rejects larger frames.
    fn hw_venc_supports(w: u32, h: u32) -> bool {
        if w < 16 || h < 16 || (w & 1) != 0 || (h & 1) != 0 {
            return false;
        }
        let bw = (w + 15) & !15;
        let bh = (h + 15) & !15;
        (bw / 16) * (bh / 16) <= 8192
    }

    fn recording_fps(w: u32, h: u32) -> u32 {
        let (a, b) = if w >= h { (w, h) } else { (h, w) };
        match (a, b) {
            (960, 540) => 60,
            (1632, 1224) => 15,
            _ => 30,
        }
    }

    fn frame_duration(fps: u32) -> gst::ClockTime {
        gst::ClockTime::from_nseconds(1_000_000_000u64 / fps.max(1) as u64)
    }

    fn poll_fd(fd: i32, events: libc::c_short, deadline: Instant) -> std::io::Result<()> {
        loop {
            let now = Instant::now();
            if now >= deadline {
                return Err(std::io::Error::new(std::io::ErrorKind::TimedOut, "t800-venc pipe timeout"));
            }
            let remain = deadline.duration_since(now).as_millis().min(i32::MAX as u128) as i32;
            let mut pfd = libc::pollfd { fd, events, revents: 0 };
            // SAFETY: pfd is valid for the duration of the call.
            let r = unsafe { libc::poll(&mut pfd, 1, remain.max(1)) };
            if r < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(e);
            }
            if r > 0 {
                return Ok(());
            }
        }
    }

    fn read_exact_deadline(fd: i32, buf: &mut [u8], timeout_ms: u64) -> std::io::Result<()> {
        let deadline = Instant::now() + Duration::from_millis(timeout_ms);
        let mut off = 0;
        while off < buf.len() {
            poll_fd(fd, libc::POLLIN, deadline)?;
            // SAFETY: buf[off..] is writable and its length is passed to read.
            let n = unsafe { libc::read(fd, buf[off..].as_mut_ptr() as *mut libc::c_void, buf.len() - off) };
            if n < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(e);
            }
            if n == 0 {
                return Err(std::io::Error::new(std::io::ErrorKind::UnexpectedEof, "t800-venc helper closed"));
            }
            off += n as usize;
        }
        Ok(())
    }

    fn write_all_deadline(fd: i32, buf: &[u8], timeout_ms: u64) -> std::io::Result<()> {
        let deadline = Instant::now() + Duration::from_millis(timeout_ms);
        let mut off = 0;
        while off < buf.len() {
            poll_fd(fd, libc::POLLOUT, deadline)?;
            // SAFETY: buf[off..] is readable and its length is passed to write.
            let n = unsafe { libc::write(fd, buf[off..].as_ptr() as *const libc::c_void, buf.len() - off) };
            if n < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() == std::io::ErrorKind::Interrupted {
                    continue;
                }
                return Err(e);
            }
            if n == 0 {
                return Err(std::io::Error::new(std::io::ErrorKind::WriteZero, "t800-venc short write"));
            }
            off += n as usize;
        }
        Ok(())
    }

    fn wait_child_status_timeout(child: &mut Child, ms: u64) -> Option<std::process::ExitStatus> {
        let deadline = Instant::now() + Duration::from_millis(ms);
        loop {
            match child.try_wait() {
                Ok(Some(status)) => return Some(status),
                Ok(None) => {}
                Err(_) => return None,
            }
            if Instant::now() >= deadline {
                return None;
            }
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn sample_i420(sample: &gst::Sample) -> Option<(u32, u32, Vec<u8>)> {
        use gstreamer_video::VideoFrameExt;
        let info = gstreamer_video::VideoInfo::from_caps(sample.caps()?).ok()?;
        let frame = gstreamer_video::VideoFrameRef::from_buffer_ref_readable(sample.buffer()?, &info).ok()?;
        let w = info.width() as usize;
        let h = info.height() as usize;
        if w < 2 || h < 2 || (w & 1) != 0 || (h & 1) != 0 {
            return None;
        }
        let mut out = Vec::with_capacity(w * h * 3 / 2);
        for plane in 0..3 {
            let (pw, ph) = if plane == 0 { (w, h) } else { (w / 2, h / 2) };
            let (map, stride) = (frame.plane_data(plane).ok()?, frame.plane_stride()[plane as usize] as usize);
            if stride < pw {
                return None;
            }
            for y in 0..ph {
                let start = y * stride;
                out.extend_from_slice(map.get(start..start + pw)?);
            }
        }
        Some((w as u32, h as u32, out))
    }

    struct EncFrame {
        data: Vec<u8>,
        pts: gst::ClockTime,
        duration: gst::ClockTime,
    }

    struct HwEncState {
        enc_tx: Arc<Mutex<Option<std::sync::mpsc::SyncSender<EncFrame>>>>,
        enc_thread: Option<std::thread::JoinHandle<()>>,
        err: Arc<Mutex<Option<String>>>,
    }

    /// Kills the helper if recording setup fails before the encoder thread
    /// takes ownership of the process.
    struct ChildGuard(Option<Child>);
    impl Drop for ChildGuard {
        fn drop(&mut self) {
            if let Some(mut child) = self.0.take() {
                let _ = child.kill();
                let _ = child.wait();
            }
        }
    }

    struct RawRec {
        pipe: gst::Pipeline,
        conv_pipe: Option<gst::Pipeline>,
        tx: RecSender,
        thread: Option<std::thread::JoinHandle<()>>,
        hw: Option<HwEncState>,
        done: bool,
    }

    impl RawRec {
        fn error(&self) -> Option<String> {
            if let Some(hw) = &self.hw {
                if let Ok(g) = hw.err.lock() {
                    if let Some(e) = g.as_ref() {
                        return Some(e.clone());
                    }
                }
            }
            for pipe in std::iter::once(&self.pipe).chain(self.conv_pipe.iter()) {
                let Some(bus) = pipe.bus() else { continue };
                while let Some(msg) = bus.pop() {
                    if let gst::MessageView::Error(e) = msg.view() {
                        return Some(format!("{} ({})", e.error(), e.debug().map(|d| d.to_string()).unwrap_or_default()));
                    }
                }
            }
            None
        }

        fn stop(&mut self) {
            if self.done {
                return;
            }
            self.done = true;
            if let Ok(mut g) = self.tx.lock() {
                g.take();
            }
            if let Some(h) = self.thread.take() {
                let _ = h.join();
            }
            if let Some(conv) = self.conv_pipe.take() {
                if let Some(bus) = conv.bus() {
                    let _ = bus.timed_pop_filtered(gst::ClockTime::from_seconds(3), &[gst::MessageType::Eos, gst::MessageType::Error]);
                }
                let _ = conv.set_state(gst::State::Null);
            }
            if let Some(mut hw) = self.hw.take() {
                if let Ok(mut g) = hw.enc_tx.lock() {
                    g.take();
                }
                if let Some(t) = hw.enc_thread.take() {
                    let _ = t.join();
                }
            }
            // the video branch ended on its appsrc EOS; end the whole pipeline
            // too, otherwise a live audio branch keeps mp4mux from writing moov
            self.pipe.send_event(gst::event::Eos::new());
            if let Some(bus) = self.pipe.bus() {
                let _ = bus.timed_pop_filtered(gst::ClockTime::from_seconds(5), &[gst::MessageType::Eos, gst::MessageType::Error]);
            }
            let _ = self.pipe.set_state(gst::State::Null);
        }
    }

    impl Drop for RawRec {
        fn drop(&mut self) {
            self.stop();
        }
    }

    fn spawn_rgba_pump(src: gst_app::AppSrc, rx: std::sync::mpsc::Receiver<Arc<Vec<u8>>>, duration: gst::ClockTime) -> std::thread::JoinHandle<()> {
        let start = Instant::now();
        std::thread::spawn(move || {
            while let Ok(data) = rx.recv() {
                let pts = start.elapsed().as_nanos().min(u64::MAX as u128) as u64;
                let mut buf = gst::Buffer::from_slice(RawFrame(data));
                if let Some(b) = buf.get_mut() {
                    b.set_pts(gst::ClockTime::from_nseconds(pts));
                    b.set_duration(duration);
                }
                if src.push_buffer(buf).is_err() {
                    break;
                }
            }
            let _ = src.end_of_stream();
        })
    }

    fn add_audio_branch(pipe: &gst::Pipeline, mux: &gst::Element) -> Result<(), String> {
        let asrc = make("alsasrc")?;
        let aconv = make("audioconvert")?;
        let ares = make("audioresample")?;
        let acaps = make("capsfilter")?;
        acaps.set_property("caps", gst::Caps::builder("audio/x-raw").field("rate", 48000i32).field("channels", 1i32).build());
        let aq = make("queue")?;
        let aenc = make("fdkaacenc").or_else(|_| make("avenc_aac"))?;
        pipe.add_many([&asrc, &aconv, &ares, &acaps, &aq, &aenc]).map_err(|e| e.to_string())?;
        gst::Element::link_many([&asrc, &aconv, &ares, &acaps, &aq, &aenc, mux]).map_err(|e| e.to_string())?;
        Ok(())
    }

    /// Hardware H.264 recording: RGBA frames go through videoconvert to a
    /// fixed I420 appsink, the 32-bit helper encodes them with the MT6771
    /// VENC and the resulting Annex-B frames are pushed to a second appsrc
    /// that feeds h264parse/mp4mux (and the audio branch).  The helper
    /// handshake is a bounded preflight (up to 3 s on a hung helper) before
    /// the pipelines start, so init failures cleanly fall back to software.
    fn start_raw_recorder_hw(r: &super::Rec, w: u32, h: u32) -> Result<RawRec, String> {
        let fps = recording_fps(w, h);
        let bitrate = 6_000_000u32;
        let duration = frame_duration(fps);
        let child = Command::new(Path::new(VENC_DIR).join("linker"))
            .arg(Path::new(VENC_DIR).join("t800-venc-enc"))
            .arg(w.to_string())
            .arg(h.to_string())
            .arg(fps.to_string())
            .arg(bitrate.to_string())
            .env("LD_LIBRARY_PATH", VENC_DIR)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::inherit())
            .spawn()
            .map_err(|e| format!("t800-venc spawn: {e}"))?;
        let mut guard = ChildGuard(Some(child));
        let (stdin, stdout) = {
            let child = guard.0.as_mut().ok_or("t800-venc: no child")?;
            let stdin = child.stdin.take().ok_or("t800-venc: no stdin")?;
            let stdout = child.stdout.take().ok_or("t800-venc: no stdout")?;
            (stdin, stdout)
        };

        // Wait for the helper's init handshake before starting any pipeline
        // or opening the audio device: a bounded preflight keeps normal
        // startup fast while letting init failures fall back to software
        // without opening the same output/audio path twice.
        let mut magic = [0u8; 4];
        if let Err(e) = read_exact_deadline(stdout.as_raw_fd(), &mut magic, 3000) {
            return Err(format!("t800-venc init: {e}"));
        }
        if &magic != b"VEN1" {
            return Err("t800-venc init failed".into());
        }

        // Mux pipeline: hardware H.264 + optional AAC into MP4.
        let mux_pipe = gst::Pipeline::new();
        let h264_caps = gst::Caps::builder("video/x-h264").field("stream-format", "byte-stream").field("alignment", "au").build();
        let hsrc = gst_app::AppSrc::builder().format(gst::Format::Time).caps(&h264_caps).build();
        let parse = make("h264parse")?;
        let mux = make("mp4mux")?;
        let file = make("filesink")?;
        file.set_property("location", r.path.to_string_lossy().to_string());
        mux_pipe.add_many([hsrc.upcast_ref::<gst::Element>(), &parse, &mux, &file]).map_err(|e| e.to_string())?;
        gst::Element::link_many([hsrc.upcast_ref::<gst::Element>(), &parse, &mux]).map_err(|e| e.to_string())?;
        mux.link(&file).map_err(|e| e.to_string())?;
        if r.audio {
            add_audio_branch(&mux_pipe, &mux)?;
        }

        // Conversion pipeline: RGBA from the preview -> I420 -> appsink.
        let conv_pipe = gst::Pipeline::new();
        let caps = gst::Caps::builder("video/x-raw").field("format", "RGBA").field("width", w as i32).field("height", h as i32).build();
        let src_el = gst_app::AppSrc::builder().format(gst::Format::Time).caps(&caps).build();
        src_el.set_property("max-buffers", 3u64);
        src_el.set_property_from_str("leaky-type", "downstream");
        let src = src_el.clone();
        let q1 = make("queue")?;
        q1.set_property_from_str("leaky", "downstream");
        q1.set_property("max-size-buffers", 2u32);
        let conv = make("videoconvert")?;
        if conv.find_property("n-threads").is_some() {
            conv.set_property("n-threads", 4u32);
        }
        let i420 = make("capsfilter")?;
        i420.set_property("caps", gst::Caps::builder("video/x-raw").field("format", "I420").build());
        let q2 = make("queue")?;
        q2.set_property_from_str("leaky", "downstream");
        q2.set_property("max-size-buffers", 2u32);
        let sink = gst_app::AppSink::builder()
            .caps(&gst::Caps::builder("video/x-raw").field("format", "I420").build())
            .max_buffers(1)
            .drop(true)
            .sync(false)
            .build();
        let (enc_tx0, enc_rx) = std::sync::mpsc::sync_channel::<EncFrame>(2);
        let enc_tx = Arc::new(Mutex::new(Some(enc_tx0)));
        let enc_tx_cb = enc_tx.clone();
        let rec_start = Instant::now();
        sink.set_callbacks(
            gst_app::AppSinkCallbacks::builder()
                .new_sample(move |s| {
                    let sample = s.pull_sample().map_err(|_| gst::FlowError::Eos)?;
                    if let Some((sw, sh, data)) = sample_i420(&sample) {
                        if sw == w && sh == h {
                            let buf = sample.buffer();
                            let pts = buf.and_then(|b| b.pts()).unwrap_or_else(|| {
                                gst::ClockTime::from_nseconds(rec_start.elapsed().as_nanos().min(u64::MAX as u128) as u64)
                            });
                            let dur = buf.and_then(|b| b.duration()).unwrap_or(duration);
                            if let Ok(g) = enc_tx_cb.lock() {
                                if let Some(tx) = g.as_ref() {
                                    let _ = tx.try_send(EncFrame { data, pts, duration: dur });
                                }
                            }
                        }
                    }
                    Ok(gst::FlowSuccess::Ok)
                })
                .build(),
        );
        conv_pipe.add_many([src_el.upcast_ref::<gst::Element>(), &q1, &conv, &i420, &q2, sink.upcast_ref()]).map_err(|e| e.to_string())?;
        gst::Element::link_many([src_el.upcast_ref::<gst::Element>(), &q1, &conv, &i420, &q2, sink.upcast_ref()]).map_err(|e| e.to_string())?;

        // Start both pipelines only after everything is linked; on failure
        // stop the first pipeline before returning so the software fallback
        // never opens the same path/audio device twice.
        mux_pipe.set_state(gst::State::Playing).map_err(|e| format!("recording did not start: {e}"))?;
        if let Err(e) = conv_pipe.set_state(gst::State::Playing) {
            let _ = mux_pipe.set_state(gst::State::Null);
            return Err(format!("recording did not start: {e}"));
        }

        let err: Arc<Mutex<Option<String>>> = Arc::new(Mutex::new(None));
        let enc_err = err.clone();
        let child = guard.0.take().ok_or("t800-venc: no child")?;
        let hsrc_thr = hsrc.clone();
        let enc_thread = std::thread::spawn(move || {
            let mut child: Child = child;
            let mut stdin: ChildStdin = stdin;
            let mut stdout: ChildStdout = stdout;
            let in_fd = stdin.as_raw_fd();
            let out_fd = stdout.as_raw_fd();
            let record_err = |msg: String| {
                if let Ok(mut g) = enc_err.lock() {
                    if g.is_none() {
                        *g = Some(msg);
                    }
                }
            };
            eprintln!("camera: hardware VENC {}x{}@{}", w, h, fps);
            let mut failed = false;
            for frame in enc_rx {
                if let Err(e) = write_all_deadline(in_fd, &frame.data, 2000) {
                    record_err(format!("t800-venc write: {e}"));
                    failed = true;
                    break;
                }
                let mut lb = [0u8; 4];
                if let Err(e) = read_exact_deadline(out_fd, &mut lb, 2000) {
                    record_err(format!("t800-venc read: {e}"));
                    failed = true;
                    break;
                }
                let len = u32::from_le_bytes(lb) as usize;
                if len == 0 {
                    continue;
                }
                if len > 4 * 1024 * 1024 {
                    record_err(format!("t800-venc invalid frame size {len}"));
                    failed = true;
                    break;
                }
                let mut data = vec![0u8; len];
                if let Err(e) = read_exact_deadline(out_fd, &mut data, 2000) {
                    record_err(format!("t800-venc read: {e}"));
                    failed = true;
                    break;
                }
                let mut buf = gst::Buffer::from_slice(data);
                if let Some(b) = buf.get_mut() {
                    b.set_pts(frame.pts);
                    b.set_duration(frame.duration);
                }
                if hsrc_thr.push_buffer(buf).is_err() {
                    record_err("t800-venc mux push failed".into());
                    failed = true;
                    break;
                }
            }
            drop(stdin);
            drop(stdout);
            match wait_child_status_timeout(&mut child, if failed { 200 } else { 1000 }) {
                Some(status) => {
                    if !status.success() && !failed {
                        record_err(format!("t800-venc exited: {status}"));
                    }
                }
                None => {
                    let _ = child.kill();
                    let _ = child.wait();
                    if !failed {
                        record_err("t800-venc did not exit".into());
                    }
                }
            }
            let _ = hsrc_thr.end_of_stream();
        });

        let (tx, rx) = std::sync::mpsc::sync_channel::<Arc<Vec<u8>>>(2);
        let thread = spawn_rgba_pump(src, rx, duration);
        Ok(RawRec {
            pipe: mux_pipe,
            conv_pipe: Some(conv_pipe),
            tx: Arc::new(Mutex::new(Some(tx))),
            thread: Some(thread),
            hw: Some(HwEncState { enc_tx, enc_thread: Some(enc_thread), err }),
            done: false,
        })
    }

    /// Software fallback, used when the hardware encoder is unavailable or
    /// the frame is larger than the VENC's H.264 level 4.1 limit.
    fn start_raw_recorder_sw(r: &super::Rec, w: u32, h: u32) -> Result<RawRec, String> {
        let duration = frame_duration(recording_fps(w, h));
        let pipe = gst::Pipeline::new();
        let caps = gst::Caps::builder("video/x-raw").field("format", "RGBA").field("width", w as i32).field("height", h as i32).build();
        let src_el = gst_app::AppSrc::builder().format(gst::Format::Time).caps(&caps).build();
        src_el.set_property("max-buffers", 3u64);
        src_el.set_property_from_str("leaky-type", "downstream");
        let src = src_el.clone();
        let q1 = make("queue")?;
        q1.set_property_from_str("leaky", "downstream");
        q1.set_property("max-size-buffers", 2u32);
        let conv = make("videoconvert")?;
        if conv.find_property("n-threads").is_some() {
            conv.set_property("n-threads", 4u32);
        }
        let i420 = make("capsfilter")?;
        i420.set_property("caps", gst::Caps::builder("video/x-raw").field("format", "I420").build());
        let q2 = make("queue")?;
        q2.set_property("max-size-time", 2_000_000_000u64);
        q2.set_property("max-size-buffers", 0u32);
        q2.set_property("max-size-bytes", 0u32);
        let enc = make("openh264enc")?;
        enc.set_property("bitrate", 6_000_000u32);
        enc.set_property_from_str("complexity", "low");
        let cores = std::thread::available_parallelism().map_or(1, |n| n.get()).min(4);
        if enc.find_property("multi-thread").is_some() {
            enc.set_property("multi-thread", cores as u32);
        }
        if enc.find_property("slice-mode").is_some() {
            enc.set_property_from_str("slice-mode", "auto");
        }
        if enc.find_property("usage-type").is_some() {
            enc.set_property_from_str("usage-type", "camera");
        }
        if enc.find_property("background-detection").is_some() {
            enc.set_property("background-detection", false);
        }
        if enc.find_property("adaptive-quantization").is_some() {
            enc.set_property("adaptive-quantization", false);
        }
        if enc.find_property("gop-size").is_some() {
            enc.set_property("gop-size", 30u32);
        }
        let parse = make("h264parse")?;
        let mux = make("mp4mux")?;
        let file = make("filesink")?;
        file.set_property("location", r.path.to_string_lossy().to_string());
        pipe.add_many([src_el.upcast_ref::<gst::Element>(), &q1, &conv, &i420, &q2, &enc, &parse, &mux, &file]).map_err(|e| e.to_string())?;
        gst::Element::link_many([src_el.upcast_ref::<gst::Element>(), &q1, &conv, &i420, &q2, &enc, &parse, &mux]).map_err(|e| e.to_string())?;
        mux.link(&file).map_err(|e| e.to_string())?;
        if r.audio {
            add_audio_branch(&pipe, &mux)?;
        }
        pipe.set_state(gst::State::Playing).map_err(|e| format!("recording did not start: {e}"))?;
        let (tx, rx) = std::sync::mpsc::sync_channel::<Arc<Vec<u8>>>(2);
        let thread = spawn_rgba_pump(src, rx, duration);
        Ok(RawRec { pipe, conv_pipe: None, tx: Arc::new(Mutex::new(Some(tx))), thread: Some(thread), hw: None, done: false })
    }

    /// Recording of the decoded, already upright RGBA frames from the raw
    /// Bayer preview pipeline (shared with the viewfinder by Arc, so the
    /// callback does not copy the frame). Video is never mirrored.
    fn start_raw_recorder(r: &super::Rec, w: u32, h: u32) -> Result<RawRec, String> {
        if hw_venc_available() && hw_venc_supports(w, h) {
            match start_raw_recorder_hw(r, w, h) {
                Ok(rec) => return Ok(rec),
                Err(e) => eprintln!("camera: hardware VENC unavailable ({e}), falling back to software"),
            }
        }
        start_raw_recorder_sw(r, w, h)
    }

    fn rgba_caps(w: u32, h: u32) -> gst::Caps {
        gst::Caps::builder("video/x-raw").field("format", "RGBA").field("width", w as i32).field("height", h as i32).build()
    }

    /// Frames may have room to spare at the end of their lines. Unless told so, libcamerasrc
    /// copies every frame first, and never frees the three it copies into (libcamera 0.8):
    /// each 13 MP photo kept 155 MB
    fn takes_padding(sink: gst_app::AppSink) -> gst_app::AppSink {
        if let Some(pad) = sink.static_pad("sink") {
            pad.add_probe(gst::PadProbeType::QUERY_DOWNSTREAM, |_, info| match info.query_mut().map(|q| q.view_mut()) {
                Some(gst::QueryViewMut::Allocation(q)) => {
                    q.add_allocation_meta::<gstreamer_video::VideoMeta>(None);
                    gst::PadProbeReturn::Handled
                }
                _ => gst::PadProbeReturn::Ok,
            });
        }
        sink
    }

    fn appsink<F>(on_frame: F) -> gst_app::AppSink
    where
        F: Fn(u32, u32, Vec<u8>) + Send + Sync + 'static,
    {
        let sink = gst_app::AppSink::builder()
            .caps(&gst::Caps::builder("video/x-raw").field("format", "RGBA").build())
            .max_buffers(1)
            .drop(true)
            .sync(false)
            .build();
        sink.set_callbacks(
            gst_app::AppSinkCallbacks::builder()
                .new_sample(move |s| {
                    let sample = s.pull_sample().map_err(|_| gst::FlowError::Eos)?;
                    if let Some((w, h, data)) = media::sample_rgba(&sample) {
                        on_frame(w, h, data);
                    }
                    Ok(gst::FlowSuccess::Ok)
                })
                .build(),
        );
        takes_padding(sink)
    }

    /// The running camera: preview only, or preview and recording
    pub struct Preview {
        pipe: gst::Pipeline,
        pub recording: bool,
        started: Instant,
        ae: Option<Ae>,
        raw_rec: Option<RawRec>,
    }

    pub struct Rec<'a> {
        pub path: &'a Path,
        /// Degrees clockwise for the file
        pub rot: u32,
        pub audio: bool,
    }

    impl Preview {
        /// `rot` clockwise and `mirror` for the screen; with `rec`, the file
        /// gets its own turned (never mirrored) copy of the frames
        pub fn start<F>(cam: &CamInfo, rot: u32, mirror: Mirror, rec: Option<Rec>, on_frame: F) -> Result<Self, String>
        where
            F: Fn(u32, u32, std::sync::Arc<Vec<u8>>) + Send + Sync + 'static,
        {
            let rot = rot % 360;
            if !media::gst_ready() {
                return Err("GStreamer not available".into());
            }
            let pipe = gst::Pipeline::new();
            let recording = rec.is_some();

            // Raw Bayer capture node (T800 sensors): take the whole sensor
            // frame and demosaic/grade it here, full field of view.
            if let Some(pat) = bayer_pattern(cam) {
                let (mw, mh) = super::effective_size(cam);
                let (ow, oh) = (mw / 2, mh / 2);
                let (ae, ae_stats) = match start_ae(cam) {
                    Some((a, s)) => (Some(a), Some(s)),
                    None => (None, None),
                };
                let mut raw_rec = None;
                let mut rec_tx: Option<RecSender> = None;
                if recording {
                    let (rec_w, rec_h) = if rot == 90 || rot == 270 { (oh, ow) } else { (ow, oh) };
                    let rr = start_raw_recorder(rec.as_ref().unwrap(), rec_w, rec_h)?;
                    rec_tx = Some(rr.tx.clone());
                    raw_rec = Some(rr);
                }
                let front = cam.front;
                let focus_cam = cam.clone();
                let focuser = Arc::new(Mutex::new(Focuser::new(&focus_cam)));
                let sink = raw_appsink(pat, mw, mh, move |w, h, raw| {
                    if let Ok(mut f) = focuser.lock() {
                        f.update(&focus_cam, raw, w, h, pat);
                    }
                    let t = super::tuning();
                    // While recording the frame stays unmirrored for the file;
                    // the preview mirrors a copy only for the front camera.
                    let preview_mirror = if recording { Mirror::None } else { mirror };
                    let Some((fw, fh, frame)) =
                        process_bayer_half_turned(raw, w, h, pat, front, &t, ae_stats.as_deref(), rot, preview_mirror)
                    else {
                        return;
                    };
                    let frame = Arc::new(frame);
                    if let Some(tx) = &rec_tx {
                        if let Ok(g) = tx.lock() {
                            if let Some(ch) = g.as_ref() {
                                let _ = ch.try_send(frame.clone());
                            }
                        }
                    }
                    let preview = if recording && mirror != Mirror::None { Arc::new(mirror_rgba(fw, fh, &frame, mirror)) } else { frame };
                    let zoom = super::zoom();
                    let (zw, zh, zdata) = if zoom > 100 {
                        let (a, b, c) = super::apply_zoom_rgba(fw, fh, (*preview).clone(), zoom);
                        (a, b, Arc::new(c))
                    } else {
                        (fw, fh, preview)
                    };
                    on_frame(zw, zh, zdata)
                });
                let src = raw_source(cam, pat, mw, mh)?;
                let caps = make("capsfilter")?;
                caps.set_property("caps", bayer_caps(pat, mw, mh));
                pipe.add_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
                gst::Element::link_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
                pipe.set_state(gst::State::Playing).map_err(|e| format!("camera did not start: {e}"))?;
                return Ok(Preview { pipe, recording, started: Instant::now(), ae, raw_rec });
            }

            // Everything else: libcamera / an ISP node, already RGBA after
            // scaling and conversion.
            let src = source(cam, None)?;
            let caps = make("capsfilter")?;
            // a CHEIP_CAMERA_DEV node is scaled by its own pipeline
            let (w, h) = if cam.dev.is_some() { (1280, 960) } else { super::preview_size(cam.max) };
            caps.set_property("caps", rgba_caps(w, h));
            let sink = appsink(move |w, h, data| {
                let (w, h, data) = turn(w, h, data, rot, mirror);
                let (zw, zh, zdata) = super::apply_zoom_rgba(w, h, data, super::zoom());
                on_frame(zw, zh, Arc::new(zdata))
            });
            pipe.add_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            if let Some(r) = rec {
                let tee = make("tee")?;
                let q1 = make("queue")?;
                q1.set_property_from_str("leaky", "downstream");
                q1.set_property("max-size-buffers", 2u32);
                let q2 = make("queue")?;
                q2.set_property("max-size-time", 2_000_000_000u64);
                q2.set_property("max-size-buffers", 0u32);
                q2.set_property("max-size-bytes", 0u32);
                let vflip = make("videoflip")?;
                vflip.set_property_from_str("method", flip_method(r.rot, false));
                let conv = make("videoconvert")?;
                if conv.find_property("n-threads").is_some() {
                    conv.set_property("n-threads", 4u32);
                }
                let i420 = make("capsfilter")?;
                i420.set_property("caps", gst::Caps::builder("video/x-raw").field("format", "I420").build());
                let q_enc = make("queue")?;
                q_enc.set_property("max-size-time", 2_000_000_000u64);
                q_enc.set_property("max-size-buffers", 0u32);
                q_enc.set_property("max-size-bytes", 0u32);
                let enc = make("openh264enc")?;
                enc.set_property("bitrate", 6_000_000u32);
                enc.set_property_from_str("complexity", "low");
                let cores = std::thread::available_parallelism().map_or(1, |n| n.get()).min(4);
                if enc.find_property("multi-thread").is_some() {
                    enc.set_property("multi-thread", cores as u32);
                }
                if enc.find_property("slice-mode").is_some() {
                    enc.set_property_from_str("slice-mode", "auto");
                }
                if enc.find_property("usage-type").is_some() {
                    enc.set_property_from_str("usage-type", "camera");
                }
                if enc.find_property("background-detection").is_some() {
                    enc.set_property("background-detection", false);
                }
                if enc.find_property("adaptive-quantization").is_some() {
                    enc.set_property("adaptive-quantization", false);
                }
                if enc.find_property("gop-size").is_some() {
                    enc.set_property("gop-size", 30u32);
                }
                let parse = make("h264parse")?;
                let mux = make("mp4mux")?;
                let file = make("filesink")?;
                file.set_property("location", r.path.to_string_lossy().to_string());
                pipe.add_many([&tee, &q1, &q2, &vflip, &conv, &i420, &q_enc, &enc, &parse, &mux, &file]).map_err(|e| e.to_string())?;
                gst::Element::link_many([&src, &caps, &tee]).map_err(|e| e.to_string())?;
                gst::Element::link_many([&tee, &q1, sink.upcast_ref()]).map_err(|e| e.to_string())?;
                // turned after the conversion: videoflip is several times
                // faster on I420 planes than on RGBA
                gst::Element::link_many([&tee, &q2, &conv, &i420, &vflip, &q_enc, &enc, &parse, &mux]).map_err(|e| e.to_string())?;
                mux.link(&file).map_err(|e| e.to_string())?;
                if r.audio {
                    let asrc = make("alsasrc")?;
                    let aconv = make("audioconvert")?;
                    let ares = make("audioresample")?;
                    let acaps = make("capsfilter")?;
                    acaps.set_property("caps", gst::Caps::builder("audio/x-raw").field("rate", 48000i32).field("channels", 1i32).build());
                    let aq = make("queue")?;
                    let aenc = make("fdkaacenc").or_else(|_| make("avenc_aac"))?;
                    pipe.add_many([&asrc, &aconv, &ares, &acaps, &aq, &aenc]).map_err(|e| e.to_string())?;
                    gst::Element::link_many([&asrc, &aconv, &ares, &acaps, &aq, &aenc, &mux]).map_err(|e| e.to_string())?;
                }
            } else {
                gst::Element::link_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            }
            pipe.set_state(gst::State::Playing).map_err(|e| format!("camera did not start: {e}"))?;
            Ok(Preview { pipe, recording, started: Instant::now(), ae: None, raw_rec: None })
        }

        pub fn elapsed(&self) -> Duration {
            self.started.elapsed()
        }

        /// The first error on the bus, if any
        pub fn error(&self) -> Option<String> {
            for pipe in std::iter::once(&self.pipe) {
                let Some(bus) = pipe.bus() else { continue };
                while let Some(msg) = bus.pop() {
                    if let gst::MessageView::Error(e) = msg.view() {
                        return Some(format!("{} ({})", e.error(), e.debug().map(|d| d.to_string()).unwrap_or_default()));
                    }
                }
            }
            self.raw_rec.as_ref().and_then(|r| r.error())
        }

        /// End the file cleanly (the muxer writes its index on EOS), then stop
        pub fn finish(mut self) {
            if let Some(mut r) = self.raw_rec.take() {
                r.stop();
            } else if self.recording {
                self.pipe.send_event(gst::event::Eos::new());
                if let Some(bus) = self.pipe.bus() {
                    let _ = bus.timed_pop_filtered(gst::ClockTime::from_seconds(5), &[gst::MessageType::Eos, gst::MessageType::Error]);
                }
            }
            let _ = self.pipe.set_state(gst::State::Null);
        }
    }

    impl Drop for Preview {
        fn drop(&mut self) {
            let _ = self.pipe.set_state(gst::State::Null);
        }
    }

    /// One full-size frame, after `settle` frames for the exposure
    pub struct Still;

    impl Still {
        /// `light` turns the torch/flash on after the first sensor frame
        /// (turning it on before stream start faults the shared camera rails).
        pub fn grab(cam: &CamInfo, settle: u32, light: bool) -> Result<(u32, u32, Vec<u8>), String> {
            if !media::gst_ready() {
                return Err("GStreamer not available".into());
            }
            let light = light && !cam.front;
            let (mw, mh) = if super::capture_size().is_some() { super::effective_size(cam) } else if cam.max.0 > 0 { cam.max } else { (1280, 960) };
            if let Some(pat) = bayer_pattern(cam) {
                // raw Bayer: demosaic the full resolution ourselves so the
                // photo has the same colour and gamma as the viewfinder
                return Self::grab_bayer(cam, pat, mw & !1, mh & !1, settle.min(2), light);
            }
            if cam.dev.is_some() {
                // a camera with its own ISP gives its full size as it is
                return Self::try_size(cam, mw, mh, settle, light);
            }
            // the software ISP leaves a few columns out at the edge: try the
            // sensor's size less 8, then smaller steps
            let mut last_err = String::new();
            for (w, h) in [((mw - 8) & !3, mh & !1), ((mw - 16) & !3, (mh - 8) & !1), (mw / 2 & !3, mh / 2 & !1)] {
                match Self::try_size(cam, w, h, settle, light) {
                    Ok(f) => return Ok(f),
                    Err(e) => last_err = e,
                }
            }
            Err(last_err)
        }

        fn grab_bayer(cam: &CamInfo, pat: BayerPattern, w: u32, h: u32, settle: u32, light: bool) -> Result<(u32, u32, Vec<u8>), String> {
            let pipe = gst::Pipeline::new();
            let src = raw_source(cam, pat, w, h)?;
            let caps = make("capsfilter")?;
            caps.set_property("caps", bayer_caps(pat, w, h));
            let sink = gst_app::AppSink::builder()
                .caps(&bayer_caps(pat, w, h))
                .max_buffers(2)
                .drop(true)
                .sync(false)
                .build();
            pipe.add_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            gst::Element::link_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            let stop = |p: &gst::Pipeline| {
                let _ = p.set_state(gst::State::Null);
                if light {
                    super::set_torch(false);
                }
            };
            if pipe.set_state(gst::State::Playing).is_err() {
                stop(&pipe);
                return Err(format!("{w}x{h}: did not start"));
            }
            let t0 = Instant::now();
            let mut n = 0;
            let mut got = None;
            let mut lit = false;
            while t0.elapsed() < Duration::from_secs(4) {
                if let Some(bus) = pipe.bus() {
                    while let Some(msg) = bus.pop() {
                        if let gst::MessageView::Error(e) = msg.view() {
                            stop(&pipe);
                            return Err(format!("{w}x{h}: {}", e.error()));
                        }
                    }
                }
                if let Some(s) = sink.try_pull_sample(gst::ClockTime::from_mseconds(200)) {
                    if light && !lit {
                        super::set_torch(true);
                        lit = true;
                        n = 0;
                        // this frame was exposed before the light came on
                        continue;
                    }
                    n += 1;
                    got = Some(s);
                    if n > settle {
                        break;
                    }
                }
            }
            let sampled = got.as_ref().and_then(sample_bayer);
            // the pipeline and the LED are done before the full demosaic
            stop(&pipe);
            let frame = sampled.and_then(|(fw, fh, raw)| {
                process_bayer_full(&raw, fw, fh, pat, cam.front, &super::tuning())
            });
            frame.ok_or_else(|| format!("{w}x{h}: no frame"))
        }

        fn try_size(cam: &CamInfo, w: u32, h: u32, settle: u32, light: bool) -> Result<(u32, u32, Vec<u8>), String> {
            let pipe = gst::Pipeline::new();
            let src = source(cam, None)?;
            let caps = make("capsfilter")?;
            caps.set_property("caps", rgba_caps(w, h));
            let sink = takes_padding(gst_app::AppSink::builder().max_buffers(1).drop(true).sync(false).build());
            pipe.add_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            gst::Element::link_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            let stop = |p: &gst::Pipeline| {
                let _ = p.set_state(gst::State::Null);
                if light {
                    super::set_torch(false);
                }
            };
            if pipe.set_state(gst::State::Playing).is_err() {
                stop(&pipe);
                return Err(format!("{w}x{h}: did not start"));
            }
            let t0 = Instant::now();
            let mut n = 0;
            let mut lit = false;
            let mut got = None;
            while t0.elapsed() < Duration::from_secs(4) {
                if let Some(bus) = pipe.bus() {
                    while let Some(msg) = bus.pop() {
                        if let gst::MessageView::Error(e) = msg.view() {
                            stop(&pipe);
                            return Err(format!("{w}x{h}: {}", e.error()));
                        }
                    }
                }
                if let Some(s) = sink.try_pull_sample(gst::ClockTime::from_mseconds(200)) {
                    if light && !lit {
                        super::set_torch(true);
                        lit = true;
                        n = 0;
                    }
                    n += 1;
                    got = Some(s);
                    if n > settle {
                        break;
                    }
                }
            }
            let frame = got.as_ref().and_then(media::sample_rgba);
            stop(&pipe);
            frame.ok_or_else(|| format!("{w}x{h}: no frame"))
        }
    }
    #[cfg(test)]
    mod raw_tests {
        use super::*;

        fn raw_from_pattern(pat: BayerPattern, w: u32, h: u32, val: [u16; 3]) -> Vec<u8> {
            let mut raw = vec![0u8; w as usize * h as usize * 2];
            for y in 0..h as usize {
                for x in 0..w as usize {
                    let v = val[pat.color(x, y) as usize];
                    let i = (y * w as usize + x) * 2;
                    raw[i..i + 2].copy_from_slice(&v.to_le_bytes());
                }
            }
            raw
        }

        #[test]
        fn half_demosaic_handles_all_bayer_patterns() {
            for pat in [BayerPattern::Rggb, BayerPattern::Grbg, BayerPattern::Gbrg, BayerPattern::Bggr] {
                let raw = raw_from_pattern(pat, 4, 4, [1023, 1023, 64]);
                let (w, h, out) = process_bayer_half(&raw, 4, 4, pat, false, &Tuning::default(), None).unwrap();
                assert_eq!((w, h), (2, 2));
                assert_eq!(&out[0..4], &[255, 255, 0, 255], "{pat:?}");
            }
        }

        #[test]
        fn full_demosaic_matches_preview_colour_at_edges_and_center() {
            for pat in [BayerPattern::Rggb, BayerPattern::Grbg, BayerPattern::Gbrg, BayerPattern::Bggr] {
                let raw = raw_from_pattern(pat, 6, 4, [1023, 1023, 64]);
                let (w, h, out) = process_bayer_full(&raw, 6, 4, pat, false, &Tuning::default()).unwrap();
                assert_eq!((w, h), (6, 4));
                for px in out.chunks_exact(4) {
                    assert_eq!(px, &[255, 255, 0, 255], "{pat:?}");
                }
            }
        }

        #[test]
        fn demosaic_rejects_short_buffers() {
            assert!(process_bayer_half(&[0u8; 8], 4, 4, BayerPattern::Rggb, false, &Tuning::default(), None).is_none());
            assert!(process_bayer_full(&[0u8; 8], 4, 4, BayerPattern::Rggb, false, &Tuning::default()).is_none());
        }

        #[test]
        fn mirror_axes_and_short_buffers() {
            // output (0,0) maps through vertical mirror to the bottom-left
            // source pixel, horizontal mirror to the top-right source pixel.
            assert_eq!(map_source(0, 0, 4, 2, 0, Mirror::Horizontal), (3, 0));
            assert_eq!(map_source(0, 0, 4, 2, 0, Mirror::Vertical), (0, 1));
            // front landscape: M_y R_180 source == M_x source
            assert_eq!(map_source(0, 0, 4, 2, 180, Mirror::Vertical), (3, 0));
            assert_eq!(mirror_rgba(2, 2, &[1, 2, 3], Mirror::Horizontal), vec![0u8; 16]);
            assert_eq!(mirror_rgba(2, 2, &[1, 2, 3], Mirror::None).len(), 16);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{turn, turned, Mirror, preview_size};
    use image::imageops::{flip_horizontal, flip_vertical, rotate180, rotate270, rotate90};

    #[test]
    fn a_device_can_turn_its_cameras() {
        // the Pixel 3a XL: rear 90 and front 270, both upside down (#265)
        assert_eq!((turned(90, 180), turned(270, 180)), (270, 90));
        assert_eq!((turned(90, 0), turned(0, 450)), (90, 90));
    }

    #[test]
    fn a_small_sensor_gets_a_small_preview() {
        assert_eq!(preview_size((0, 0)), (1280, 960));
        assert_eq!(preview_size((4032, 3024)), (1280, 960));
        // as wide as the preview, so the edge columns are still missing
        assert_eq!(preview_size((1280, 960)), (1272, 960));
        // a VGA sensor
        assert_eq!(preview_size((640, 480)), (632, 480));
    }

    #[test]
    fn turn_matches_the_image_crate() {
        // sizes that do not fill the last square
        for (w, h) in [(37u32, 21u32), (16, 48), (1, 5)] {
            let src = image::RgbaImage::from_fn(w, h, |x, y| image::Rgba([x as u8, y as u8, (x * y) as u8, 255]));
            for deg in [0, 90, 180, 270] {
                for mirror in [Mirror::None, Mirror::Horizontal, Mirror::Vertical] {
                    let want = match deg {
                        90 => rotate90(&src),
                        180 => rotate180(&src),
                        270 => rotate270(&src),
                        _ => src.clone(),
                    };
                    let want = match mirror {
                        Mirror::None => want,
                        Mirror::Horizontal => flip_horizontal(&want),
                        Mirror::Vertical => flip_vertical(&want),
                    };
                    let (gw, gh, got) = turn(w, h, src.clone().into_raw(), deg, mirror);
                    assert_eq!((gw, gh), want.dimensions(), "{w}x{h} {deg} {mirror:?}");
                    assert_eq!(got, want.into_raw(), "{w}x{h} {deg} {mirror:?}");
                }
            }
        }
    }

    #[test]
    fn turn_leaves_a_bad_frame_alone() {
        assert_eq!(turn(4, 4, vec![1, 2, 3], 90, Mirror::None), (4, 4, vec![1, 2, 3]));
    }

    #[test]
    fn tuning_clamps_and_restores_defaults() {
        let d = super::Tuning::default();
        super::set_tuning(super::Tuning { temperature: 150.0, tint: -20.0, saturation: 250.0, gamma: 9.0, iso: 40 });
        let t = super::tuning();
        assert_eq!((t.temperature, t.tint, t.saturation, t.gamma, t.iso), (100.0, 0.0, 200.0, 3.5, 100));
        super::set_tuning(d);
        assert_eq!(super::tuning(), d);
    }

    #[test]
    fn preview_tap_maps_back_to_sensor_point() {
        let cam = super::CamInfo {
            id: String::new(),
            front: false,
            rotation: 90,
            model: String::new(),
            max: (1920, 1080),
            dev: None,
            focus_dev: None,
        };
        let (u, v) = super::preview_point_to_raw(&cam, 90, super::Mirror::None, 100, 0.5, 0.5);
        assert!((u - 0.5).abs() < 0.01 && (v - 0.5).abs() < 0.01, "{u} {v}");
        let (u, v) = super::preview_point_to_raw(&cam, 90, super::Mirror::None, 100, 0.0, 0.0);
        assert!(u < 0.02 && v > 0.97, "{u} {v}");
    }

    #[test]
    fn apply_zoom_rgba_noop_and_center_crop() {
        let mut src = Vec::with_capacity(8 * 8 * 4);
        for y in 0..8u8 {
            for x in 0..8u8 {
                src.extend_from_slice(&[x, y, 0, 255]);
            }
        }
        assert_eq!(super::apply_zoom_rgba(8, 8, src.clone(), 100), (8, 8, src.clone()));
        let (zw, zh, cropped) = super::apply_zoom_rgba(8, 8, src, 200);
        assert_eq!((zw, zh), (4, 4));
        // Top-left pixel of 4x4 center crop from 8x8 is (x=2, y=2)
        assert_eq!(&cropped[0..4], &[2, 2, 0, 255]);
        // Bottom-right pixel of 4x4 center crop from 8x8 is (x=5, y=5)
        let last = (4 * 4 - 1) * 4;
        assert_eq!(&cropped[last..last + 4], &[5, 5, 0, 255]);
    }
}
