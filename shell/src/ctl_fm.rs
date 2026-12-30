//! Classic FM radio: MT6631 receiver through /dev/fm and the kernel
//! Capture_FM PCM fed by the CONNSYS I2S + ASRC capture path.

use crate::controller::{self, shared};
use crate::fm;
use crate::i18n::tr;
use crate::{AppWindow, Radio};
use slint::{ComponentHandle, ModelRc, SharedString, VecModel};
use std::sync::mpsc::{self, Receiver, RecvTimeoutError, Sender};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::Duration;

#[derive(Clone, Debug)]
pub struct FmNow {
    pub available: bool,
    pub on: bool,
    pub playing: bool,
    pub freq: u16,
    pub ps: String,
    pub rt: String,
}

impl Default for FmNow {
    fn default() -> Self {
        Self { available: false, on: false, playing: false, freq: 10000, ps: String::new(), rt: String::new() }
    }
}

thread_local! {
    static CURRENT: std::cell::RefCell<FmNow> = std::cell::RefCell::new(FmNow::default());
}

pub fn now() -> FmNow {
    CURRENT.with(|c| c.borrow().clone())
}

/// Title shown under the frequency / in the Now Playing card.
pub fn station_title(n: &FmNow) -> String {
    if !n.ps.is_empty() {
        n.ps.clone()
    } else {
        format!("FM {}", fm::format_freq(n.freq))
    }
}

pub fn station_sub(n: &FmNow) -> String {
    if !n.rt.is_empty() {
        n.rt.clone()
    } else {
        format!("{} MHz", fm::format_freq(n.freq))
    }
}

enum FmCmd {
    Power(bool, u16),
    Tune(u16),
    Step(i32),
    Seek(i32),
    SetPlaying(bool),
}

static TX: Mutex<Option<Sender<FmCmd>>> = Mutex::new(None);
static FM_SPEAKER: AtomicBool = AtomicBool::new(false);

fn send(cmd: FmCmd) {
    if let Ok(g) = TX.lock() {
        if let Some(tx) = g.as_ref() {
            let _ = tx.send(cmd);
        }
    }
}

pub fn set_power(on: bool) {
    let f = now().freq;
    send(FmCmd::Power(on, f));
}

pub fn toggle_playing() {
    send(FmCmd::SetPlaying(!now().playing));
}

pub fn seek(dir: i32) {
    send(FmCmd::Seek(dir));
}

pub fn step(dir: i32) {
    send(FmCmd::Step(dir));
}

pub fn tune(freq: u16) {
    let f = freq.clamp(fm::FREQ_MIN, fm::FREQ_MAX);
    if now().on {
        send(FmCmd::Tune(f));
    } else {
        send(FmCmd::Power(true, f));
    }
}

#[derive(Clone, Default)]
struct Snap {
    available: bool,
    on: bool,
    playing: bool,
    seeking: bool,
    stereo: bool,
    freq: u16,
    ps: String,
    rt: String,
    error: String,
}

fn load_presets() -> Vec<u16> {
    let raw = shared()
        .and_then(|st| st.try_borrow().ok().and_then(|s| s.store.data.prefs.get("fm_presets").cloned()))
        .unwrap_or_default();
    let mut v: Vec<u16> = raw
        .split(',')
        .filter_map(|x| x.trim().parse::<u16>().ok())
        .filter(|f| (fm::FREQ_MIN..=fm::FREQ_MAX).contains(f))
        .collect();
    v.dedup();
    v.truncate(12);
    v
}

fn write_presets(v: &[u16]) {
    if let Some(st) = shared() {
        if let Ok(mut s) = st.try_borrow_mut() {
            s.store.data.prefs.insert("fm_presets".into(), v.iter().map(|f| f.to_string()).collect::<Vec<_>>().join(","));
            s.store.save();
        }
    }
}

fn push_presets(ui: &AppWindow, freq: u16) {
    let v = load_presets();
    let rows: Vec<SharedString> = v.iter().map(|f| fm::format_freq(*f).into()).collect();
    let r = ui.global::<Radio>();
    r.set_fm_presets(ModelRc::new(VecModel::from(rows)));
    let cur = v.iter().position(|f| *f == freq).map(|i| i as i32).unwrap_or(-1);
    r.set_fm_preset_cur(cur);
}

