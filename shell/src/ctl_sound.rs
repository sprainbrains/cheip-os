//! Audio output routing and per-output volume.
//!
//! On the Fplus T800 the MT6358 ACCDET module exposes the headphone jack in
//! `/sys/devices/platform/t800-accdet/jack`; `fplus-t800-audio` switches the
//! codec between the loudspeaker (jack out) and the headphone path (plug in).
//! The T800 routes both the speaker amplifier and the jack through the same
//! HPL/HPR analog output, so only the connected output is available at a time.
//! Each output keeps its own volume level, applied as the master gain of the
//! active output.

use crate::controller::{self, shared, State};
use crate::{AppWindow, Sys};
use slint::ComponentHandle;
use std::sync::atomic::{AtomicBool, Ordering};

const JACK_PATH: &str = "/sys/devices/platform/t800-accdet/jack";
const FORCE_SPEAKER_FILE: &str = "speaker_on";
static FORCE_SPEAKER: AtomicBool = AtomicBool::new(false);

/// True when a headphone/headset plug is in the 3.5 mm jack.
pub fn jack_plugged() -> bool {
    match std::fs::read_to_string(JACK_PATH) {
        Ok(s) => {
            let s = s.trim();
            !s.is_empty() && s != "out"
        }
        Err(_) => false,
    }
}

/// True on devices where the shell can show the speaker/headphone route.
pub fn route_available() -> bool {
    std::path::Path::new(JACK_PATH).exists()
}

fn pref_f32(st: &State, key: &str, default: f32) -> f32 {
    st.store
        .data
        .prefs
        .get(key)
        .and_then(|v| v.parse::<f32>().ok())
        .unwrap_or(default)
        .clamp(0.0, 1.0)
}

/// Master gain of the active output, 1.0 on devices without this routing.
pub fn output_gain(ui: &AppWindow) -> f32 {
    let sys = ui.global::<Sys>();
    if !sys.get_route_available() {
        return 1.0;
    }
    let g = if sys.get_output_headphones() { sys.get_headphone_volume() } else { sys.get_speaker_volume() };
    g.clamp(0.0, 1.0)
}

/// Fill the UI properties from saved prefs and the current jack state before
/// the first volume application.
pub fn init_props(ui: &AppWindow, st: &State) {
    let sys = ui.global::<Sys>();
    let avail = route_available();
    let plugged = avail && jack_plugged();
    FORCE_SPEAKER.store(false, Ordering::Relaxed);
    let _ = std::fs::remove_file(force_path());
    crate::system::probe_soft_master();
    sys.set_route_available(avail);
    sys.set_headphones(plugged);
    sys.set_output_headphones(plugged);
    sys.set_speaker_volume(pref_f32(st, "speaker_volume", 1.0));
    sys.set_headphone_volume(pref_f32(st, "headphone_volume", 1.0));
}

fn force_path() -> std::path::PathBuf {
    // Fixed path shared with fplus-t800-audio (independent of XDG_DATA_HOME).
    std::path::PathBuf::from("/home/cheip/.local/share/cheip/speaker_on")
}

/// FM needs the wired headset as its antenna but may still be heard on the
/// speaker: ask `fplus-t800-audio` to use the speaker path while FM runs.
pub fn set_force_speaker(ui: &AppWindow, on: bool) {
    if FORCE_SPEAKER.load(Ordering::Relaxed) == on {
        return;
    }
    let path = force_path();
    if on {
        if let Err(e) = std::fs::write(&path, "1\n") {
            eprintln!("cheip-shell: speaker route write failed: {e}");
            return;
        }
    } else if let Err(e) = std::fs::remove_file(&path) {
        if e.kind() != std::io::ErrorKind::NotFound {
            eprintln!("cheip-shell: speaker route clear failed: {e}");
            return;
        }
    }
    FORCE_SPEAKER.store(on, Ordering::Relaxed);
    let avail = route_available();
    let out_hp = avail && jack_plugged() && !on;
    ui.global::<Sys>().set_output_headphones(out_hp);
    controller::apply_volumes(ui);
}

fn apply_jack(ui: &AppWindow, plugged: bool) {
    let avail = route_available();
    let out_hp = avail && plugged && !FORCE_SPEAKER.load(Ordering::Relaxed);
    let sys = ui.global::<Sys>();
    let changed = sys.get_route_available() != avail || sys.get_headphones() != plugged || sys.get_output_headphones() != out_hp;
    sys.set_route_available(avail);
    sys.set_headphones(plugged);
    sys.set_output_headphones(out_hp);
    if changed {
        controller::apply_volumes(ui);
    }
}

pub fn wire(ui: &AppWindow, st: &controller::Shared) {
    let live = st.try_borrow().map(|s| s.live).unwrap_or(false);
    let w = ui.as_weak();
    ui.global::<Sys>().on_speaker_volume_changed(move |v| {
        let Some(ui) = w.upgrade() else { return };
        let v = v.clamp(0.0, 1.0);
        ui.global::<Sys>().set_speaker_volume(v);
        controller::remember("speaker_volume", format!("{v:.3}"));
        controller::apply_volumes(&ui);
    });
    let w = ui.as_weak();
    ui.global::<Sys>().on_headphone_volume_changed(move |v| {
        let Some(ui) = w.upgrade() else { return };
        let v = v.clamp(0.0, 1.0);
        ui.global::<Sys>().set_headphone_volume(v);
        controller::remember("headphone_volume", format!("{v:.3}"));
        controller::apply_volumes(&ui);
    });
    #[cfg(feature = "native")]
    if live {
        let w = ui.as_weak();
        std::thread::spawn(move || {
            let mut last: Option<(bool, bool)> = None;
            loop {
                let avail = route_available();
                let plugged = avail && jack_plugged();
                let sig = (avail, plugged);
                if last != Some(sig) {
                    let w2 = w.clone();
                    let ok = slint::invoke_from_event_loop(move || {
                        if let Some(ui) = w2.upgrade() {
                            apply_jack(&ui, plugged);
                        }
                    })
                    .is_ok();
                    if ok {
                        last = Some(sig);
                    }
                }
                std::thread::sleep(std::time::Duration::from_millis(250));
            }
        });
    }
}
