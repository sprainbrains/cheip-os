//! Call audio. On Qualcomm the modem hands the call to the ADSP (CS voice)
//! and q6voice routes it to the codec. On the MT6771 tablet the AFE routes
//! the modem PCM directly to the MT6358 codec, and opening the Hostless
//! Speech front end enables the PCM2/ADDA paths. In both cases the voice
//! front end only runs while its PCM is open, so cheip-voice holds the
//! playback and capture streams open for the length of the call.

use std::process::{Child, Command};
use std::sync::Mutex;

static HOLDER: Mutex<Option<Child>> = Mutex::new(None);

const COMMON: &[(&str, &str)] = &[
    // DSP: voice to the codec port, codec port to voice
    ("SLIMBUS_0_RX Voice Mixer CS-Voice", "1"),
    ("CS-Voice Capture Mixer SLIMBUS_0_TX", "1"),
    // Codec: the SLIMbus channels of AIF1, both ways
    ("SLIM RX1 MUX", "AIF1_PB"),
    ("SLIM RX2 MUX", "AIF1_PB"),
    ("AIF1_CAP Mixer SLIM TX1", "1"),
    ("AIF1_CAP Mixer SLIM TX2", "1"),
    ("SLIM TX1 MUX", "DEC1"),
    ("SLIM TX2 MUX", "DEC2"),
    ("RX1 Digital Volume", "84"),
    ("RX2 Digital Volume", "84"),
    ("DEC1 Volume", "84"),
    ("DEC2 Volume", "84"),
    ("ADC1 Volume", "6"),
];

const MIC_ON: &[(&str, &str)] = &[("DEC1 MUX", "ADC1"), ("DEC2 MUX", "ADC1")];
const MIC_OFF: &[(&str, &str)] = &[("DEC1 MUX", "ZERO"), ("DEC2 MUX", "ZERO")];

const MARTINI_COMMON: &[(&str, &str)] = &[
    // DSP: CS-Voice to and from the SLIMbus back end (per-route below)
    ("CS-Voice Capture Mixer SLIMBUS_0_TX", "1"),
    // Codec/amp levels for a call (Lumia 930 WCD9320 + TAS2552)
    ("RX1 Digital Volume", "84"),
    ("Earpiece Volume", "6"),
    ("Capture Digital Volume", "124"),
];

fn has_control(card: u32, name: &str) -> bool {
    Command::new("amixer")
        .args(["-c", &card.to_string(), "cget", &format!("name={name}")])
        .output()
        .map(|o| o.status.success())
        .unwrap_or(false)
}

/// Lumia 930 (martini) style card: abstract DAPM pin switches instead of the
/// WCD9306 mixer controls of the Lumia 735.
fn is_martini_voice(card: u32) -> bool {
    has_control(card, "Loudspeaker Switch")
        && has_control(card, "Earpiece Switch")
        && !has_control(card, "RX1 MIX1 INP1")
}

fn martini_route(card: u32, speaker: bool) {
    if speaker {
        cset(card, &[
            ("SEC_MI2S_RX Voice Mixer CS-Voice", "1"),
            ("SLIMBUS_0_RX Voice Mixer CS-Voice", "0"),
            ("Earpiece Switch", "0"),
            ("Loudspeaker Switch", "1"),
            ("Loudspeaker Mute", "0"),
        ]);
    } else {
        cset(card, &[
            ("SLIMBUS_0_RX Voice Mixer CS-Voice", "1"),
            ("SEC_MI2S_RX Voice Mixer CS-Voice", "0"),
            ("Earpiece Switch", "1"),
        ]);
    }
}

const EARPIECE_ON: &[(&str, &str)] = &[
    ("RX1 MIX1 INP1", "RX1"),
    ("RX1 MIX1 INP2", "RX2"),
    ("CLASS_H_DSM MUX", "RX_HPHL"),
    ("DAC1 Switch", "1"),
];
const EARPIECE_OFF: &[(&str, &str)] = &[("DAC1 Switch", "0"), ("RX1 MIX1 INP1", "ZERO"), ("RX1 MIX1 INP2", "ZERO")];