fn save_freq(freq: u16) {
    if freq < fm::FREQ_MIN || freq > fm::FREQ_MAX {
        return;
    }
    if let Some(st) = shared() {
        if let Ok(mut s) = st.try_borrow_mut() {
            let v = freq.to_string();
            if s.store.data.prefs.get("fm_freq").map(String::as_str) != Some(v.as_str()) {
                s.store.data.prefs.insert("fm_freq".into(), v);
                s.store.save();
            }
        }
    }
}

fn apply(ui: &AppWindow, snap: Snap) {
    let old_on = CURRENT.with(|c| c.borrow().on);
    let r = ui.global::<Radio>();
    r.set_fm_available(snap.available);
    r.set_fm_on(snap.on);
    r.set_fm_playing(snap.playing);
    r.set_fm_seeking(snap.seeking);
    r.set_fm_stereo(snap.stereo);
    r.set_fm_freq_label(fm::format_freq(snap.freq).into());
    r.set_fm_station(snap.ps.clone().into());
    r.set_fm_text(snap.rt.clone().into());
    r.set_fm_error(translate_error(&snap.error).into());
    CURRENT.with(|c| {
        *c.borrow_mut() = FmNow {
            available: snap.available,
            on: snap.on,
            playing: snap.playing,
            freq: snap.freq,
            ps: snap.ps.clone(),
            rt: snap.rt.clone(),
        }
    });
    let cur = {
        let v = load_presets();
        v.iter().position(|f| *f == snap.freq).map(|i| i as i32).unwrap_or(-1)
    };
    r.set_fm_preset_cur(cur);
    // FM uses the wired headset as antenna; when the speaker option is on,
    // keep the antenna connected but route playback through the speaker.
    crate::ctl_sound::set_force_speaker(ui, snap.on && FM_SPEAKER.load(Ordering::Relaxed));
    if snap.on && snap.freq >= fm::FREQ_MIN {
        save_freq(snap.freq);
    }
    if snap.on && !old_on {
        crate::ctl_audio::fm_started(ui);
    } else if !snap.on && old_on {
        crate::ctl_audio::fm_stopped(ui);
    } else if snap.on {
        crate::ctl_audio::fm_changed(ui);
    }
}

fn translate_error(e: &str) -> String {
    match e {
        "" => String::new(),
        "FM radio is not available" => tr("FM radio is not available"),
        "FM audio path not found" => tr("FM audio path not found"),
        "FM radio did not start" => tr("FM radio did not start"),
        "No station found" => tr("No station found"),
        _ => e.to_string(),
    }
}

#[cfg(not(feature = "native"))]
pub fn wire(ui: &AppWindow, _st: &controller::Shared) {
    let r = ui.global::<Radio>();
    r.set_fm_available(false);
    r.set_fm_on(false);
    r.set_fm_speaker(false);
    r.set_fm_error(tr("FM radio is not available").into());
    r.on_fm_toggle(|| {});
    r.on_fm_speaker_toggled(|_| {});
    r.on_fm_pause(|| {});
    r.on_fm_step(|_| {});
    r.on_fm_seek(|_| {});
    r.on_fm_preset(|_| {});
    r.on_fm_save_preset(|| {});
}

#[cfg(feature = "native")]
mod native {
    use super::*;
    use gstreamer as gst;
    use gstreamer::prelude::*;

    fn emit(weak: &slint::Weak<AppWindow>, snap: Snap) {
        let w = weak.clone();
        let _ = slint::invoke_from_event_loop(move || {
            if let Some(ui) = w.upgrade() {
                apply(&ui, snap);
            }
        });
    }

