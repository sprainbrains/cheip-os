//! Chiamate e SMS tramite ModemManager (mmcli). Tutto passa da qui, così
//! quando il modem dei Lumia funzionerà in mainline la shell è già pronta.

use std::collections::{BTreeMap, HashMap};
use std::process::Command;
use std::sync::atomic::{AtomicU64, Ordering};

fn mmcli(args: &[&str]) -> Option<String> {
    let out = Command::new("mmcli").args(args).output().ok()?;
    if !out.status.success() {
        return None;
    }
    Some(String::from_utf8_lossy(&out.stdout).to_string())
}

/// mmcli -K prints every value through g_strescape: letters outside ASCII come
/// as octal bytes ("caf\303\251" for "café"), and \\ \" \n \r \t \b \f as
/// themselves. Back to the real text (SMS with accents, operator names).
pub fn unescape(s: &str) -> String {
    if !s.contains('\\') {
        return s.to_string();
    }
    let b = s.as_bytes();
    let mut out: Vec<u8> = Vec::with_capacity(b.len());
    let mut i = 0;
    while i < b.len() {
        if b[i] != b'\\' || i + 1 >= b.len() {
            out.push(b[i]);
            i += 1;
            continue;
        }
        let c = b[i + 1];
        if (b'0'..=b'7').contains(&c) {
            // up to three octal digits make one byte
            let mut v: u32 = 0;
            let mut n = 0;
            while n < 3 && i + 1 + n < b.len() && (b'0'..=b'7').contains(&b[i + 1 + n]) {
                v = v * 8 + (b[i + 1 + n] - b'0') as u32;
                n += 1;
            }
            out.push((v & 0xff) as u8);
            i += 1 + n;
            continue;
        }
        out.push(match c {
            b'n' => b'\n',
            b'r' => b'\r',
            b't' => b'\t',
            b'b' => 8,
            b'f' => 12,
            other => other,
        });
        i += 2;
    }
    String::from_utf8_lossy(&out).to_string()
}

/// Output "chiave : valore" di mmcli -K
pub fn parse_kv(s: &str) -> HashMap<String, String> {
    s.lines()
        .filter_map(|l| {
            let (k, v) = l.split_once(" : ")?;
            Some((k.trim().to_string(), unescape(v.trim())))
        })
        .collect()
}

