//! Cheip OS NFC test app for the Fplus T800 (PN553 on i2c-3, GPIO 178/166/8).
//! It reuses the shell's NCI driver, holds the NFC test lock so the shell
//! releases the controller, and shows live status, tag data and a log.

slint::include_modules!();

#[path = "../../../shell/src/nfc.rs"]
mod nfc;

// The shared NCI driver only needs `tr()` for its built-in descriptions.
mod i18n {
    pub fn tr(_s: &str) -> String {
        // Russian labels for the messages the driver produces.
        match _s {
            "NFC-A · T1T" => "NFC-A · T1T".into(),
            "NFC-A · Type 2" => "NFC-A · Type 2".into(),
            "NFC-F · Type 3" => "NFC-F · Type 3".into(),
            "NFC-A/B · ISO-DEP (Type 4)" => "NFC-A/B · ISO-DEP (Type 4)".into(),
            "NFC-V · Type 5" => "NFC-V · Type 5".into(),
            "NFC-A" => "NFC-A".into(),
            "NDEF tag" => "Метка NDEF".into(),
            "NFC tag" => "Метка NFC".into(),
            "ISO-DEP tag" => "Метка ISO-DEP".into(),
            "No readable NDEF message on this tag." => "На метке нет читаемого сообщения NDEF.".into(),
            "Could not read the NDEF message." => "Не удалось прочитать сообщение NDEF.".into(),
            "No NDEF message on this tag." => "На метке нет сообщения NDEF.".into(),
            "Tag detected. Hold it still to read its content." => "Метка обнаружена. Подержите её неподвижно, чтобы прочитать содержимое.".into(),
            "Tag detected." => "Метка обнаружена.".into(),
            other => other.into(),
        }
    }
}

#[allow(dead_code)]
#[path = "../../../shell/src/theme_file.rs"]
mod theme_file;

mod theme {
    use crate::Theme;
    crate::theme_io!(Theme);
}

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

fn now_hms() -> String {
    let _ = (SystemTime::now(), UNIX_EPOCH);
    unsafe {
        let t = libc::time(std::ptr::null_mut());
        let mut tm: libc::tm = std::mem::zeroed();
        if libc::localtime_r(&t, &mut tm).is_null() {
            return "--:--:--".into();
        }
        format!("{:02}:{:02}:{:02}", tm.tm_hour, tm.tm_min, tm.tm_sec)
    }
}

#[derive(Default)]
struct State {
    scanning: bool,
    status: String,
    detail: String,
    has_tag: bool,
    tag_title: String,
    tag_uid: String,
    tag_tech: String,
    tag_text: String,
    tag_time: String,
    log: Vec<String>,
    found: i32,
}

impl State {
    fn push_log(&mut self, text: &str) {
        self.log.push(format!("{}  {}", now_hms(), text));
        // keep the newest 200 lines; the UI shows the tail
        if self.log.len() > 200 {
            let drop = self.log.len() - 200;
            self.log.drain(..drop);
        }
    }
}

fn load_theme(ui: &NfcTestWindow) -> Option<std::time::SystemTime> {
    let p = theme_file::path();
    let t = std::fs::metadata(&p).and_then(|m| m.modified()).ok()?;
    if let Ok(text) = std::fs::read_to_string(&p) {
        theme::import(&ui.global::<Theme>(), &text);
    }
    Some(t)
}