const SPEAKER_ON: &[(&str, &str)] = &[
    ("RX3 MIX1 INP1", "RX1"),
    ("RX3 MIX1 INP2", "RX2"),
    ("RX3 Digital Volume", "78"),
    ("CLASS_H_DSM MUX", "RX_SPKR"),
    ("SPK DRV Volume", "7"),
    ("SPK DAC Switch", "1"),
];
const SPEAKER_OFF: &[(&str, &str)] = &[("SPK DAC Switch", "0"), ("RX3 MIX1 INP1", "ZERO"), ("RX3 MIX1 INP2", "ZERO")];

const STOP: &[(&str, &str)] = &[
    ("SLIMBUS_0_RX Voice Mixer CS-Voice", "0"),
    ("CS-Voice Capture Mixer SLIMBUS_0_TX", "0"),
];

const SDM_COMMON: &[(&str, &str)] = &[
    ("CS-Voice Capture Mixer LPI_MI2S_TX_3", "1"),
    ("Digital CIC1 MUX", "AMIC"),
    ("Digital DEC1 MUX", "ADC1"),
    ("ADC1 Volume", "5"),
    ("Digital TX1 Digital Volume", "96"),
    ("Digital RX1 Mute Switch", "0"),
    ("Digital RX1 Digital Volume", "88"),
];
const SDM_MIC_ON: &[(&str, &str)] = &[("Digital DEC1 MUX", "ADC1")];
const SDM_MIC_OFF: &[(&str, &str)] = &[("Digital DEC1 MUX", "ZERO")];
const SDM_EARPIECE_ROUTE: &[(&str, &str)] = &[
    ("PRI_MI2S_RX Voice Mixer CS-Voice", "0"),
    ("LPI_MI2S_RX_0 Voice Mixer CS-Voice", "1"),
    ("Digital RX1 MIX1 INP1", "RX1"),
    ("EAR_S", "Switch"),
];
const SDM_SPEAKER_ROUTE: &[(&str, &str)] = &[
    ("EAR_S", "ZERO"),
    ("LPI_MI2S_RX_0 Voice Mixer CS-Voice", "0"),
    ("PRI_MI2S_RX Voice Mixer CS-Voice", "1"),
    ("Speaker Volume", "6"),
    ("Digital Volume", "96"),
];
const SDM_STOP: &[(&str, &str)] = &[
    ("EAR_S", "ZERO"),
    ("PRI_MI2S_RX Voice Mixer CS-Voice", "0"),
    ("LPI_MI2S_RX_0 Voice Mixer CS-Voice", "0"),
    ("CS-Voice Capture Mixer LPI_MI2S_TX_3", "0"),
    ("PRI_MI2S_RX Audio Mixer MultiMedia1", "1"),
];

// MT6771 (Fplus T800): Hostless Speech FE, modem on PCM2, MT6358 codec.
// The tablet has only the loudspeaker, so both call routes use it.
const MT6771_ROUTE: &[(&str, &str)] = &[
    // Modem downlink (PCM2 capture) -> ADDA left/right DAC
    ("ADDA_DL_CH1 PCM_2_CAP_CH1", "on"),
    ("ADDA_DL_CH2 PCM_2_CAP_CH1", "on"),
    // MT6358 ADC (microphone) -> modem uplink (PCM2 playback)
    ("PCM_2_PB_CH1 ADDA_UL_CH1", "on"),
    ("PCM_2_PB_CH2 ADDA_UL_CH2", "on"),
    // PCM1 is the other modem interface; keep it out of the call path
    ("ADDA_DL_CH1 PCM_1_CAP_CH1", "off"),
    ("ADDA_DL_CH2 PCM_1_CAP_CH1", "off"),
    ("PCM_1_PB_CH1 ADDA_UL_CH1", "off"),
    ("PCM_1_PB_CH2 ADDA_UL_CH2", "off"),
    ("DAC In Mux", "Normal Path"),
    ("HPL Mux", "LoudSPK Playback"),
    ("HPR Mux", "LoudSPK Playback"),
    ("Speaker Switch", "on"),
    ("Mic Type Mux", "ACC"),
    ("PGA L Mux", "AIN0"),
    ("PGA R Mux", "AIN1"),
    ("ADC L Mux", "Left Preamplifier"),
    ("ADC R Mux", "Right Preamplifier"),
];
const MT6771_LEVELS: &[(&str, &str)] = &[
    ("Speaker", "on"),
    ("PGA", "3"),
    ("Headphone", "12"),
    ("Lineout", "12"),
];
const MT6771_STOP: &[(&str, &str)] = &[
    ("ADDA_DL_CH1 PCM_2_CAP_CH1", "off"),
    ("ADDA_DL_CH2 PCM_2_CAP_CH1", "off"),
    ("PCM_2_PB_CH1 ADDA_UL_CH1", "off"),
    ("PCM_2_PB_CH2 ADDA_UL_CH2", "off"),
];

