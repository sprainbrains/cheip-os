//! NFC settings and background reader thread.

use crate::controller::{self, shared};
use crate::i18n::tr;
use crate::nfc::{self, TagInfo};
use crate::{AppWindow, Nfc};
use slint::ComponentHandle;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU64, Ordering};
use std::sync::{Mutex, Once};

static ENABLED: AtomicBool = AtomicBool::new(false);
static STARTED: Once = Once::new();
static LAST_STATE: AtomicU8 = AtomicU8::new(255);
static LAST_UID: Mutex<(String, u64)> = Mutex::new((String::new(), 0));

fn state_and_status(ui: &AppWindow, state: u8, text: &str) {
    let g = ui.global::<Nfc>();
    g.set_state(state as i32);
    g.set_status(tr(text).into());
}

fn push_status(ui: &AppWindow, state: u8, text: &'static str) -> bool {
    if LAST_STATE.swap(state, Ordering::Relaxed) == state {
        return true;
    }
    let w = ui.as_weak();
    if slint::invoke_from_event_loop(move || {
        if let Some(ui) = w.upgrade() {
            state_and_status(&ui, state, text);
        }
    })
    .is_err()
    {
        // The worker starts before the interface event loop: keep the state
        // pending so the next poll round delivers it once the loop runs.
        LAST_STATE.store(255, Ordering::Relaxed);
        return false;
    }
    true
}

fn clear_tag(ui: &AppWindow) {
    let g = ui.global::<Nfc>();
    g.set_has_tag(false);
    g.set_tag_title("".into());
    g.set_tag_uid("".into());
    g.set_tag_tech("".into());
    g.set_tag_text("".into());
}

pub fn set_enabled(on: bool) {
    LAST_STATE.store(255, Ordering::Relaxed);
    let mut changed = false;
    if let Some(st) = shared() {
        if let Ok(mut s) = st.try_borrow_mut() {
            if let Some(t) = s.toggles.iter_mut().find(|t| t.id == "nfc") {
                changed = t.on != on;
                t.on = on;
            }
            let want = if on { "1" } else { "0" };
            if s.store.data.prefs.get("t_nfc").map(String::as_str) != Some(want) {
                s.store.data.prefs.insert("t_nfc".into(), want.into());
                s.store.save();
            }
        }
    }
    ENABLED.store(on, Ordering::SeqCst);
    if let Some(ui) = controller::ui_handle() {
        if changed {
            if let Some(st) = shared() {
                if let Ok(s) = st.try_borrow() {
                    controller::push_toggles(&ui, &s);
                }
            }
        }
        ui.global::<Nfc>().set_enabled(on);
        let avail = ui.global::<Nfc>().get_available();
        if !avail {
            state_and_status(&ui, 0, "NFC is not available");
        } else if on {
            state_and_status(&ui, 1, "Starting NFC…");
        } else {
            state_and_status(&ui, 0, "NFC is off");
            clear_tag(&ui);
        }
    }
}

fn send_tag(ui: &AppWindow, tag: TagInfo) {
    let g = ui.global::<Nfc>();
    g.set_has_tag(true);
    g.set_tag_title(tag.title.clone().into());
    g.set_tag_uid(tag.uid.clone().into());
    g.set_tag_tech(tag.tech.clone().into());
    g.set_tag_text(tag.text.clone().into());
    g.set_state(2);
    g.set_status(tr("Hold a tag near the back of the phone").into());
    LAST_STATE.store(2, Ordering::Relaxed);
    // one notification per tap, not once per polling round
    let now_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let fresh = {
        let mut last = LAST_UID.lock().unwrap_or_else(|e| e.into_inner());
        if last.0 == tag.uid && now_ms.saturating_sub(last.1) < 8000 {
            false
        } else {
            *last = (tag.uid.clone(), now_ms);
            true
        }
    };
    if fresh {
        if let Some(st) = shared() {
            if let Ok(mut s) = st.try_borrow_mut() {
                let title = tr("NFC tag");
                let summary = if tag.text.is_empty() {
                    format!("{} · {}", tr(&tag.tech), tag.uid)
                } else {
                    tag.summary.clone()
                };
                controller::post(ui, &mut s, "settings", &title, &summary, crate::feedback::Sound::Notification);
            }
        }
    }
}