    fn start_pipeline(device: &str) -> Result<gst::Pipeline, String> {
        if !crate::media::gst_ready() {
            return Err("FM audio path not found".into());
        }
        let src = gst::ElementFactory::make("alsasrc").property("device", device).build().map_err(|e| format!("alsasrc: {e}"))?;
        let caps = gst::Caps::builder("audio/x-raw")
            .field("format", "S16LE")
            .field("rate", 48000i32)
            .field("channels", 2i32)
            .build();
        let filter = gst::ElementFactory::make("capsfilter").property("caps", &caps).build().map_err(|e| e.to_string())?;
        let conv = gst::ElementFactory::make("audioconvert").build().map_err(|e| e.to_string())?;
        let resample = gst::ElementFactory::make("audioresample").build().map_err(|e| e.to_string())?;
        let volume = gst::ElementFactory::make("volume").build().map_err(|e| e.to_string())?;
        let sink = gst::ElementFactory::make("autoaudiosink").build().map_err(|e| e.to_string())?;
        let pipe = gst::Pipeline::new();
        pipe.add_many([&src, &filter, &conv, &resample, &volume, &sink]).map_err(|e| e.to_string())?;
        gst::Element::link_many([&src, &filter, &conv, &resample, &volume, &sink]).map_err(|e| e.to_string())?;
        crate::player::track_volume(&volume);
        if let Err(e) = pipe.set_state(gst::State::Playing) {
            let _ = pipe.set_state(gst::State::Null);
            return Err(format!("FM audio did not start: {e}"));
        }
        Ok(pipe)
    }

    fn stop_pipeline(pipe: &mut Option<gst::Pipeline>) {
        if let Some(p) = pipe.take() {
            let _ = p.set_state(gst::State::Null);
        }
    }

    fn next_freq(freq: u16, dir: i32) -> u16 {
        let step = fm::FREQ_STEP as i32;
        let min = fm::FREQ_MIN as i32;
        let max = fm::FREQ_MAX as i32;
        let mut f = freq as i32 + dir * step;
        if f > max {
            f = min;
        }
        if f < min {
            f = max;
        }
        // Snap to the 100 kHz tuning grid (frequencies are stored x10 kHz).
        if f % step != 0 {
            f = ((f + step / 2) / step) * step;
        }
        f.clamp(min, max) as u16
    }