// The MT6358 analog microphone reaches the modem through the two ADDA UL
// mixers of the PCM_2 playback path.  Lowering the PGA gain alone leaves
// the microphone audible at 0 dB (and leaves the other mic/ADC channel
// connected), so mute must disconnect both AFE uplink mixers as well.
const MT6771_MIC_ON: &[(&str, &str)] = &[
    ("PCM_2_PB_CH1 ADDA_UL_CH1", "on"),
    ("PCM_2_PB_CH2 ADDA_UL_CH2", "on"),
    ("PCM_1_PB_CH1 ADDA_UL_CH1", "on"),
    ("PCM_1_PB_CH2 ADDA_UL_CH2", "on"),
    ("ADDA_DL_CH1 ADDA_UL_CH1", "off"),
    ("ADDA_DL_CH2 ADDA_UL_CH2", "off"),
    ("Mic Type Mux", "ACC"),
    ("ADC L Mux", "Left Preamplifier"),
    ("ADC R Mux", "Right Preamplifier"),
];
const MT6771_MIC_OFF: &[(&str, &str)] = &[
    ("PCM_2_PB_CH1 ADDA_UL_CH1", "off"),
    ("PCM_2_PB_CH2 ADDA_UL_CH2", "off"),
    ("PCM_1_PB_CH1 ADDA_UL_CH1", "off"),
    ("PCM_1_PB_CH2 ADDA_UL_CH2", "off"),
    ("ADDA_DL_CH1 ADDA_UL_CH1", "off"),
    ("ADDA_DL_CH2 ADDA_UL_CH2", "off"),
    ("ADDA_DL_CH1 ADDA_UL_CH2", "off"),
    ("ADDA_DL_CH2 ADDA_UL_CH1", "off"),
    ("UL1_CH1 ADDA_UL_CH1", "off"),
    ("UL1_CH2 ADDA_UL_CH2", "off"),
    ("UL2_CH1 ADDA_UL_CH1", "off"),
    ("UL2_CH2 ADDA_UL_CH2", "off"),
    ("UL2_CH1 I2S2_CH1", "off"),
    ("UL2_CH2 I2S2_CH2", "off"),
    ("UL3_CH1 ADDA_UL_CH1", "off"),
    ("UL3_CH2 ADDA_UL_CH2", "off"),
    ("UL4_CH1 ADDA_UL_CH1", "off"),
    ("UL4_CH2 ADDA_UL_CH2", "off"),
    ("UL_MONO_1_CH1 ADDA_UL_CH1", "off"),
    ("UL_MONO_1_CH1 ADDA_UL_CH2", "off"),
    ("Mic Type Mux", "Idle"),
    ("ADC L Mux", "Idle"),
    ("ADC R Mux", "Idle"),
];

/// True only when both SDM660 LPI_MI2S CS-Voice mixer controls are present.
pub fn has_sdm660_voice_controls(scontrols: &str) -> bool {
    scontrols.contains("LPI_MI2S_RX_0 Voice Mixer CS-Voice")
        && scontrols.contains("CS-Voice Capture Mixer LPI_MI2S_TX_3")
}

/// True only when both MT6771 MT6358 voice routing mixers are present.
pub fn has_mt6771_voice_controls(scontrols: &str) -> bool {
    scontrols.contains("ADDA_DL_CH1 PCM_2_CAP_CH1")
        && scontrols.contains("PCM_2_PB_CH1 ADDA_UL_CH1")
}

fn mixer_controls(card: u32) -> String {
    Command::new("amixer")
        .args(["-c", &card.to_string(), "scontrols"])
        .output()
        .map(|o| String::from_utf8_lossy(&o.stdout).into_owned())
        .unwrap_or_default()
}