fn main() -> Result<(), slint::PlatformError> {
    // The shell exports SLINT_SCALE_FACTOR for its 360-point phone layout
    // (1200 / 360 = 3.33 on the T800). This app is laid out for a tablet in
    // physical pixels; 1.25 keeps the controls touch-sized and the log roomy.
    std::env::set_var("SLINT_SCALE_FACTOR", "1.25");
    // Connect to the shell's Wayland compositor and draw via shared memory.
    slint::BackendSelector::new().backend_name("winit".into()).renderer_name("software".into()).select()?;
    if let Err(e) = slint::set_xdg_app_id("org.cheipos.nfctest") {
        eprintln!("cheip-nfctest: app id: {e}");
    }

    let ui = NfcTestWindow::new()?;
    let seen = Mutex::new(load_theme(&ui));
    let follow = slint::Timer::default();
    let w_follow = ui.as_weak();
    follow.start(slint::TimerMode::Repeated, Duration::from_secs(1), move || {
        let Some(ui) = w_follow.upgrade() else { return };
        let now = std::fs::metadata(theme_file::path()).and_then(|m| m.modified()).ok();
        if let Ok(mut s) = seen.lock() {
            if now.is_some() && now != *s {
                *s = load_theme(&ui);
            }
        }
    });

    let state = Arc::new(Mutex::new(State {
        scanning: true,
        status: "Запуск NFC…".into(),
        detail: "Подготовка PN553".into(),
        ..Default::default()
    }));
    let want_scan = Arc::new(AtomicBool::new(true));

    // The lock is held for the whole app lifetime; if another instance owns
    // it, show a clear error instead of fighting over GPIOs.
    let lock = match nfc::acquire_test_lock() {
        Ok(f) => Some(f),
        Err(e) => {
            if let Ok(mut st) = state.lock() {
                st.scanning = false;
                st.status = "NFC занят".into();
                st.detail = e.clone();
                st.push_log(&format!("Не удалось взять NFC: {e}"));
            }
            want_scan.store(false, Ordering::SeqCst);
            None
        }
    };

    if lock.is_some() {
        let state_w = state.clone();
        let want_w = want_scan.clone();
        std::thread::Builder::new()
            .name("nfc-test".into())
            .spawn(move || {
                let mut dev: Option<nfc::Nci> = None;
                loop {
                    if !want_w.load(Ordering::SeqCst) {
                        if let Some(mut d) = dev.take() {
                            d.power_off();
                        }
                        if let Ok(mut st) = state_w.lock() {
                            if st.scanning {
                                st.scanning = false;
                                st.status = "Сканирование остановлено".into();
                                st.detail = "Нажмите «Сканировать», чтобы начать снова".into();
                                st.push_log("Сканирование остановлено");
                            }
                        }
                        std::thread::sleep(Duration::from_millis(120));
                        continue;
                    }
                    if let Ok(mut st) = state_w.lock() {
                        if !st.scanning {
                            st.scanning = true;
                            st.status = "Запуск NFC…".into();
                            st.detail = "PN553 инициализируется (XTAL, stock RF)".into();
                            st.push_log("Запуск NFC…");
                        }
                    }
                    if dev.is_none() {
                        match nfc::Nci::open() {
                            Ok(d) => {
                                dev = Some(d);
                                if let Ok(mut st) = state_w.lock() {
                                    st.scanning = true;
                                    st.status = "Сканирование…".into();
                                    st.detail = "Поднесите метку к планшету".into();
                                    st.push_log("NCI готов: PN553 инициализирован, опрос NFC-A/B/F/V");
                                }
                            }
                            Err(e) => {
                                // The shell may still be releasing GPIOs/IRQ after
                                // it sees the lock: retry instead of giving up.
                                if let Ok(mut st) = state_w.lock() {
                                    st.scanning = true;
                                    st.status = "Подготовка NFC…".into();
                                    st.detail = e.clone();
                                }
                                std::thread::sleep(Duration::from_millis(350));
                                continue;
                            }
                        }
                    }
                    let result = match dev.as_mut() {
                        Some(d) => d.poll_tag(180),
                        None => Ok(None),
                    };
                    match result {
                        Ok(Some(tag)) => {
                            if let Ok(mut st) = state_w.lock() {
                                st.scanning = true;
                                st.has_tag = true;
                                st.found += 1;
                                st.tag_title = tag.title.clone();
                                st.tag_uid = tag.uid.clone();
                                st.tag_tech = tag.tech.clone();
                                st.tag_text = tag.text.clone();
                                st.tag_time = now_hms();
                                st.status = "Метка найдена!".into();
                                st.detail = format!("{} · {}", tag.tech, tag.uid);
                                let first = tag.text.lines().next().unwrap_or("").trim().to_string();
                                let msg = format!(
                                    "Метка №{}: {} [{}] {}",
                                    st.found,
                                    tag.uid,
                                    tag.tech,
                                    if first.is_empty() { tag.summary.clone() } else { first }
                                );
                                st.push_log(&msg);
                            }
                            // leave the tag on the tablet: don't fire endlessly
                            std::thread::sleep(Duration::from_millis(700));
                            if let Ok(mut st) = state_w.lock() {
                                if st.scanning {
                                    st.status = "Сканирование…".into();
                                    st.detail = "Поднесите метку к планшету".into();
                                }
                            }
                        }
                        Ok(None) => {}
                        Err(e) => {
                            if let Some(mut d) = dev.take() {
                                d.power_off();
                            }
                            if let Ok(mut st) = state_w.lock() {
                                st.status = "Перезапуск NFC…".into();
                                st.detail = e.clone();
                                st.push_log(&format!("Ошибка NFC: {e}"));
                            }
                            std::thread::sleep(Duration::from_millis(500));
                        }
                    }
                }
            })
            .ok();
    }

    // Copy the worker state to Slint on the UI thread.
    let ui_w = ui.as_weak();
    let state_ui = state.clone();
    let tick = slint::Timer::default();
    tick.start(slint::TimerMode::Repeated, Duration::from_millis(150), move || {
        let Some(ui) = ui_w.upgrade() else { return };
        let Ok(st) = state_ui.lock() else { return };
        let g = ui.global::<NfcTest>();
        g.set_scanning(st.scanning);
        g.set_status(st.status.clone().into());
        g.set_detail(st.detail.clone().into());
        g.set_has_tag(st.has_tag);
        g.set_tag_title(st.tag_title.clone().into());
        g.set_tag_uid(st.tag_uid.clone().into());
        g.set_tag_tech(st.tag_tech.clone().into());
        g.set_tag_text(st.tag_text.clone().into());
        g.set_tag_time(st.tag_time.clone().into());
        g.set_found_count(st.found);
        g.set_found_text(format!("Найдено: {}", st.found).into());
        // show the newest lines that fit in the log card
        let tail: Vec<&str> = st.log.iter().rev().take(18).rev().map(String::as_str).collect();
        g.set_log_text(tail.join("\n").into());
    });

    let state_btn = state.clone();
    let want_btn = want_scan.clone();
    ui.global::<NfcTest>().on_toggle_scan(move || {
        let cur = want_btn.load(Ordering::SeqCst);
        want_btn.store(!cur, Ordering::SeqCst);
        if let Ok(mut st) = state_btn.lock() {
            if cur {
                // Let the worker thread finish its current poll and set the
                // stopped state once the PN553 is really released.
                st.status = "Остановка…".into();
                st.detail = "Освобождаю PN553".into();
                st.push_log("Остановка сканирования");
            } else {
                st.scanning = true;
                st.status = "Запуск NFC…".into();
                st.detail = "PN553 инициализируется".into();
                st.push_log("Запуск сканирования");
            }
        }
    });

    let state_clear = state.clone();
    ui.global::<NfcTest>().on_clear_log(move || {
        if let Ok(mut st) = state_clear.lock() {
            st.log.clear();
            st.push_log("Журнал очищен");
        }
    });

    ui.run()
}
