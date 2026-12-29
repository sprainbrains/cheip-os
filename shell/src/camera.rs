//! Camera: libcamera through GStreamer (libcamerasrc). The phone's sensors
//! come from the device tree (each one says where it faces and how it is
//! turned on the board), the picture is turned upright here before it goes
//! to the interface, to the photo or to the video file.
//!
//! Preview: 1280x960 frames, turned, to an appsink in RGBA.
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
        let max = max_size(&Path::new("/dev").join(&name)).unwrap_or((0, 0));
        out.push(CamInfo { id, front: orient == 0, rotation: read_u32(&node.join("rotation")).unwrap_or(0) % 360, model, max, dev: None });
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
                out.push(CamInfo { id: dev.clone(), front, rotation, model, max, dev: Some(dev) });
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

/// GStreamer bayer2rgb format name for a V4L2 Bayer fourcc.
fn bayer_format(fourcc: u32) -> Option<&'static str> {
    let fcc = |a: u8, b: u8, c: u8, d: u8| -> u32 {
        (a as u32) | ((b as u32) << 8) | ((c as u32) << 16) | ((d as u32) << 24)
    };
    if fourcc == fcc(b'R', b'G', b'1', b'0') {
        Some("rggb10le")
    } else if fourcc == fcc(b'B', b'A', b'1', b'0') {
        Some("grbg10le")
    } else if fourcc == fcc(b'G', b'B', b'1', b'0') {
        Some("gbrg10le")
    } else if fourcc == fcc(b'B', b'G', b'1', b'0') {
        Some("bggr10le")
    } else {
        None
    }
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