/// Percorsi D-Bus in un elenco di mmcli (Call, SMS, Modem)
pub fn parse_paths(s: &str, kind: &str) -> Vec<String> {
    let needle = format!("/org/freedesktop/ModemManager1/{kind}/");
    s.split_whitespace().filter(|w| w.starts_with(&needle)).map(|w| w.to_string()).collect()
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Status {
    pub present: bool,
    pub operator: String,
    pub signal: i32,
    pub state: String,
    pub tech: String,
    /// what the SIM asks before it works: "sim-pin", "sim-puk" or "" (none)
    pub lock: String,
    /// tries left for that code (-1 unknown)
    pub retries: i32,
    /// D-Bus path of the SIM
    pub sim: String,
    /// why the modem is "failed" ("sim-missing" with no SIM in)
    pub failed: String,
    /// mobile data bearer state from modemd: "up", "down" or "connecting"
    pub data: String,
    /// SIM IMSI reported by modemd
    pub imsi: String,
    /// preferred network mode: auto, lte, 3g or 2g
    pub mode: String,
    /// circuit-switched (voice/SMS) registration from AT+CREG:
    /// registered, searching, denied, not_registered or unknown
    pub cs: String,
}

/// Airplane mode on: the modem is never switched on by keep_up
pub static AIRPLANE: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Last SIM IMSI seen by status(), for provider/APN lookups without blocking.
static LAST_IMSI: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

fn pref(key: &str) -> Option<String> {
    if let Some(st) = crate::controller::shared() {
        if let Ok(s) = st.try_borrow() {
            return s.store.data.prefs.get(key).cloned();
        }
    }
    // Background threads have no UI state: read the saved preferences.
    let path = crate::store::Store::data_dir().join("data.json");
    let text = std::fs::read_to_string(path).ok()?;
    let v: serde_json::Value = serde_json::from_str(&text).ok()?;
    v.get("prefs")?.get(key)?.as_str().map(String::from)
}

/// Whether mobile data is enabled in the saved preferences.
pub fn data_enabled() -> bool {
    pref("t_dati").map(|v| v == "1").unwrap_or(false)
}

/// Called every few seconds with the modem status, on the modem thread.
/// ModemManager leaves the modem off ("disabled") after the PIN and never
/// looks again at a modem it found without a SIM: switch it on once the SIM
/// is ready, and look for a SIM put in while the phone is on
pub fn keep_up(st: &Status) {
    use std::sync::atomic::Ordering::Relaxed;
    use std::sync::Mutex;
    static LAST: Mutex<(u64, u64)> = Mutex::new((0, 0));
    if !st.present || AIRPLANE.load(Relaxed) {
        return;
    }
    let now = crate::keys::mono_secs();
    let mut last = LAST.lock().unwrap_or_else(|e| e.into_inner());
    // Ask the daemon to refresh SIM/network at most once a minute when the
    // modem is present but the SIM is missing.
    if st.failed == "sim-missing" && now.saturating_sub(last.1) >= 60 {
        last.1 = now;
        let _ = crate::modem_client::cmd("network");
    }
}

pub fn status() -> Status {
    let st = match crate::modem_client::cmd("status") {
        Ok(body) => body,
        Err(_) => return Status::default(),
    };
    let kv: HashMap<String, String> = st
        .lines()
        .filter_map(|l| l.split_once('='))
        .map(|(k, v)| (k.trim().to_string(), v.trim().to_string()))
        .collect();
    let net = crate::modem_client::cmd("network")
        .ok()
        .map(|b| {
            b.lines()
                .filter_map(|l| l.split_once('='))
                .map(|(k, v)| (k.trim().to_string(), v.trim().to_string()))
                .collect::<HashMap<_, _>>()
        })
        .unwrap_or_default();
    let sim = kv.get("sim").cloned().unwrap_or_default();
    let md = kv.get("modem").cloned().unwrap_or_else(|| "offline".into());
    let present = md != "offline";
    let lock = match sim.as_str() {
        "pin_required" => "sim-pin".to_string(),
        "puk_required" => "sim-puk".to_string(),
        _ => String::new(),
    };
    let csq = net.get("signal").and_then(|v| v.parse::<i32>().ok()).unwrap_or(-1);
    let imsi = net.get("imsi").cloned().unwrap_or_default();
    if !imsi.is_empty() {
        if let Ok(mut last) = LAST_IMSI.lock() {
            *last = imsi.clone();
        }
    }
    Status {
        present,
        operator: operator_label(net.get("operator").map(|s| s.as_str()).unwrap_or("")),
        signal: csq_percent(csq),
        state: net.get("state").cloned().unwrap_or_else(|| "unknown".into()),
        tech: net.get("rat").cloned().unwrap_or_default(),
        lock,
        retries: -1,
        sim: "modem".into(),
        failed: if sim == "absent" { "sim-missing".into() } else { String::new() },
        data: kv.get("data").cloned().unwrap_or_else(|| "down".into()),
        imsi,
        mode: net.get("mode").cloned().unwrap_or_else(|| kv.get("mode").cloned().unwrap_or_else(|| "auto".into())),
        cs: net.get("cs").cloned().unwrap_or_else(|| "unknown".into()),
    }
}

/// AT+CSQ reports 0..31 (99 = unknown); the UI uses 0..100 percent.
pub fn csq_percent(csq: i32) -> i32 {
    if (0..=31).contains(&csq) {
        csq * 100 / 31
    } else if (0..=100).contains(&csq) && csq > 31 {
        csq
    } else {
        0
    }
}

/// Some firmwares answer AT+COPS? with the numeric MCC+MNC ("25099")
/// even after AT+COPS=3,0. Turn it into the operator name when possible:
/// first from mobile-broadband-provider-info, then a small built-in table.
pub fn operator_in(xml: &str, mcc: &str, mnc: &str, lang: &str) -> Option<String> {
    let mnc_alt = mnc.trim_start_matches('0');
    for prov in xml.split("<provider").skip(1) {
        let prov = prov.split("</provider>").next().unwrap_or("");
        let Some(gsm) = prov.split("<gsm>").nth(1).map(|v| v.split("</gsm>").next().unwrap_or("")) else { continue };
        let matches = gsm.split("<network-id").skip(1).any(|n| {
            let get = |k: &str| n.split(&format!("{k}=\"")).nth(1).and_then(|v| v.split('"').next()).unwrap_or("");
            get("mcc") == mcc && (get("mnc") == mnc || get("mnc").trim_start_matches('0') == mnc_alt)
        });
        if !matches {
            continue;
        }
        let field = |marker: &str| {
            prov.split(marker)
                .nth(1)
                .and_then(|v| v.split("</name>").next())
                .map(|v| v.trim().to_string())
                .filter(|v| !v.is_empty())
        };
        if lang == "ru" {
            if let Some(name) = field("<name xml:lang=\"ru\">") {
                return Some(name);
            }
        }
        if let Some(name) = field("<name>") {
            return Some(name);
        }
    }
    None
}

pub fn operator_label(raw: &str) -> String {
    let s = raw.trim();
    if s.len() < 5 || !s.bytes().all(|b| b.is_ascii_digit()) {
        return s.to_string();
    }
    let (mcc, mnc) = s.split_at(3);
    if let Ok(xml) = std::fs::read_to_string("/usr/share/mobile-broadband-provider-info/serviceproviders.xml") {
        if let Some(name) = operator_in(&xml, mcc, mnc, &crate::i18n::current()) {
            return name;
        }
    }
    match s {
        "25099" | "25028" => "Beeline",
        "25001" => "MTS",
        "25002" => "MegaFon",
        "25011" => "Yota",
        "25020" => "Tele2",
        "25003" => "Rostelecom",
        _ => s,
    }
    .to_string()
}

pub fn status_from(kv: &HashMap<String, String>) -> Status {
    let get = |k: &str| kv.get(k).cloned().filter(|v| v != "--").unwrap_or_default();
    Status {
        present: true,
        operator: get("modem.3gpp.operator-name"),
        signal: get("modem.generic.signal-quality.value").parse().unwrap_or(0),
        state: get("modem.generic.state"),
        // all of them: on 5G over a 4G cell (NSA) the first is lte
        tech: (1..=4).filter_map(|i| kv.get(&format!("modem.generic.access-technologies.value[{i}]"))).filter(|v| *v != "--").cloned().collect::<Vec<_>>().join(","),
        lock: {
            let l = get("modem.generic.unlock-required");
            // the second PIN only protects a few settings of the card: with it
            // still closed the SIM works, so it is no lock
            if matches!(l.as_str(), "none" | "sim-pin2" | "sim-puk2") { String::new() } else { l }
        },
        retries: (1..=6)
            .filter_map(|i| kv.get(&format!("modem.generic.unlock-retries.value[{i}]")))
            .find_map(|v| {
                let l = get("modem.generic.unlock-required");
                let (name, n) = v.split_once(" (")?;
                (name.trim() == l).then(|| n.trim_end_matches(')').parse().ok()).flatten()
            })
            .unwrap_or(-1),
        sim: get("modem.generic.sim"),
        failed: get("modem.generic.state-failed-reason"),
        data: String::new(),
        imsi: String::new(),
        mode: String::new(),
        cs: String::new(),
    }
}

/// The network's name beside the bars: the best of what the modem uses
pub fn tech_label(tech: &str) -> &'static str {
    let t = tech.to_lowercase();
    let has = |names: &[&str]| names.iter().any(|n| t.contains(n));
    if has(&["5g"]) { "5G" }
    else if has(&["lte"]) { "4G" }
    else if has(&["hspa", "hsdpa", "hsupa", "umts", "evdo"]) { "3G" }
    else if has(&["edge", "gprs", "gsm"]) { "2G" }
    else { "" }
}