fn is_sdm_voice(card: u32) -> bool {
    has_sdm660_voice_controls(&mixer_controls(card))
}

fn is_mt6771_voice(card: u32) -> bool {
    has_mt6771_voice_controls(&mixer_controls(card))
}

/// Card and device of the voice front end, from /proc/asound/pcm
/// ("00-04: CS-Voice (*) :  : playback 1 : capture 1" on Qualcomm,
///  "00-03: Hostless_Speech (*) :  : playback 1 : capture 1" on MT6771)
pub fn voice_pcm(list: &str) -> Option<(u32, u32)> {
    let line = list.lines().find(|l| l.contains("CS-Voice") || l.contains("Hostless_Speech"))?;
    let (c, d) = line.split(':').next()?.trim().split_once('-')?;
    Some((c.parse().ok()?, d.parse().ok()?))
}

fn amixer_batch(card: u32, script: &str) {
    // one amixer for the whole list (stdin batch), so a route change is quick
    if let Ok(mut child) = Command::new("amixer")
        .args(["-q", "-c", &card.to_string(), "-s"])
        .stdin(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .spawn()
    {
        if let Some(mut stdin) = child.stdin.take() {
            use std::io::Write;
            let _ = stdin.write_all(script.as_bytes());
        }
        let _ = child.wait();
    }
}

fn cset(card: u32, list: &[(&str, &str)]) {
    let mut script = String::new();
    for (name, val) in list {
        // Quote multi-word enum values ("LoudSPK Playback", "Normal Path"):
        // in amixer's -s script mode an unquoted space truncates the value.
        script.push_str(&format!("cset name='{name}' '{val}'\n"));
    }
    amixer_batch(card, &script);
}

fn sset(card: u32, list: &[(&str, &str)]) {
    let mut script = String::new();
    for (name, val) in list {
        script.push_str(&format!("sset '{name}',0 {val}\n"));
    }
    amixer_batch(card, &script);
}

fn pcm() -> Option<(u32, u32)> {
    voice_pcm(&std::fs::read_to_string("/proc/asound/pcm").ok()?)
}

/// Call audio on, through the earpiece or the loudspeaker. Safe to call again.
pub fn start(speaker: bool) {
    let Some((card, dev)) = pcm() else { return };
    let mut h = HOLDER.lock().unwrap();
    if let Some(c) = h.as_mut() {
        if matches!(c.try_wait(), Ok(None)) {
            drop(h);
            route(speaker);
            return;
        }
    }
    if is_sdm_voice(card) {
        cset(card, SDM_COMMON);
        cset(card, if speaker { SDM_SPEAKER_ROUTE } else { SDM_EARPIECE_ROUTE });
    } else if is_mt6771_voice(card) {
        // Set the route and analog gains before opening Hostless_Speech:
        // the codec latches its gains when the PCM starts.
        cset(card, MT6771_ROUTE);
        sset(card, MT6771_LEVELS);
    } else if is_martini_voice(card) {
        cset(card, MARTINI_COMMON);
        martini_route(card, speaker);
    } else {
        cset(card, COMMON);
        cset(card, MIC_ON);
        cset(card, if speaker { EARPIECE_OFF } else { SPEAKER_OFF });
        cset(card, if speaker { SPEAKER_ON } else { EARPIECE_ON });
    }
    let bin = if std::path::Path::new("/usr/libexec/cheip/voice-hold").exists() {
        "/usr/libexec/cheip/voice-hold"
    } else {
        "/usr/libexec/cheip-voice"
    };
    *h = Command::new(bin).arg(format!("hw:{card},{dev}")).spawn().ok();
}

/// Earpiece or loudspeaker during the call
pub fn route(speaker: bool) {
    let Some((card, _)) = pcm() else { return };
    if is_sdm_voice(card) {
        cset(card, if speaker { SDM_SPEAKER_ROUTE } else { SDM_EARPIECE_ROUTE });
    } else if is_mt6771_voice(card) {
        // No earpiece on the tablet: both call routes use the loudspeaker.
    } else if is_martini_voice(card) {
        martini_route(card, speaker);
    } else if speaker {
        cset(card, EARPIECE_OFF);
        cset(card, SPEAKER_ON);
    } else {
        cset(card, SPEAKER_OFF);
        cset(card, EARPIECE_ON);
    }
}

pub fn mute(on: bool) {
    let Some((card, _)) = pcm() else { return };
    if is_sdm_voice(card) {
        cset(card, if on { SDM_MIC_OFF } else { SDM_MIC_ON });
    } else if is_mt6771_voice(card) {
        cset(card, if on { MT6771_MIC_OFF } else { MT6771_MIC_ON });
        sset(card, &[("PGA", if on { "0" } else { "3" })]);
    } else if is_martini_voice(card) {
        cset(card, &[("Capture Digital Volume", if on { "0" } else { "124" })]);
    } else {
        cset(card, if on { MIC_OFF } else { MIC_ON });
    }
}

pub fn stop() {
    if let Some(mut c) = HOLDER.lock().unwrap().take() {
        let _ = c.kill();
        let _ = c.wait();
    }
    let Some((card, _)) = pcm() else { return };
    if is_sdm_voice(card) {
        cset(card, SDM_STOP);
    } else if is_mt6771_voice(card) {
        cset(card, MT6771_STOP);
        sset(card, &[("PGA", "3")]);
    } else if is_martini_voice(card) {
        cset(card, &[
            ("SLIMBUS_0_RX Voice Mixer CS-Voice", "0"),
            ("SEC_MI2S_RX Voice Mixer CS-Voice", "0"),
            ("CS-Voice Capture Mixer SLIMBUS_0_TX", "0"),
            ("Earpiece Switch", "0"),
            ("Capture Digital Volume", "124"),
        ]);
    } else {
        cset(card, STOP);
        cset(card, EARPIECE_OFF);
        cset(card, SPEAKER_OFF);
        cset(card, MIC_OFF);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_voice_pcm() {
        let l = "00-00: MultiMedia1 (*) :  : playback 1\n00-01: MultiMedia2 (*) :  : capture 1\n00-04: CS-Voice (*) :  : playback 1 : capture 1\n";
        assert_eq!(voice_pcm(l), Some((0, 4)));
        assert_eq!(voice_pcm("00-00: MultiMedia1 (*) :  : playback 1\n"), None);
        let mtk = "00-00: Playback_1 (*) :  : playback 1\n00-01: Capture_1 (*) :  : capture 1\n00-03: Hostless_Speech (*) :  : playback 1 : capture 1\n";
        assert_eq!(voice_pcm(mtk), Some((0, 3)));
    }

    #[test]
    fn detects_sdm660_voice_controls_only_when_both_exist() {
        let sdm = "Simple mixer control 'LPI_MI2S_RX_0 Voice Mixer CS-Voice',0\nSimple mixer control 'CS-Voice Capture Mixer LPI_MI2S_TX_3',0\n";
        let lumia = "Simple mixer control 'SLIMBUS_0_RX Voice Mixer CS-Voice',0\nSimple mixer control 'CS-Voice Capture Mixer SLIMBUS_0_TX',0\n";
        let partial = "Simple mixer control 'LPI_MI2S_RX_0 Voice Mixer CS-Voice',0\n";
        assert!(has_sdm660_voice_controls(sdm));
        assert!(!has_sdm660_voice_controls(lumia));
        assert!(!has_sdm660_voice_controls(partial));
    }

    #[test]
    fn detects_mt6771_voice_controls_only_when_both_exist() {
        let mtk = "Simple mixer control 'ADDA_DL_CH1 PCM_2_CAP_CH1',0\nSimple mixer control 'PCM_2_PB_CH1 ADDA_UL_CH1',0\n";
        let lumia = "Simple mixer control 'SLIMBUS_0_RX Voice Mixer CS-Voice',0\nSimple mixer control 'CS-Voice Capture Mixer SLIMBUS_0_TX',0\n";
        let partial = "Simple mixer control 'ADDA_DL_CH1 PCM_2_CAP_CH1',0\n";
        assert!(has_mt6771_voice_controls(mtk));
        assert!(!has_mt6771_voice_controls(partial));
        assert!(!has_mt6771_voice_controls(lumia));
    }
}