/// Turn an RGBA frame `deg` clockwise, then mirror it left-right if asked.
/// In small squares: a quarter turn that walks whole lines misses the cache
/// at every pixel, and on a slow CPU that alone held the preview at 4 fps.
pub fn turn(w: u32, h: u32, rgba: Vec<u8>, deg: u32, mirror: bool) -> (u32, u32, Vec<u8>) {
    let deg = deg % 360;
    let (sw, sh) = (w as usize, h as usize);
    if (deg == 0 && !mirror) || sw == 0 || sh == 0 || rgba.len() != sw * sh * 4 {
        return (w, h, rgba);
    }
    let (dw, dh) = if deg == 90 || deg == 270 { (sh, sw) } else { (sw, sh) };
    // the source pixel of the top left corner, and the steps from there to
    // the next one on the right and to the one below
    let (iw, ih) = (sw as isize, sh as isize);
    let (mut first, mut right, down) = match deg {
        90 => ((ih - 1) * iw, -iw, 1),
        180 => (ih * iw - 1, -1, -iw),
        270 => (iw - 1, iw, -1),
        _ => (0, 1, iw),
    };
    if mirror {
        first += right * (dw as isize - 1);
        right = -right;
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
    use super::{flip_method, turn, CamInfo};
    use crate::media;
    use gstreamer as gst;
    use gstreamer::prelude::*;
    use gstreamer_app as gst_app;
    use std::path::Path;
    use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
    use std::sync::{Arc, Mutex};
    use std::time::{Duration, Instant};

    /// Black level of the IMX214 RAW10 output for the 8-bit RGBA frames
    /// `bayer2rgb` produces (10-bit code 64 -> 16 in 8 bits).
    const BAYER_BLACK: f32 = 16.0;

    fn bayer_lut() -> &'static [u8; 256] {
        use std::sync::OnceLock;
        static LUT: OnceLock<[u8; 256]> = OnceLock::new();
        LUT.get_or_init(|| {
            let mut t = [0u8; 256];
            for (i, v) in t.iter_mut().enumerate() {
                let x = ((i as f32 - BAYER_BLACK) / (255.0 - BAYER_BLACK)).max(0.0);
                *v = ((x.powf(1.0 / 2.2) * 255.0) + 0.5).min(255.0) as u8;
            }
            t
        })
    }

    /// Software white balance for the front OV8858 (sensor white balance
    /// registers do not apply in the 1632x1224 mode): packed little-endian
    /// 8.8 fixed point R/B gains, 1.0 = 0x0100.
    static FRONT_WB: AtomicU64 = AtomicU64::new((256u64 << 16) | 256);

    fn pack_wb(r: f64, b: f64) -> u64 {
        let rq = (r * 256.0).round().clamp(1.0, 65535.0) as u64;
        let bq = (b * 256.0).round().clamp(1.0, 65535.0) as u64;
        (rq << 16) | bq
    }

    /// Apply the current software white balance gains for the front OV8858
    /// to a linear RGBA frame (before the AE statistics and the gamma LUT,
    /// so the grey-world loop sees the balanced frame and converges).
    fn apply_front_wb(data: &mut [u8]) {
        let wb = FRONT_WB.load(Ordering::Relaxed);
        let rg = ((wb >> 16) & 0xffff) as f32 / 256.0;
        let bg = (wb & 0xffff) as f32 / 256.0;
        for px in data.chunks_exact_mut(4) {
            px[0] = (px[0] as f32 * rg).min(255.0) as u8;
            px[2] = (px[2] as f32 * bg).min(255.0) as u8;
        }
    }

    /// Remove the sensor black pedestal and encode the linear raw frame for
    /// the display (the GStreamer pipeline has no ISP gamma table).
    fn apply_bayer_lut(data: &mut [u8]) {
        let lut = bayer_lut();
        for px in data.chunks_exact_mut(4) {
            px[0] = lut[px[0] as usize];
            px[1] = lut[px[1] as usize];
            px[2] = lut[px[2] as usize];
        }
    }

    fn env_size(name: &str) -> Option<(u32, u32)> {
        let v = std::env::var(name).ok()?;
        let s = v.trim();
        let i = s.find(|c: char| c == 'x' || c == 'X')?;
        let w: u32 = s[..i].trim().parse().ok()?;
        let h: u32 = s[i + 1..].trim().parse().ok()?;
        (w >= 16 && h >= 16 && w % 2 == 0 && h % 2 == 0).then_some((w, h))
    }

    fn raw_bayer(cam: &CamInfo) -> Option<&'static str> {
        let dev = cam.dev.as_deref()?;
        let (_, _, pf) = super::v4l2_pix_fmt(Path::new(dev))?;
        super::bayer_format(pf)
    }

    fn make(name: &str) -> Result<gst::Element, String> {
        gst::ElementFactory::make(name).build().map_err(|_| format!("GStreamer element {name} missing"))
    }

    fn source(cam: &CamInfo, size: Option<(u32, u32)>) -> Result<gst::Element, String> {
        if let Some(dev) = &cam.dev {
            // A bare V4L2 node: raw Bayer sensors need demosaicing first;
            // finished formats go straight to scaling/conversion.
            let desc = match super::v4l2_pix_fmt(Path::new(dev)).and_then(|(_, _, pf)| super::bayer_format(pf)) {
                Some(fmt) => {
                    let caps = match size {
                        Some((w, h)) => format!("video/x-bayer,format={fmt},width={w},height={h}"),
                        None => format!("video/x-bayer,format={fmt}"),
                    };
                    format!(
                        "v4l2src device={dev} ! {caps} ! bayer2rgb ! videoscale n-threads=4 ! videoconvert n-threads=4"
                    )
                }
                None => format!("v4l2src device={dev} ! videoscale n-threads=4 ! videoconvert n-threads=4"),
            };
            return gst::parse::bin_from_description(&desc, true).map(|b| b.upcast()).map_err(|e| format!("camera {dev}: {e}"));
        }
        let src = make("libcamerasrc")?;
        src.set_property("camera-name", &cam.id);
        Ok(src)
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

        fn add(&self, data: &[u8], w: usize, h: usize) {
            let stride = w * 4;
            if w < 4 || h < 4 || data.len() < stride * h {
                return;
            }
            let (mut sr, mut sg, mut sb, mut n) = (0u64, 0u64, 0u64, 0u64);
            for y in (0..h).step_by(4) {
                let row = &data[y * stride..(y + 1) * stride];
                for x in (0..w).step_by(4) {
                    let i = x * 4;
                    sr += row[i] as u64;
                    sg += row[i + 1] as u64;
                    sb += row[i + 2] as u64;
                    n += 1;
                }
            }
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
                let m = (r + g + b) / 3.0;
                if m > 1.0 {
                    let (sr, sg, sb) = ((m / r).max(0.01), (m / g).max(0.01), (m / b).max(0.01));
                    let norm = (sr * sg * sb).cbrt();
                    let fr = (sr / norm).sqrt().clamp(0.7, 1.4);
                    let fg = (sg / norm).sqrt().clamp(0.7, 1.4);
                    let fb = (sb / norm).sqrt().clamp(0.7, 1.4);
                    wb_r = (wb_r * (fr / fg)).clamp(0.25, 4.0);
                    wb_b = (wb_b * (fb / fg)).clamp(0.25, 4.0);
                }
                let y = (0.299 * r + 0.587 * g + 0.114 * b).max(0.01);
                let ratio = (65.0 / y).powf(0.55).clamp(0.45, 2.2);
                if ratio > 1.0 {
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
    /// brightness and colour controls.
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
        let (exp_q, g_q, r_q, b_q) = {
            let mut st = AE_STATE.lock().ok()?;
            let s = st.get_or_insert(AeState { exp: AE_MAX_EXPOSURE, gr: 1.0, gg: 1.0, gb: 1.0 });
            let exp_q = s.exp.clamp(1, AE_MAX_EXPOSURE) as u16;
            let g_q = gain_reg(s.gg);
            let r_q = gain_reg(s.gr);
            let b_q = gain_reg(s.gb);
            *s = AeState { exp: exp_q as u32, gr: r_q as f64 / 256.0, gg: g_q as f64 / 256.0, gb: b_q as f64 / 256.0 };
            (exp_q, g_q, r_q, b_q)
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
            let mut gr = r_q as f64 / 256.0;
            let mut gb = b_q as f64 / 256.0;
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
                let m = (r + g + b) / 3.0;
                let (mut fr, mut fg, mut fb) = (1.0, 1.0, 1.0);
                if m > 1.0 {
                    let (sr, sg, sb) = ((m / r).max(0.01), (m / g).max(0.01), (m / b).max(0.01));
                    let norm = (sr * sg * sb).cbrt();
                    fr = (sr / norm).sqrt().clamp(0.7, 1.4);
                    fg = (sg / norm).sqrt().clamp(0.7, 1.4);
                    fb = (sb / norm).sqrt().clamp(0.7, 1.4);
                }
                gr = (gr * fr).clamp(1.0, 15.99);
                gg = (gg * fg).clamp(1.0, 15.99);
                gb = (gb * fb).clamp(1.0, 15.99);
                let y = (0.299 * r + 0.587 * g + 0.114 * b).max(0.01);
                let ratio = (65.0 / y).powf(0.55).clamp(0.45, 2.2);
                if ratio > 1.0 {
                    if exp < AE_MAX_EXPOSURE as f64 - 0.5 {
                        exp = (exp * ratio).min(AE_MAX_EXPOSURE as f64);
                    } else {
                        gr = (gr * ratio).clamp(1.0, 15.99);
                        gg = (gg * ratio).clamp(1.0, 15.99);
                        gb = (gb * ratio).clamp(1.0, 15.99);
                    }
                } else if exp > 1.0 {
                    exp = (exp * ratio).max(1.0);
                } else {
                    gr = (gr * ratio).clamp(1.0, 15.99);
                    gg = (gg * ratio).clamp(1.0, 15.99);
                    gb = (gb * ratio).clamp(1.0, 15.99);
                }
                let exp_q = exp.round().clamp(1.0, AE_MAX_EXPOSURE as f64) as u16;
                let g_q = gain_reg(gg);
                let r_q = gain_reg(gr);
                let b_q = gain_reg(gb);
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
                gr = r_q as f64 / 256.0;
                gg = g_q as f64 / 256.0;
                gb = b_q as f64 / 256.0;
                if let Ok(mut st) = AE_STATE.lock() {
                    *st = Some(AeState { exp: exp_q as u32, gr, gg, gb });
                }
            }
        });
        Some((Ae { stop, handle: Some(handle) }, stats))
    }

    type RecSender = Arc<Mutex<Option<std::sync::mpsc::SyncSender<Vec<u8>>>>>;

    struct RawRec {
        pipe: gst::Pipeline,
        tx: RecSender,
        thread: Option<std::thread::JoinHandle<()>>,
        done: bool,
    }

    impl RawRec {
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

    /// Recording of the decoded, display-corrected RGBA frames from the raw
    /// Bayer preview pipeline: the video branch takes frames through appsrc
    /// so it gets the same gamma and white balance as the viewfinder.
    fn start_raw_recorder(r: &super::Rec, w: u32, h: u32) -> Result<RawRec, String> {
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
        let vflip = make("videoflip")?;
        vflip.set_property_from_str("method", flip_method(r.rot, false));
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
        pipe.add_many([src_el.upcast_ref::<gst::Element>(), &q1, &conv, &i420, &vflip, &q2, &enc, &parse, &mux, &file]).map_err(|e| e.to_string())?;
        gst::Element::link_many([src_el.upcast_ref::<gst::Element>(), &q1, &conv, &i420, &vflip, &q2, &enc, &parse, &mux]).map_err(|e| e.to_string())?;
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
        pipe.set_state(gst::State::Playing).map_err(|e| format!("recording did not start: {e}"))?;
        let (tx, rx) = std::sync::mpsc::sync_channel::<Vec<u8>>(2);
        let start = Instant::now();
        let thread = std::thread::spawn(move || {
            while let Ok(data) = rx.recv() {
                let pts = start.elapsed().as_nanos().min(u64::MAX as u128) as u64;
                let mut buf = gst::Buffer::from_slice(data);
                if let Some(b) = buf.get_mut() {
                    b.set_pts(gst::ClockTime::from_nseconds(pts));
                    b.set_duration(gst::ClockTime::from_mseconds(33));
                }
                if src.push_buffer(buf).is_err() {
                    break;
                }
            }
            let _ = src.end_of_stream();
        });
        Ok(RawRec { pipe, tx: Arc::new(Mutex::new(Some(tx))), thread: Some(thread), done: false })
    }

    fn rgba_caps(w: u32, h: u32) -> gst::Caps {
        gst::Caps::builder("video/x-raw").field("format", "RGBA").field("width", w as i32).field("height", h as i32).build()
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
        sink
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
        pub fn start<F>(cam: &CamInfo, rot: u32, mirror: bool, rec: Option<Rec>, on_frame: F) -> Result<Self, String>
        where
            F: Fn(u32, u32, Vec<u8>) + Send + Sync + 'static,
        {
            if !media::gst_ready() {
                return Err("GStreamer not available".into());
            }
            let pipe = gst::Pipeline::new();
            let bayer = raw_bayer(cam);
            let preview_size = if bayer.is_some() { env_size("CHEIP_CAMERA_PREVIEW") } else { None };
            let (out_w, out_h, src_size) = match (bayer.is_some(), preview_size) {
                (true, Some((w, h))) => (w, h, Some((w, h))),
                (true, None) => {
                    let (mw, mh) = if cam.max.0 > 0 { cam.max } else { (1920, 1080) };
                    (1280, 960, Some((mw, mh)))
                }
                (false, _) => (1280, 960, None),
            };
            let src = source(cam, src_size)?;
            let caps = make("capsfilter")?;
            caps.set_property("caps", rgba_caps(out_w, out_h));
            let (ae, ae_stats) = if bayer.is_some() {
                match start_ae(cam) {
                    Some((a, s)) => (Some(a), Some(s)),
                    None => (None, None),
                }
            } else {
                (None, None)
            };
            let recording = rec.is_some();
            let raw_recording = recording && bayer.is_some();
            let mut raw_rec = None;
            let mut rec_tx: Option<RecSender> = None;
            if raw_recording {
                let rr = start_raw_recorder(rec.as_ref().unwrap(), out_w, out_h)?;
                rec_tx = Some(rr.tx.clone());
                raw_rec = Some(rr);
            }
            let stats_cb = ae_stats.clone();
            let lut_on = bayer.is_some();
            let soft_wb = cam.front;
            let sink = appsink(move |w, h, mut data| {
                if lut_on {
                    if soft_wb {
                        apply_front_wb(&mut data);
                    }
                    if let Some(st) = &stats_cb {
                        st.add(&data, w as usize, h as usize);
                    }
                    apply_bayer_lut(&mut data);
                }
                if let Some(tx) = &rec_tx {
                    if let Ok(g) = tx.lock() {
                        if let Some(ch) = g.as_ref() {
                            let _ = ch.try_send(data.clone());
                        }
                    }
                }
                let (w, h, data) = turn(w, h, data, rot, mirror);
                let (zw, zh, zdata) = super::apply_zoom_rgba(w, h, data, super::zoom());
                on_frame(zw, zh, zdata)
            });
            pipe.add_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            if let Some(r) = rec {
                if !raw_recording {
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
                }
            }
            if !recording || raw_recording {
                gst::Element::link_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            }
            pipe.set_state(gst::State::Playing).map_err(|e| format!("camera did not start: {e}"))?;
            Ok(Preview { pipe, recording, started: Instant::now(), ae, raw_rec })
        }

        pub fn elapsed(&self) -> Duration {
            self.started.elapsed()
        }

        /// The first error on the bus, if any
        pub fn error(&self) -> Option<String> {
            for pipe in std::iter::once(&self.pipe).chain(self.raw_rec.as_ref().map(|r| &r.pipe)) {
                let Some(bus) = pipe.bus() else { continue };
                while let Some(msg) = bus.pop() {
                    if let gst::MessageView::Error(e) = msg.view() {
                        return Some(format!("{} ({})", e.error(), e.debug().map(|d| d.to_string()).unwrap_or_default()));
                    }
                }
            }
            None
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
        pub fn grab(cam: &CamInfo, settle: u32) -> Result<(u32, u32, Vec<u8>), String> {
            if !media::gst_ready() {
                return Err("GStreamer not available".into());
            }
            let (mw, mh) = if cam.max.0 > 0 { cam.max } else { (1280, 960) };
            if cam.dev.is_some() {
                // a camera with its own ISP gives its full size as it is;
                // a raw Bayer sensor has already settled its exposure in the
                // preview, so wait for the pipeline to flush instead
                let settle = if raw_bayer(cam).is_some() { settle.min(2) } else { settle };
                return Self::try_size(cam, mw, mh, settle);
            }
            // the software ISP leaves a few columns out at the edge: try the
            // sensor's size less 8, then smaller steps
            let mut last_err = String::new();
            for (w, h) in [((mw - 8) & !3, mh & !1), ((mw - 16) & !3, (mh - 8) & !1), (mw / 2 & !3, mh / 2 & !1)] {
                match Self::try_size(cam, w, h, settle) {
                    Ok(f) => return Ok(f),
                    Err(e) => last_err = e,
                }
            }
            Err(last_err)
        }

        fn try_size(cam: &CamInfo, w: u32, h: u32, settle: u32) -> Result<(u32, u32, Vec<u8>), String> {
            let pipe = gst::Pipeline::new();
            let bayer = raw_bayer(cam);
            let src = source(cam, if bayer.is_some() { Some((w, h)) } else { None })?;
            let caps = make("capsfilter")?;
            caps.set_property("caps", rgba_caps(w, h));
            let sink = gst_app::AppSink::builder().max_buffers(2).drop(true).sync(false).build();
            pipe.add_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            gst::Element::link_many([&src, &caps, sink.upcast_ref()]).map_err(|e| e.to_string())?;
            let stop = |p: &gst::Pipeline| {
                let _ = p.set_state(gst::State::Null);
            };
            if pipe.set_state(gst::State::Playing).is_err() {
                stop(&pipe);
                return Err(format!("{w}x{h}: did not start"));
            }
            let t0 = Instant::now();
            let mut n = 0;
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
                    n += 1;
                    got = Some(s);
                    if n > settle {
                        break;
                    }
                }
            }
            let frame = got.as_ref().and_then(media::sample_rgba);
            let frame = frame.map(|(fw, fh, mut d)| {
                if bayer.is_some() {
                    if cam.front {
                        apply_front_wb(&mut d);
                    }
                    apply_bayer_lut(&mut d);
                }
                (fw, fh, d)
            });
            stop(&pipe);
            frame.ok_or_else(|| format!("{w}x{h}: no frame"))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{turn, turned};
    use image::imageops::{flip_horizontal, rotate180, rotate270, rotate90};

    #[test]
    fn a_device_can_turn_its_cameras() {
        // the Pixel 3a XL: rear 90 and front 270, both upside down (#265)
        assert_eq!((turned(90, 180), turned(270, 180)), (270, 90));
        assert_eq!((turned(90, 0), turned(0, 450)), (90, 90));
    }

    #[test]
    fn turn_matches_the_image_crate() {
        // sizes that do not fill the last square
        for (w, h) in [(37u32, 21u32), (16, 48), (1, 5)] {
            let src = image::RgbaImage::from_fn(w, h, |x, y| image::Rgba([x as u8, y as u8, (x * y) as u8, 255]));
            for deg in [0, 90, 180, 270] {
                for mirror in [false, true] {
                    let want = match deg {
                        90 => rotate90(&src),
                        180 => rotate180(&src),
                        270 => rotate270(&src),
                        _ => src.clone(),
                    };
                    let want = if mirror { flip_horizontal(&want) } else { want };
                    let (gw, gh, got) = turn(w, h, src.clone().into_raw(), deg, mirror);
                    assert_eq!((gw, gh), want.dimensions(), "{w}x{h} {deg} {mirror}");
                    assert_eq!(got, want.into_raw(), "{w}x{h} {deg} {mirror}");
                }
            }
        }
    }

    #[test]
    fn turn_leaves_a_bad_frame_alone() {
        assert_eq!(turn(4, 4, vec![1, 2, 3], 90, false), (4, 4, vec![1, 2, 3]));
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