/// The SIM PIN: true when the SIM accepted it
pub fn unlock_pin(_sim: &str, pin: &str) -> bool {
    if pin.is_empty() || !pin.chars().all(|c| c.is_ascii_digit()) {
        return false;
    }
    crate::modem_client::cmd(&format!("sim unlock {pin}")).is_ok()
}

/// The PUK (after three wrong PINs) and a new PIN
pub fn unlock_puk(_sim: &str, puk: &str, new_pin: &str) -> bool {
    if !puk.chars().all(|c| c.is_ascii_digit()) || !new_pin.chars().all(|c| c.is_ascii_digit()) {
        return false;
    }
    crate::modem_client::cmd(&format!("sim unlock-puk {puk} {new_pin}")).is_ok()
}

/// GPS through the modem (QMI location): on or off
pub fn set_location(_on: bool) -> bool {
    // GNSS is provided by the helper/gnss path, not by modemd AT protocol.
    false
}

/// What ModemManager says about the position
#[derive(Debug, PartialEq)]
pub enum Fix {
    At(f64, f64),
    /// it runs the modem, its GPS has no position yet
    NotYet,
    /// it does not run the modem (no SIM: it gives up on it)
    NoModemManager,
}

/// `out`: `mmcli -m any --location-get -K`, None if it failed
pub fn from_mm(out: Option<&str>) -> Fix {
    let Some(out) = out else { return Fix::NoModemManager };
    let kv = parse_kv(out);
    let num = |k: &str| kv.get(k).and_then(|v| v.parse::<f64>().ok());
    match (num("modem.location.gps.latitude"), num("modem.location.gps.longitude")) {
        (Some(a), Some(b)) if a != 0.0 || b != 0.0 => Fix::At(a, b),
        _ => Fix::NotYet,
    }
}

/// The last fix, if the GPS has one: (latitude, longitude). Through
/// ModemManager when it runs the modem; without a SIM it gives up on the
/// modem, and the GPS is asked directly (cheip-helper modem gps-on). Never
/// both: a second LOC session made turning ModemManager's GPS on fail with
/// "LOC service: timeout", and it stayed off (phone, 12/15)
pub fn location() -> Option<(f64, f64)> {
    match from_mm(mmcli(&["-m", "any", "--location-get", "-K"]).as_deref()) {
        Fix::At(a, b) => Some((a, b)),
        Fix::NotYet => None,
        Fix::NoModemManager => gnss(),
    }
}

/// The GPS without ModemManager: asked to run (again) at most once a
/// minute, the last NMEA line read from what the helper writes
fn gnss() -> Option<(f64, f64)> {
    static ASKED: std::sync::Mutex<Option<std::time::Instant>> = std::sync::Mutex::new(None);
    {
        let mut a = ASKED.lock().unwrap_or_else(|e| e.into_inner());
        if a.is_none_or(|t| t.elapsed().as_secs() >= 60) {
            *a = Some(std::time::Instant::now());
            std::thread::spawn(|| {
                crate::system::helper(&["modem", "gps-on"]);
            });
        }
    }
    let f = std::path::Path::new("/run/cheip-gnss/nmea");
    // a fix older than half a minute is not where the phone is now
    let fresh = std::fs::metadata(f).and_then(|m| m.modified()).ok().and_then(|t| t.elapsed().ok()).is_some_and(|e| e.as_secs() < 30);
    if !fresh {
        return None;
    }
    nmea_fix(&std::fs::read_to_string(f).ok()?)
}

/// latitude and longitude of a GGA (with a fix) or RMC (valid) sentence
pub fn nmea_fix(line: &str) -> Option<(f64, f64)> {
    let p: Vec<&str> = line.trim().split(',').collect();
    let (lat, ns, lon, ew) = if p.first()?.ends_with("GGA") {
        if p.get(6)?.parse::<u32>().unwrap_or(0) == 0 {
            return None;
        }
        (p.get(2)?, p.get(3)?, p.get(4)?, p.get(5)?)
    } else if p.first()?.ends_with("RMC") {
        if *p.get(2)? != "A" {
            return None;
        }
        (p.get(3)?, p.get(4)?, p.get(5)?, p.get(6)?)
    } else {
        return None;
    };
    let deg = |v: &str, d: usize| -> Option<f64> {
        let whole: f64 = v.get(..d)?.parse().ok()?;
        let min: f64 = v.get(d..)?.parse().ok()?;
        Some(whole + min / 60.0)
    };
    let mut la = deg(lat, 2)?;
    let mut lo = deg(lon, 3)?;
    if *ns == "S" {
        la = -la;
    }
    if *ew == "W" {
        lo = -lo;
    }
    Some((la, lo))
}