    fn worker(weak: slint::Weak<AppWindow>, rx: Receiver<FmCmd>, initial_freq: u16) {
        use std::collections::VecDeque;
        let mut dev: Option<fm::FmDevice> = None;
        let mut pipe: Option<gst::Pipeline> = None;
        let mut queue: VecDeque<FmCmd> = VecDeque::new();
        let mut snap = Snap { available: fm::available() && fm::capture_pcm_device().is_some(), freq: initial_freq, ..Default::default() };
        if snap.freq < fm::FREQ_MIN || snap.freq > fm::FREQ_MAX {
            snap.freq = 10000;
        }
        emit(&weak, snap.clone());
        loop {
            let cmd = if let Some(c) = queue.pop_front() {
                Some(c)
            } else {
                let timeout = if dev.is_some() { Duration::from_millis(220) } else { Duration::from_millis(400) };
                match rx.recv_timeout(timeout) {
                    Ok(c) => Some(c),
                    Err(RecvTimeoutError::Timeout) => None,
                    Err(RecvTimeoutError::Disconnected) => break,
                }
            };
            match cmd {
                Some(FmCmd::Power(true, freq)) => {
                    let f = freq.clamp(fm::FREQ_MIN, fm::FREQ_MAX);
                    snap.available = fm::available() && fm::capture_pcm_device().is_some();
                    snap.error.clear();
                    if !snap.available {
                        snap.error = "FM radio is not available".into();
                        snap.on = false;
                        emit(&weak, snap.clone());
                    } else if let Some(pcm) = fm::capture_pcm_device() {
                        let mut ok = false;
                        match fm::FmDevice::open() {
                            Ok(mut d) => match d.power_up(f) {
                                Ok(()) => match start_pipeline(&pcm) {
                                    Ok(p) => {
                                        pipe = Some(p);
                                        dev = Some(d);
                                        snap.on = true;
                                        snap.playing = true;
                                        snap.seeking = false;
                                        snap.stereo = false;
                                        snap.freq = f;
                                        snap.ps.clear();
                                        snap.rt.clear();
                                        ok = true;
                                    }
                                    Err(e) => {
                                        eprintln!("cheip-shell: FM audio failed: {e}");
                                        d.power_down();
                                        snap.error = "FM audio path not found".into();
                                    }
                                },
                                Err(e) => {
                                    eprintln!("cheip-shell: FM powerup failed: {e}");
                                    snap.error = "FM radio did not start".into();
                                }
                            },
                            Err(e) => {
                                eprintln!("cheip-shell: FM open failed: {e}");
                                snap.error = "FM radio did not start".into();
                            }
                        }
                        if !ok {
                            snap.on = false;
                            snap.playing = false;
                        }
                        emit(&weak, snap.clone());
                    } else {
                        snap.error = "FM audio path not found".into();
                        snap.on = false;
                        snap.playing = false;
                        emit(&weak, snap.clone());
                    }
                }
                Some(FmCmd::Power(false, _)) => {
                    stop_pipeline(&mut pipe);
                    if let Some(mut d) = dev.take() {
                        d.power_down();
                    }
                    snap.on = false;
                    snap.playing = false;
                    snap.seeking = false;
                    snap.stereo = false;
                    snap.ps.clear();
                    snap.rt.clear();
                    snap.error.clear();
                    emit(&weak, snap.clone());
                }
                Some(FmCmd::Tune(f)) => {
                    if dev.is_none() {
                        queue.push_front(FmCmd::Power(true, f));
                    } else if let Some(d) = dev.as_mut() {
                        let f = f.clamp(fm::FREQ_MIN, fm::FREQ_MAX);
                        match d.tune(f) {
                            Ok(()) => {
                                snap.freq = f;
                                snap.ps.clear();
                                snap.rt.clear();
                                snap.stereo = false;
                                snap.error.clear();
                            }
                            Err(e) => {
                                eprintln!("cheip-shell: FM tune failed: {e}");
                                snap.error = "FM radio did not start".into();
                            }
                        }
                        emit(&weak, snap.clone());
                    }
                }
                Some(FmCmd::Step(dir)) => {
                    if dev.is_some() {
                        queue.push_front(FmCmd::Tune(next_freq(snap.freq, dir)));
                    }
                }
                Some(FmCmd::Seek(dir)) => {
                    if let Some(d) = dev.as_mut() {
                        snap.seeking = true;
                        snap.error.clear();
                        emit(&weak, snap.clone());
                        let dir = if dir >= 0 { 1 } else { -1 };
                        let mut cur = snap.freq;
                        let mut found: Option<u16> = None;
                        let mut cancelled = false;
                        for n in 1..=204 {
                            match rx.try_recv() {
                                Ok(c) => {
                                    queue.push_front(c);
                                    cancelled = true;
                                    break;
                                }
                                Err(mpsc::TryRecvError::Empty) => {}
                                Err(mpsc::TryRecvError::Disconnected) => break,
                            }
                            cur = next_freq(cur, dir);
                            if let Some((valid, _rssi)) = d.soft_mute_tune(cur) {
                                if valid {
                                    found = Some(cur);
                                    break;
                                }
                            }
                            if n % 8 == 0 {
                                std::thread::sleep(Duration::from_millis(1));
                            }
                        }
                        snap.seeking = false;
                        if let Some(f) = found {
                            match d.tune(f) {
                                Ok(()) => {
                                    snap.freq = f;
                                    snap.ps.clear();
                                    snap.rt.clear();
                                    snap.stereo = false;
                                    snap.error.clear();
                                }
                                Err(e) => {
                                    eprintln!("cheip-shell: FM seek tune failed: {e}");
                                    snap.error = "FM radio did not start".into();
                                }
                            }
                        } else if !cancelled {
                            snap.error = "No station found".into();
                        }
                        emit(&weak, snap.clone());
                    }
                }
                Some(FmCmd::SetPlaying(on)) => {
                    if let Some(p) = pipe.as_ref() {
                        let state = if on { gst::State::Playing } else { gst::State::Paused };
                        if p.set_state(state).is_ok() {
                            snap.playing = on;
                            emit(&weak, snap.clone());
                        }
                    }
                }
                None => {}
            }
            // The FM module is loaded by the connectivity service after
            // WMT/CONSYS power-on, which can finish after the shell starts:
            // keep checking /dev/fm and the Capture_FM PCM until they appear.
            if dev.is_none() {
                let avail = fm::available() && fm::capture_pcm_device().is_some();
                if avail != snap.available {
                    snap.available = avail;
                    if avail {
                        snap.error.clear();
                    } else if !snap.on {
                        snap.error = "FM radio is not available".into();
                    }
                    emit(&weak, snap.clone());
                }
            }
            // RDS polling while powered (non-blocking read from /dev/fm).
            if let Some(d) = dev.as_mut() {
                if snap.on && !snap.seeking {
                    if let Some(info) = d.read_rds() {
                        let mut changed = false;
                        if !info.ps.is_empty() && info.ps != snap.ps {
                            snap.ps = info.ps;
                            changed = true;
                        }
                        if !info.rt.is_empty() && info.rt != snap.rt {
                            snap.rt = info.rt;
                            changed = true;
                        }
                        if info.stereo != snap.stereo {
                            snap.stereo = info.stereo;
                            changed = true;
                        }
                        if changed {
                            emit(&weak, snap.clone());
                        }
                    }
                }
            }
        }
    }