fn worker() {
    let mut dev: Option<nfc::Nci> = None;
    loop {
        if !ENABLED.load(Ordering::SeqCst) {
            if let Some(mut d) = dev.take() {
                d.power_off();
            }
            LAST_STATE.store(255, Ordering::Relaxed);
            if let Some(ui) = controller::ui_handle() {
                let _ = push_status(&ui, 0, "NFC is off");
            }
            std::thread::sleep(std::time::Duration::from_millis(150));
            continue;
        }
        if dev.is_none() {
            if let Some(ui) = controller::ui_handle() {
                let _ = push_status(&ui, 1, "Starting NFC…");
            }
            match nfc::Nci::open() {
                Ok(d) => {
                    dev = Some(d);
                    eprintln!("cheip-shell: NFC ready");
                    if let Some(ui) = controller::ui_handle() {
                        LAST_STATE.store(255, Ordering::Relaxed);
                        let _ = push_status(&ui, 2, "Hold a tag near the back of the phone");
                    }
                }
                Err(e) => {
                    eprintln!("cheip-shell: NFC open failed: {e}");
                    if let Some(ui) = controller::ui_handle() {
                        LAST_STATE.store(255, Ordering::Relaxed);
                        let _ = push_status(&ui, 4, "NFC is not available");
                    }
                    std::thread::sleep(std::time::Duration::from_secs(2));
                    continue;
                }
            }
        }
        // Retry the ready status until the event loop has taken it (the
        // first round can run before the interface starts).
        if let Some(ui) = controller::ui_handle() {
            let _ = push_status(&ui, 2, "Hold a tag near the back of the phone");
        }
        let result = match dev.as_mut() {
            Some(d) => d.poll_tag(180),
            None => Ok(None),
        };
        match result {
            Ok(Some(tag)) => {
                eprintln!("cheip-shell: NFC tag: {}", tag.summary);
                let weak = controller::ui_handle().map(|ui| ui.as_weak());
                if let Some(w) = weak {
                    let _ = slint::invoke_from_event_loop(move || {
                        if let Some(ui) = w.upgrade() {
                            send_tag(&ui, tag);
                        }
                    });
                }
                // give the reader a moment so a tag left on the phone does
                // not refire notification banners continuously
                std::thread::sleep(std::time::Duration::from_millis(1200));
            }
            Ok(None) => {}
            Err(e) => {
                if ENABLED.load(Ordering::SeqCst) {
                    eprintln!("cheip-shell: NFC reinit: {e}");
                    if let Some(mut d) = dev.take() {
                        d.power_off();
                    }
                    if let Some(ui) = controller::ui_handle() {
                        LAST_STATE.store(255, Ordering::Relaxed);
                        let _ = push_status(&ui, 1, "Starting NFC…");
                    }
                    std::thread::sleep(std::time::Duration::from_millis(600));
                }
            }
        }
    }
}

pub fn wire(ui: &AppWindow, st: &controller::Shared) {
    let (live, toggle_on) = st.try_borrow().map(|s| (s.live, s.toggle_on("nfc"))).unwrap_or((false, false));
    let avail = crate::nfc::available();
    let on = live && avail && toggle_on;
    let g = ui.global::<Nfc>();
    g.set_available(avail);
    g.set_enabled(on);
    g.set_state(0);
    g.set_status(tr(if !avail { "NFC is not available" } else if on { "Starting NFC…" } else { "NFC is off" }).into());
    clear_tag(ui);
    g.on_set_enabled(|v| set_enabled(v));
    g.on_clear(|| {
        if let Some(ui) = controller::ui_handle() {
            clear_tag(&ui);
            let g = ui.global::<Nfc>();
            if g.get_enabled() && g.get_available() {
                g.set_state(2);
                g.set_status(tr("Hold a tag near the back of the phone").into());
            }
        }
    });
    LAST_STATE.store(255, Ordering::Relaxed);
    if !live || !avail {
        ENABLED.store(false, Ordering::SeqCst);
        return;
    }
    // Persisted default: NFC is on until the user switches it off.
    if !st.try_borrow().map(|s| s.store.data.prefs.contains_key("t_nfc")).unwrap_or(true) {
        if let Ok(mut s) = st.try_borrow_mut() {
            if let Some(t) = s.toggles.iter_mut().find(|t| t.id == "nfc") {
                t.on = true;
            }
            s.store.data.prefs.insert("t_nfc".into(), "1".into());
            s.store.save();
            controller::push_toggles(ui, &s);
        }
    }
    ENABLED.store(on, Ordering::SeqCst);
    if on {
        LAST_STATE.store(1, Ordering::Relaxed);
        g.set_state(1);
    } else {
        LAST_STATE.store(0, Ordering::Relaxed);
        g.set_state(0);
    }
    if !avail {
        LAST_STATE.store(0, Ordering::Relaxed);
    }
    STARTED.call_once(|| {
        std::thread::spawn(worker);
    });
}