#[cfg(test)]
mod gnss_tests {
    #[test]
    fn reads_a_fix() {
        let (la, lo) = super::nmea_fix("$GPGGA,123519,4543.530,N,00837.740,E,1,08,0.9,545.4,M,46.9,M,,*47").unwrap();
        assert!((la - 45.7255).abs() < 1e-3 && (lo - 8.629).abs() < 1e-3);
        assert!(super::nmea_fix("$GPGGA,,,,,,0,,,,,,,,*66").is_none());
        assert!(super::nmea_fix("$GPRMC,,V,,,,,,,,,,N*53").is_none());
    }

    #[test]
    fn modem_manager_answering_without_a_fix_is_no_fix_yet() {
        // the GPS straight over QMI only when ModemManager does not run the
        // modem: a second LOC session made turning its GPS on fail (12/15)
        let none = "modem.location.gps.latitude : --\nmodem.location.gps.longitude : --";
        assert_eq!(super::from_mm(Some(none)), super::Fix::NotYet);
        let zero = "modem.location.gps.latitude : 0\nmodem.location.gps.longitude : 0";
        assert_eq!(super::from_mm(Some(zero)), super::Fix::NotYet);
        let here = "modem.location.gps.latitude : 45.7255\nmodem.location.gps.longitude : 8.629";
        assert_eq!(super::from_mm(Some(here)), super::Fix::At(45.7255, 8.629));
        assert_eq!(super::from_mm(None), super::Fix::NoModemManager);
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Call {
    pub path: String,
    pub number: String,
    pub incoming: bool,
    pub state: String,
}

pub fn call_from(path: &str, kv: &HashMap<String, String>) -> Call {
    let get = |k: &str| kv.get(k).cloned().unwrap_or_default();
    Call {
        path: path.to_string(),
        number: get("call.properties.number"),
        incoming: get("call.properties.direction") == "incoming",
        state: get("call.properties.state"),
    }
}

static CALLS: std::sync::Mutex<Vec<Call>> = std::sync::Mutex::new(Vec::new());
static CALLS_EPOCH: AtomicU64 = AtomicU64::new(0);
static CALLS_LOG: std::sync::Mutex<String> = std::sync::Mutex::new(String::new());

fn calls_summary(list: &[Call]) -> String {
    list.iter()
        .map(|c| format!("{}:{}:{}:{}", c.path, if c.incoming { "in" } else { "out" }, c.state, c.number))
        .collect::<Vec<_>>()
        .join(";")
}

fn log_calls(list: &[Call]) {
    let summary = calls_summary(list);
    if let Ok(mut last) = CALLS_LOG.lock() {
        if *last != summary {
            *last = summary.clone();
            eprintln!("cheip-shell: calls [{summary}]");
        }
    }
}

/// Query the modem for the current call; safe to call off the UI thread only.
pub fn poll_calls() {
    let start_epoch = CALLS_EPOCH.load(Ordering::SeqCst);
    let Some(list) = query_calls() else { return };
    let mut cache = CALLS.lock().unwrap_or_else(|e| e.into_inner());
    if CALLS_EPOCH.load(Ordering::SeqCst) != start_epoch {
        return;
    }
    *cache = list;
    drop(cache);
    log_calls(&CALLS.lock().unwrap_or_else(|e| e.into_inner()));
}

/// Replace the cached calls from a local state-changing command.  Bumping the
/// epoch makes any modem poll that started before the command unable to
/// overwrite the fresh state (which otherwise makes a just-dialled call
/// disappear for one UI tick and get dropped by the call poll timer).
fn update_calls(list: Vec<Call>) {
    let mut cache = CALLS.lock().unwrap_or_else(|e| e.into_inner());
    CALLS_EPOCH.fetch_add(1, Ordering::SeqCst);
    *cache = list;
    log_calls(&cache);
}

fn query_calls() -> Option<Vec<Call>> {
    let body = crate::modem_client::cmd("call status").ok()?;
    let kv: HashMap<String, String> = body
        .lines()
        .filter_map(|l| l.split_once('='))
        .map(|(k, v)| (k.trim().to_string(), v.trim().to_string()))
        .collect();
    let state = kv.get("state").cloned().unwrap_or_default();
    if state.is_empty() || state == "idle" {
        return Some(vec![]);
    }
    Some(vec![Call {
        path: "call".into(),
        number: normalize_number(&kv.get("number").cloned().unwrap_or_default()),
        incoming: kv.get("incoming").map(|v| v == "1").unwrap_or(false),
        state,
    }])
}

/// Last call state polled by the background modem-call thread (never blocks UI).
pub fn calls() -> Vec<Call> {
    CALLS.lock().map(|c| c.clone()).unwrap_or_default()
}

/// Normalizza i numeri che la rete/il modem presentano senza `+`:
/// 7XXXXXXXXXX e 8XXXXXXXXXX (Russia) diventano +7XXXXXXXXXX; 00... -> +...
pub fn normalize_number(number: &str) -> String {
    let clean: String = number.chars().filter(|c| c.is_ascii_digit() || *c == '+' || *c == '*' || *c == '#').collect();
    if clean.is_empty() {
        return clean;
    }
    if clean.starts_with('+') {
        return clean;
    }
    if clean.starts_with("00") && clean.len() > 2 {
        return format!("+{}", &clean[2..]);
    }
    let digits = clean.chars().all(|c| c.is_ascii_digit());
    if digits && clean.len() == 11 && clean.starts_with('8') {
        return format!("+7{}", &clean[1..]);
    }
    if digits && clean.len() == 11 && clean.starts_with('7') {
        return format!("+{clean}");
    }
    clean
}

/// Avvia una chiamata, restituisce il percorso D-Bus
pub fn dial(number: &str) -> Option<String> {
    let clean = normalize_number(number);
    if clean.is_empty() {
        return None;
    }
    if let Err(e) = crate::modem_client::cmd(&format!("call dial {clean}")) {
        eprintln!("cheip-shell: call dial {clean} failed: {e}");
        return None;
    }
    update_calls(vec![Call {
        path: "call".into(),
        number: clean,
        incoming: false,
        state: "dialing".into(),
    }]);
    Some("call".to_string())
}

pub fn accept(_path: &str) -> bool {
    if let Err(e) = crate::modem_client::cmd("call answer") {
        eprintln!("cheip-shell: call answer failed: {e}");
        return false;
    }
    let mut cache = CALLS.lock().unwrap_or_else(|e| e.into_inner());
    CALLS_EPOCH.fetch_add(1, Ordering::SeqCst);
    if let Some(c) = cache.iter_mut().find(|c| c.state != "terminated" && c.state != "unknown") {
        c.state = "active".into();
    } else {
        cache.push(Call {
            path: "call".into(),
            number: String::new(),
            incoming: true,
            state: "active".into(),
        });
    }
    log_calls(&cache);
    true
}

/// A keypad tone during the call (IVR menus)
pub fn dtmf(_path: &str, tone: &str) -> bool {
    let d: String = tone.chars().filter(|c| c.is_ascii_digit() || *c == '*' || *c == '#').take(1).collect();
    if d.is_empty() {
        return false;
    }
    crate::modem_client::cmd(&format!("call dtmf {d}")).is_ok()
}

/// Puts the active call on hold, or brings the held one back
/// (ModemManager: hold the active calls, take the held or waiting one)
pub fn hold_swap() {
    // Not exposed by the minimal standalone AT daemon yet.
}

/// Microphone off during a call
pub fn set_mic_mute(on: bool) {
    crate::voice::mute(on);
}

/// Loudspeaker or earpiece during a call
pub fn set_speaker(on: bool) {
    crate::voice::route(on);
}

pub fn hangup(_path: &str) -> bool {
    if let Err(e) = crate::modem_client::cmd("call hangup") {
        eprintln!("cheip-shell: call hangup failed: {e}");
        return false;
    }
    update_calls(Vec::new());
    true
}

/// ModemManager keeps every ended call until it is deleted, and calls() asks
/// for each of them every second
pub fn forget_call(path: &str) {
    mmcli(&["-m", "any", &format!("--voice-delete-call={path}")]);
}

#[derive(Clone, Debug, PartialEq)]
pub struct Sms {
    pub path: String,
    pub number: String,
    pub text: String,
    /// RFC 3339 dal modem
    pub timestamp: String,
    pub outgoing: bool,
    /// Local path of an MMS attachment (image), empty for SMS/text MMS
    pub attachment: String,
}

pub fn sms_from(path: &str, kv: &HashMap<String, String>) -> Sms {
    let get = |k: &str| kv.get(k).cloned().unwrap_or_default();
    Sms {
        path: path.to_string(),
        number: get("sms.content.number"),
        text: get("sms.content.text"),
        timestamp: get("sms.properties.timestamp"),
        outgoing: get("sms.properties.pdu-type") == "submit",
        attachment: get("sms.content.attachment"),
    }
}

/// When an SMS was sent. ModemManager writes the time zone as short as it can,
/// "+01": RFC 3339 wants "+01:00"
pub fn sms_time(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    let short = b.len() == 22 && matches!(b[19], b'+' | b'-');
    let full = if short { format!("{s}:00") } else { s.to_string() };
    chrono::DateTime::parse_from_rfc3339(&full).ok().map(|d| d.timestamp())
}

/// SMS ricevuti completi presenti nel modem
pub fn received_sms() -> Vec<Sms> {
    let Ok(body) = crate::modem_client::cmd("sms list") else { return vec![] };
    let mut rows: BTreeMap<String, (String, String, String, String)> = BTreeMap::new();
    for line in body.lines() {
        let Some((k, v)) = line.split_once('=') else { continue };
        let Some(rest) = k.strip_prefix("sms.") else { continue };
        let Some((id, field)) = rest.split_once('.') else { continue };
        let e = rows.entry(id.to_string()).or_default();
        match field {
            "number" => e.0 = v.to_string(),
            "text" => e.1 = v.to_string(),
            "ts" => e.2 = v.to_string(),
            "attachment" => e.3 = v.to_string(),
            _ => {}
        }
    }
    rows.into_iter()
        .map(|(id, (number, text, timestamp, attachment))| Sms {
            path: id,
            number,
            text,
            timestamp,
            outgoing: false,
            attachment,
        })
        .collect()
}

pub fn delete_sms(path: &str) {
    let _ = crate::modem_client::cmd(&format!("sms delete {path}"));
}

/// mmcli separa i campi con la virgola e usa gli apici per i valori:
/// gli apici nel testo diventano apostrofi tipografici
pub fn sms_create_arg(number: &str, text: &str) -> String {
    let text = text.replace('\'', "\u{2019}");
    let number: String = number.chars().filter(|c| c.is_ascii_digit() || *c == '+').collect();
    format!("--messaging-create-sms=text='{text}',number='{number}'")
}

pub fn send_sms(number: &str, text: &str) -> bool {
    send_sms_retry(number, text, 1, std::time::Duration::ZERO)
}

/// Sends an SMS through the standalone modem daemon; when the network drops
/// the phone, the same message goes out again after a pause, up to `tries`.
/// Sends an MMS (text + optional attachment) via the standalone modem daemon.
pub fn send_mms(number: &str, text: &str, attach_path: &str) -> bool {
    let clean: String = number.chars().filter(|c| c.is_ascii_digit() || *c == '+').collect();
    let text = text.replace('\r', " ").replace('\n', " ");
    if clean.is_empty() {
        return false;
    }
    if attach_path.is_empty() {
        if text.is_empty() {
            return false;
        }
        return send_sms_retry(number, &text, 1, std::time::Duration::ZERO);
    }
    if attach_path.chars().any(|c| c.is_control() || c.is_whitespace()) {
        return false;
    }
    // Settings come from the Access Point Names screen when edited there;
    // untouched or empty fields fall back to the operator's SIM/provider data.
    let (dapn, dmmsc, dproxy, duser, dpass) = mms_defaults();
    let pick = |key: &str, default: String| -> String {
        pref(key).map(|v| v.trim().to_string()).filter(|v| !v.is_empty()).unwrap_or(default)
    };
    let apn = pick("apn_mms", dapn);
    let mmsc = pick("mmsc", dmmsc);
    let proxy = pick("mms_proxy", dproxy);
    let user = pick("mms_user", duser);
    let pass = pick("mms_pass", dpass);
    if apn.is_empty() || mmsc.is_empty() {
        return false;
    }
    let dash = |s: &str| if s.is_empty() { "-".to_string() } else { s.to_string() };
    let cmd = format!(
        "mms send {clean} {} {} {} {} {} {attach_path} {text}",
        dash(&apn), dash(&user), dash(&pass), dash(&mmsc), dash(&proxy)
    );
    crate::modem_client::cmd(&cmd).is_ok()
}

pub fn send_sms_retry(number: &str, text: &str, tries: u32, pause: std::time::Duration) -> bool {
    let clean: String = number.chars().filter(|c| c.is_ascii_digit() || *c == '+').collect();
    let text = text.replace('\r', " ").replace('\n', " ");
    if clean.is_empty() || text.is_empty() {
        return false;
    }
    for i in 0..tries.max(1) {
        if i > 0 {
            std::thread::sleep(pause);
        }
        if crate::modem_client::cmd(&format!("sms send {clean} {text}")).is_ok() {
            return true;
        }
    }
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    const MODEM: &str = "modem.generic.state                          : registered
modem.generic.signal-quality.value           : 67
modem.generic.access-technologies.value[1]   : lte
modem.3gpp.operator-name                     : TIM";

    #[test]
    fn operator_names_and_signal() {
        let xml = r#"<serviceproviders><country code="ru"><provider><name>Beeline</name><name xml:lang="ru">Билайн</name><gsm><network-id mcc="250" mnc="99"/></gsm></provider></country></serviceproviders>"#;
        assert_eq!(super::operator_in(xml, "250", "99", "en").as_deref(), Some("Beeline"));
        assert_eq!(super::operator_in(xml, "250", "99", "ru").as_deref(), Some("Билайн"));
        assert_eq!(super::operator_label("Beeline"), "Beeline");
        assert!(!super::operator_label("25099").is_empty());
        assert_eq!(super::csq_percent(31), 100);
        assert_eq!(super::csq_percent(0), 0);
        assert_eq!(super::csq_percent(99), 0);
    }

    #[test]
    fn modem_status() {
        let lock = |l: &str| status_from(&parse_kv(&format!("modem.generic.unlock-required : {l}"))).lock;
        assert_eq!((lock("none").as_str(), lock("sim-pin").as_str(), lock("sim-pin2").as_str()), ("", "sim-pin", ""));
        let s = status_from(&parse_kv(MODEM));
        assert_eq!(s.operator, "TIM");
        assert_eq!(s.signal, 67);
        assert_eq!(s.state, "registered");
        assert_eq!(s.tech, "lte");
        assert_eq!(tech_label(&s.tech), "4G");
        // 5G beside a 4G cell: both are listed, 4G first
        let nsa = status_from(&parse_kv(&format!("{MODEM}\nmodem.generic.access-technologies.value[2]   : 5gnr")));
        assert_eq!(tech_label(&nsa.tech), "5G");
        assert_eq!((tech_label("umts"), tech_label("edge"), tech_label("")), ("3G", "2G", ""));
    }

    #[test]
    fn call_and_paths() {
        let list = "    /org/freedesktop/ModemManager1/Call/3 incoming (ringing-in)\n";
        assert_eq!(parse_paths(list, "Call"), vec!["/org/freedesktop/ModemManager1/Call/3"]);
        let kv = parse_kv("call.properties.number    : +393331234567\ncall.properties.direction : incoming\ncall.properties.state     : ringing-in");
        let c = call_from("/x", &kv);
        assert!(c.incoming);
        assert_eq!(c.state, "ringing-in");
        assert_eq!(c.number, "+393331234567");
    }

    #[test]
    fn sms_parse_and_escape() {
        let kv = parse_kv("sms.content.number : +39333\nsms.content.text : Ci vediamo alle 8 : ok\nsms.properties.pdu-type : deliver\nsms.properties.timestamp : 2026-11-25T22:47:00+01:00");
        let s = sms_from("/s", &kv);
        assert_eq!(s.text, "Ci vediamo alle 8 : ok");
        assert!(!s.outgoing);
        assert_eq!(sms_create_arg("+39 333-1", "l'ora"), "--messaging-create-sms=text='l\u{2019}ora',number='+393331'");
    }

    #[test]
    fn sms_time_zones() {
        let t = Some(1798689706);
        assert_eq!(sms_time("2026-12-31T05:01:46+01"), t);
        assert_eq!(sms_time("2026-12-31T05:01:46+01:00"), t);
        assert_eq!(sms_time("2026-12-31T04:01:46Z"), t);
        assert_eq!(sms_time("2026-12-31T09:31:46+05:30"), t);
        assert_eq!(sms_time("2026-12-30T23:01:46-05"), t);
        assert_eq!(sms_time(""), None);
        assert_eq!(sms_time("--"), None);
    }

    #[test]
    fn sms_accents_come_back() {
        // what mmcli -K prints for "café à ü ñ, 5 € "ok"\n" (the euro sign is three bytes)
        let kv = parse_kv("sms.content.text : caf\\303\\251 \\303\\240 \\303\\274 \\303\\261, 5 \\342\\202\\254 \\\"ok\\\"\\nline2 back\\\\slash");
        assert_eq!(kv["sms.content.text"], "café à ü ñ, 5 € \"ok\"\nline2 back\\slash");
        assert_eq!(unescape("plain text"), "plain text");
        assert_eq!(unescape("end\\"), "end\\");
        // an octal escape followed by a digit: \0401 is a space then "1"
        assert_eq!(unescape("a\\0401"), "a 1");
    }
}

/// Mobile data: NetworkManager needs a mobile connection with the operator's
/// APN. Made once, from the operator code of the SIM and the public list of
/// APNs (mobile-broadband-provider-info): nothing to type for the owner
pub fn ensure_data_connection() -> bool {
    let have = Command::new("nmcli")
        .args(["-t", "-f", "NAME", "connection", "show"])
        .output()
        .map(|o| String::from_utf8_lossy(&o.stdout).lines().any(|l| l.trim() == "Mobile data"))
        .unwrap_or(false);
    if have {
        // A saved profile may be inactive after a modem restart: bring it up.
        return Command::new("nmcli")
            .args(["connection", "up", "Mobile data"])
            .output()
            .map(|o| o.status.success())
            .unwrap_or(false);
    }
    let up = |apn: &str| -> bool {
        let user = pref("apn_user").map(|v| v.trim().to_string()).unwrap_or_default();
        let pass = pref("apn_pass").map(|v| v.trim().to_string()).unwrap_or_default();
        let line = if user.is_empty() {
            format!("data up {apn}")
        } else if pass.is_empty() {
            format!("data up {apn} {user}")
        } else {
            format!("data up {apn} {user} {pass}")
        };
        crate::modem_client::cmd(&line).is_ok()
    };
    if let Some(apn) = pref("apn_internet").map(|v| v.trim().to_string()).filter(|v| !v.is_empty()) {
        return up(&apn);
    }
    if let Ok(apn) = std::env::var("FPLUS_T800_APN") {
        if !apn.is_empty() {
            return up(&apn);
        }
    }
    // T800 standalone modemd: derive the APN from the SIM IMSI (first five
    // digits are MCC+MNC) and the mobile-broadband-provider-info table.
    if let Ok(body) = crate::modem_client::cmd("network") {
        if let Some(imsi) = body.lines().find_map(|l| l.strip_prefix("imsi=")) {
            if let Some(apn) = apn_for(imsi.get(..5).unwrap_or("")) {
                return up(&apn);
            }
        }
    }
    up("internet")
}

/// Take down the T800 mobile data interface/route without tearing the bearer.
pub fn disconnect_data() -> bool {
    crate::modem_client::cmd("data down").is_ok()
}

/// Preferred radio mode: auto (LTE/3G/2G), lte, 3g or 2g.
pub fn set_network_mode(mode: &str) -> bool {
    crate::modem_client::cmd(&format!("network setmode {mode}")).is_ok()
}

pub fn provider_xml() -> String {
    std::fs::read_to_string("/usr/share/mobile-broadband-provider-info/serviceproviders.xml").unwrap_or_default()
}

fn last_imsi() -> String {
    LAST_IMSI.lock().map(|s| s.clone()).unwrap_or_default()
}

fn tag_in(block: &str, name: &str) -> String {
    block
        .split(&format!("<{name}>"))
        .nth(1)
        .and_then(|v| v.split(&format!("</{name}>")).next())
        .map(|v| v.trim().to_string())
        .unwrap_or_default()
}

fn gsm_matches(gsm: &str, mcc: &str, mnc: &str, mnc_alt: &str) -> bool {
    gsm.split("<network-id").skip(1).any(|n| {
        let get = |k: &str| n.split(&format!("{k}=\"")).nth(1).and_then(|v| v.split('"').next()).unwrap_or("");
        get("mcc") == mcc && (get("mnc") == mnc || get("mnc").trim_start_matches('0') == mnc_alt)
    })
}

/// (APN, user, password) of the SIM operator's internet APN from the provider table.
pub fn internet_defaults() -> (String, String, String) {
    let imsi = last_imsi();
    if imsi.len() < 5 {
        return (String::new(), String::new(), String::new());
    }
    let code = &imsi[..5];
    let (mcc, mnc) = code.split_at(3);
    let xml = provider_xml();
    internet_in(&xml, mcc, mnc).unwrap_or_default()
}

/// The default internet APN of the SIM in the modem, if known.
pub fn default_apn() -> String {
    internet_defaults().0
}

/// (APN, MMSC, MMS proxy, username, password) of the SIM's operator from
/// the provider table.  The operator's MMSC/proxy/credentials can be replaced
/// by the user in the Access Point Names settings.
pub fn mms_defaults() -> (String, String, String, String, String) {
    let imsi = last_imsi();
    if imsi.len() < 5 {
        return Default::default();
    }
    let code = &imsi[..5];
    let (mcc, mnc) = code.split_at(3);
    let xml = provider_xml();
    mms_in(&xml, mcc, mnc).unwrap_or_default()
}

/// Parse the first MMS APN block of a matching provider:
/// (APN, MMSC, proxy, username, password).
pub fn mms_in(xml: &str, mcc: &str, mnc: &str) -> Option<(String, String, String, String, String)> {
    let mnc_alt = mnc.trim_start_matches('0');
    for prov in xml.split("<provider").skip(1) {
        let prov = prov.split("</provider>").next().unwrap_or("");
        let Some(gsm) = prov.split("<gsm>").nth(1).and_then(|v| v.split("</gsm>").next()) else { continue };
        if !gsm_matches(gsm, mcc, mnc, mnc_alt) {
            continue;
        }
        let Some(pick) = gsm.split("<apn ").skip(1).find(|a| a.contains("usage type=\"mms\"")) else { continue };
        let Some(apn) = pick.split("value=\"").nth(1).and_then(|v| v.split('"').next()) else { continue };
        let mut mmsc = tag_in(pick, "mmsc");
        // The packaged provider database still has the generic "http://mms"
        // for Beeline RU; the operator's current MMS profile uses the FQDN.
        if mcc == "250" && mnc == "99" && mmsc == "http://mms" {
            mmsc = "http://mms.beeline.ru".to_string();
        }
        return Some((apn.to_string(), mmsc, tag_in(pick, "mmsproxy"), tag_in(pick, "username"), tag_in(pick, "password")));
    }
    None
}

/// (APN, username, password) of an operator (MCC+MNC, "22201") from
/// serviceproviders.xml; the first one marked for internet, or the first one.
pub fn internet_in(xml: &str, mcc: &str, mnc: &str) -> Option<(String, String, String)> {
    let mnc_alt = mnc.trim_start_matches('0');
    for prov in xml.split("<provider").skip(1) {
        let prov = prov.split("</provider>").next().unwrap_or("");
        let Some(gsm) = prov.split("<gsm>").nth(1).and_then(|s| s.split("</gsm>").next()) else { continue };
        if !gsm_matches(gsm, mcc, mnc, mnc_alt) {
            continue;
        }
        let apns: Vec<&str> = gsm.split("<apn ").skip(1).collect();
        let pick = apns.iter().find(|a| a.contains("<usage type=\"internet\"")).or(apns.first())?;
        let apn = pick.split("value=\"").nth(1).and_then(|v| v.split('"').next())?;
        return Some((apn.to_string(), tag_in(pick, "username"), tag_in(pick, "password")));
    }
    None
}

/// The internet APN of an operator (MCC+MNC, "22201") from
/// serviceproviders.xml; the first one marked for internet, or the first one
pub fn apn_for(code: &str) -> Option<String> {
    if code.len() < 5 {
        return None;
    }
    let (mcc, mnc) = code.split_at(3);
    let xml = std::fs::read_to_string("/usr/share/mobile-broadband-provider-info/serviceproviders.xml").ok()?;
    apn_in(&xml, mcc, mnc)
}

pub fn apn_in(xml: &str, mcc: &str, mnc: &str) -> Option<String> {
    internet_in(xml, mcc, mnc).map(|v| v.0)
}

#[cfg(test)]
mod apn_tests {
    #[test]
    fn finds_internet_and_mms_credentials() {
        let xml = r#"<serviceproviders><country code="ru">
            <provider><name>Beeline</name><gsm>
            <network-id mcc="250" mnc="99"/>
            <apn value="internet.beeline.ru"><usage type="internet"/>
                <username>beeline</username><password>beeline</password></apn>
            <apn value="mms.beeline.ru"><usage type="mms"/>
                <username>beeline</username><password>beeline</password>
                <mmsc>http://mms</mmsc><mmsproxy>192.168.94.23:8080</mmsproxy></apn>
            </gsm></provider></country></serviceproviders>"#;
        assert_eq!(super::internet_in(xml, "250", "99"), Some(("internet.beeline.ru".into(), "beeline".into(), "beeline".into())));
        assert_eq!(
            super::mms_in(xml, "250", "99"),
            Some(("mms.beeline.ru".into(), "http://mms.beeline.ru".into(), "192.168.94.23:8080".into(), "beeline".into(), "beeline".into()))
        );
    }

    #[test]
    fn finds_internet_apn() {
        let xml = r#"<serviceproviders><country code="it">
            <provider><name>CDMA Only</name><cdma><sid value="1"/></cdma></provider>
            <provider><name>TIM</name><gsm>
            <network-id mcc="222" mnc="01"/>
            <apn value="wap.tim.it"><usage type="wap"/></apn>
            <apn value="ibox.tim.it"><usage type="internet"/></apn></gsm></provider>
            <provider><name>Iliad</name><gsm><network-id mcc="222" mnc="50"/><apn value="iliad"><usage type="internet"/></apn></gsm></provider>
            </country></serviceproviders>"#;
        assert_eq!(super::apn_in(xml, "222", "01").as_deref(), Some("ibox.tim.it"));
        assert_eq!(super::apn_in(xml, "222", "50").as_deref(), Some("iliad"));
        assert_eq!(super::apn_in(xml, "222", "99"), None);
    }
}
