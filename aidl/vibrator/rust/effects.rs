// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! The waveform tables and gain math of the vibrator HAL, kept free of binder so they are tested
//! on the host. Same values as `aidl/vibrator/Vibrator.cpp`.

/// The SiH688x and Awinic drivers turn an FF magnitude into a gain of 30..128 with
/// (magnitude - 0x3fff) / 128, so 0x3fff and below all play at the floor of 30.
pub const LIGHT_MAGNITUDE: u16 = 0x3fff;
/// The full FF gain
pub const STRONG_MAGNITUDE: u16 = 0x7fff;
const MIN_GAIN: i32 = 30;
const MAX_GAIN: i32 = 128;

/// The longest delay before a primitive
pub const COMPOSE_DELAY_MAX_MS: i32 = 1000;
/// The most primitives in one composition
pub const COMPOSE_SIZE_MAX: i32 = 256;
/// The SiH driver starts a RAM waveform 6..14 ms after the request (kernel log of 123 plays,
/// median 8 ms), and its stop only waits for the first 10 ms of a waveform. Reported lengths and
/// the steps of a composition include this latency, so that the next stop comes after the
/// waveform has played out instead of cutting its last few ms.
pub const START_LATENCY_MS: i32 = 14;
/// Gap between the two pulses of Effect::DOUBLE_CLICK (HyperOS alert wave 8 is a single pulse).
pub const DOUBLE_CLICK_GAP_MS: i32 = 50;

/// Waveforms in aw8697_haptic.bin, which both drivers load into the chip's RAM. A FF_PERIODIC
/// custom effect with ID n plays waveform n. Clicks and ticks play waveform 3, the closest to
/// resonance (HyperOS plays it for an ordinary tap too: sys.haptic.tap.normal=3).
pub const WAVE_TICK: i16 = 3;
/// The heavy click waveform
pub const WAVE_HEAVY: i16 = 5;
/// HEAVY_CLICK (long press) and DOUBLE_CLICK (reject, alerts) follow HyperOS's own table in odm
/// build.prop: sys.haptic.long.press=0 and sys.haptic.alert=8.
pub const WAVE_LONG_PRESS: i16 = 0;
/// The alert waveform
pub const WAVE_ALERT: i16 = 8;
/// FrameworkOverlayOnyx sends keyboard keys as TEXTURE_TICK and toggles as POP:
/// sys.haptic.keyboard=7 and sys.haptic.switch=9. This is the keyboard key waveform.
pub const WAVE_KEYBOARD: i16 = 7;
/// The toggle (POP) waveform
pub const WAVE_SWITCH: i16 = 9;

/// A CLICK primitive at this scale or above plays at full gain (HyperOS plays every UI tap at full
/// amplitude). Lighter clicks, and the LOW_TICK and LIGHT_TICK textures, keep their scale.
pub const FULL_GAIN_CLICK_SCALE: f32 = 0.5;

/// Lengths of RAM waveforms 0..9, rounded up.
pub const WAVE_LENGTH_MS: [i32; 10] = [15, 19, 18, 16, 16, 18, 13, 13, 20, 18];

/// One RAM waveform played as part of a primitive.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct WaveStep {
    /// The RAM waveform
    pub wave_id: i16,
    /// Its share of the primitive's scale
    pub gain: f32,
    /// How long it plays, before the start latency
    pub duration_ms: i32,
}

const fn tick(gain: f32) -> WaveStep {
    WaveStep { wave_id: WAVE_TICK, gain, duration_ms: 18 }
}

/// The primitives, by their AIDL value (CompositePrimitive).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Primitive {
    /// CompositePrimitive::Noop
    Noop,
    /// CompositePrimitive::Click
    Click,
    /// CompositePrimitive::Thud
    Thud,
    /// CompositePrimitive::Spin
    Spin,
    /// CompositePrimitive::QuickRise
    QuickRise,
    /// CompositePrimitive::SlowRise
    SlowRise,
    /// CompositePrimitive::QuickFall
    QuickFall,
    /// CompositePrimitive::LightTick
    LightTick,
    /// CompositePrimitive::LowTick
    LowTick,
}

impl Primitive {
    /// The supported primitive with this AIDL value.
    pub fn from_aidl(value: i32) -> Option<Self> {
        Some(match value {
            0 => Self::Noop,
            1 => Self::Click,
            2 => Self::Thud,
            3 => Self::Spin,
            4 => Self::QuickRise,
            5 => Self::SlowRise,
            6 => Self::QuickFall,
            7 => Self::LightTick,
            8 => Self::LowTick,
            _ => return None,
        })
    }