    pub fn wire(ui: &AppWindow, st: &controller::Shared) {
        let r = ui.global::<Radio>();
        let live = st.try_borrow().map(|s| s.live).unwrap_or(false);
        let avail = fm::available() && fm::capture_pcm_device().is_some();
        let initial_freq = st
            .try_borrow()
            .ok()
            .and_then(|s| s.store.data.prefs.get("fm_freq").and_then(|v| v.parse::<u16>().ok()))
            .filter(|f| (fm::FREQ_MIN..=fm::FREQ_MAX).contains(f))
            .unwrap_or(10000);
        let speaker_pref = st
            .try_borrow()
            .ok()
            .and_then(|s| s.store.data.prefs.get("fm_speaker").map(|v| v == "1"))
            .unwrap_or(false);
        FM_SPEAKER.store(speaker_pref, Ordering::Relaxed);
        let snap = Snap { available: avail, on: false, playing: false, seeking: false, stereo: false, freq: initial_freq, ps: String::new(), rt: String::new(), error: if avail { String::new() } else { "FM radio is not available".into() } };
        r.set_fm_available(avail);
        r.set_fm_on(false);
        r.set_fm_speaker(speaker_pref);
        r.set_fm_playing(false);
        r.set_fm_seeking(false);
        r.set_fm_stereo(false);
        r.set_fm_freq_label(fm::format_freq(initial_freq).into());
        r.set_fm_station("".into());
        r.set_fm_text("".into());
        r.set_fm_error(translate_error(&snap.error).into());
        push_presets(ui, initial_freq);
        CURRENT.with(|c| {
            *c.borrow_mut() = FmNow { available: avail, on: false, playing: false, freq: initial_freq, ps: String::new(), rt: String::new() };
        });
        r.on_fm_toggle(|| {
            let Some(ui) = controller::ui_handle() else { return };
            let on = ui.global::<Radio>().get_fm_on();
            if on {
                send(FmCmd::Power(false, 0));
            } else {
                send(FmCmd::Power(true, now().freq));
            }
        });
        r.on_fm_pause(|| {
            toggle_playing();
        });
        let w = ui.as_weak();
        r.on_fm_speaker_toggled(move |on| {
            if let Some(ui) = w.upgrade() {
                FM_SPEAKER.store(on, Ordering::Relaxed);
                ui.global::<Radio>().set_fm_speaker(on);
                controller::remember("fm_speaker", if on { "1" } else { "0" }.into());
                let playing = ui.global::<Radio>().get_fm_on();
                crate::ctl_sound::set_force_speaker(&ui, playing && on);
            }
        });
        r.on_fm_step(|dir| {
            step(dir);
        });
        r.on_fm_seek(|dir| {
            seek(dir);
        });
        r.on_fm_preset(|i| {
            let v = load_presets();
            if let Some(f) = v.get(i as usize).copied() {
                tune(f);
            }
        });
        r.on_fm_save_preset(|| {
            let Some(ui) = controller::ui_handle() else { return };
            let f = now().freq;
            let mut v = load_presets();
            if !v.contains(&f) {
                v.push(f);
                v.truncate(12);
                write_presets(&v);
                push_presets(&ui, f);
                controller::toast(&ui, "Station saved to presets");
            } else {
                push_presets(&ui, f);
            }
        });
        if !live {
            return;
        }
        let (tx, rx) = mpsc::channel();
        if let Ok(mut g) = TX.lock() {
            *g = Some(tx);
        }
        let weak = ui.as_weak();
        std::thread::spawn(move || worker(weak, rx, initial_freq));
        let _ = snap;
    }
}

#[cfg(feature = "native")]
pub fn wire(ui: &AppWindow, st: &controller::Shared) {
    native::wire(ui, st);
}