    /// The waveforms the primitive plays. The ramps are trains of the resonant tick with a rising
    /// or falling gain.
    pub fn steps(self) -> Vec<WaveStep> {
        match self {
            Self::Noop => Vec::new(),
            Self::Click | Self::LightTick => vec![tick(1.0)],
            Self::Thud => vec![WaveStep { wave_id: WAVE_HEAVY, gain: 1.0, duration_ms: 18 }, tick(0.5)],
            Self::Spin => vec![tick(0.5), tick(0.75), tick(1.0), tick(1.0), tick(0.75), tick(0.5)],
            Self::QuickRise => vec![tick(0.3), tick(0.45), tick(0.6), tick(0.75), tick(0.9), tick(1.0)],
            Self::SlowRise => {
                const STEPS: i32 = 14;
                (0..STEPS).map(|i| tick(0.25 + 0.75 * i as f32 / (STEPS - 1) as f32)).collect()
            }
            Self::QuickFall => vec![tick(1.0), tick(0.75), tick(0.5), tick(0.3)],
            Self::LowTick => vec![WaveStep { wave_id: WAVE_TICK, gain: 1.0, duration_ms: 12 }],
        }
    }

    /// The length reported for the primitive, start latency included.
    pub fn duration_ms(self) -> i32 {
        self.steps().iter().map(|s| s.duration_ms + START_LATENCY_MS).sum()
    }
}

/// The supported effects (Effect values), in the order getSupportedEffects lists them:
/// CLICK, DOUBLE_CLICK, TICK, THUD, POP, HEAVY_CLICK, TEXTURE_TICK.
pub const SUPPORTED_EFFECTS: [i32; 7] = [0, 1, 2, 3, 4, 5, 21];
/// Effect::DOUBLE_CLICK
pub const EFFECT_DOUBLE_CLICK: i32 = 1;

/// The RAM waveform an effect plays. The effects are waveforms 0..5 in Effect order, except
/// CLICK, TICK and POP, which play the tick waveform, and THUD, which plays the heavy click
/// (chosen by feel: Gboard plays THUD for every key).
pub fn effect_wave(effect: i32) -> i16 {
    match effect {
        5 => WAVE_LONG_PRESS, // HEAVY_CLICK
        1 => WAVE_ALERT,      // DOUBLE_CLICK
        3 => WAVE_HEAVY,      // THUD
        21 => WAVE_KEYBOARD,  // TEXTURE_TICK
        4 => WAVE_SWITCH,     // POP
        0 | 2 => WAVE_TICK,   // CLICK, TICK
        other => other as i16,
    }
}

/// Spreads the scale over the drivers' usable gain range, as the QTI HAL does, so that primitives
/// at a low scale (toggles, sliders) still play above the floor.
pub fn magnitude_for_scale(scale: f32) -> u16 {
    // std::lround: halves away from zero, as f32::round
    let gain = MIN_GAIN + (scale * (MAX_GAIN - MIN_GAIN) as f32).round() as i32;
    (i32::from(LIGHT_MAGNITUDE) + gain.clamp(MIN_GAIN, MAX_GAIN) * 128) as u16
}

/// The FF gain setAmplitude sends for an amplitude in (0, 1].
pub fn magnitude_for_amplitude(amplitude: f32) -> u16 {
    let span = (STRONG_MAGNITUDE - LIGHT_MAGNITUDE) as f32;
    (i64::from(LIGHT_MAGNITUDE) + (amplitude * span).round() as i64) as u16
}

/// The intensity of an EffectStrength (LIGHT, MEDIUM, STRONG), as on Pixel.
pub fn strength_intensity(strength: i8) -> Option<f32> {
    match strength {
        0 => Some(0.5),
        1 => Some(0.7),
        2 => Some(1.0),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn magnitudes() {
        assert_eq!(magnitude_for_scale(0.0), 0x3fff + 30 * 128);
        assert_eq!(magnitude_for_scale(1.0), 0x7fff);
        // 0.5 * 98 = 49 -> gain 79
        assert_eq!(magnitude_for_scale(0.5), 0x3fff + 79 * 128);
        // 0.7 * 98 = 68.6 -> 69 -> gain 99
        assert_eq!(magnitude_for_scale(0.7), 0x3fff + 99 * 128);
        assert_eq!(magnitude_for_amplitude(1.0), 0x7fff);
        assert_eq!(magnitude_for_amplitude(0.5), 0x3fff + 8192);
    }

    #[test]
    fn durations() {
        let d: Vec<i32> = (0..9).map(|v| Primitive::from_aidl(v).unwrap().duration_ms()).collect();
        assert_eq!(d, [0, 32, 64, 192, 192, 448, 128, 32, 26]);
        assert!(Primitive::from_aidl(9).is_none());
        let slow = Primitive::SlowRise.steps();
        assert_eq!(slow.first().unwrap().gain, 0.25);
        assert_eq!(slow.last().unwrap().gain, 1.0);
    }

    #[test]
    fn effect_waves() {
        let waves: Vec<i16> = SUPPORTED_EFFECTS.iter().map(|e| effect_wave(*e)).collect();
        assert_eq!(waves, [3, 8, 3, 5, 9, 0, 7]);
        for w in waves {
            assert!((w as usize) < WAVE_LENGTH_MS.len());
        }
    }
}
