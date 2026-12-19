// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! android.hardware.light-service.onyx in Rust: a port of `aidl/light`, the AW21024 notification
//! LED of the CN units. Units without it (Global) register the HAL with no lights, as before.

use std::ffi::CStr;
use std::fs;
use std::io::Write;
use std::sync::Mutex;
use std::thread;
use std::time::Duration;

use android_hardware_light::aidl::android::hardware::light::{
    FlashMode::FlashMode, HwLight::HwLight, HwLightState::HwLightState, ILights::BnLights,
    ILights::ILights, LightType::LightType,
};
use binder::{BinderFeatures, ExceptionCode, Interface, Status, StatusCode};
use log::{error, info, LevelFilter};

const BASE_PATH: &str = "/sys/class/leds/aw21024_led/";
const MAX_PERIOD_MS: u32 = 8300;
const BREATH_PHASE_MS: u32 = 510;

#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
enum EffectType {
    #[default]
    Fixed,
    Timed,
    Hardware,
}

#[derive(Clone, Copy, Default, Debug)]
struct State {
    red: u8,
    green: u8,
    blue: u8,
    effect: EffectType,
    on_ms: u32,
    off_ms: u32,
}

impl State {
    /// From the AIDL state: AARRGGBB, with the RGB scaled by a partial alpha.
    fn from_aidl(value: &HwLightState) -> Self {
        let color = value.color as u32;
        let alpha = (color >> 24) & 0xFF;
        let mut red = (color >> 16) & 0xFF;
        let mut green = (color >> 8) & 0xFF;
        let mut blue = color & 0xFF;
        if alpha > 0 && alpha < 0xFF {
            red = red * alpha / 0xFF;
            green = green * alpha / 0xFF;
            blue = blue * alpha / 0xFF;
        }
        let (effect, on_ms, off_ms) = match value.flashMode {
            FlashMode::NONE => (EffectType::Fixed, 0, 0),
            FlashMode::TIMED => (EffectType::Timed, value.flashOnMs as u32, value.flashOffMs as u32),
            FlashMode::HARDWARE => (EffectType::Hardware, 0, 0),
            other => {
                error!("Unknown flash mode: {}", other.0);
                (EffectType::Fixed, 0, 0)
            }
        };
        Self { red: red as u8, green: green as u8, blue: blue as u8, effect, on_ms, off_ms }
    }

    fn is_lit(&self) -> bool {
        self.red != 0 || self.green != 0 || self.blue != 0
    }
}

fn write_to_file(file: &str, content: impl std::fmt::Display) -> bool {
    fs::write(file, content.to_string()).is_ok()
}

fn has_notification_devices() -> bool {
    let path = format!("{BASE_PATH}color\0");
    // SAFETY: path is NUL terminated and outlives the call.
    unsafe { libc::access(path.as_ptr().cast(), libc::W_OK) == 0 }
}

fn set_breath(color: &str, rise_ms: u32, on_ms: u32, fall_ms: u32, off_ms: u32) -> bool {
    let period = format!(
        "{} {} {} {}",
        rise_ms.min(MAX_PERIOD_MS),
        on_ms.min(MAX_PERIOD_MS),
        fall_ms.min(MAX_PERIOD_MS),
        off_ms.min(MAX_PERIOD_MS)
    );
    let mut ok = write_to_file(&format!("{BASE_PATH}run"), 2);
    ok &= write_to_file(&format!("{BASE_PATH}color"), color);
    ok &= write_to_file(&format!("{BASE_PATH}period"), period);
    ok &= write_to_file(&format!("{BASE_PATH}repeat"), 0);
    ok
}

fn set_notification_state(state: &State) {
    let rgb = (u32::from(state.red) << 16) | (u32::from(state.green) << 8) | u32::from(state.blue);
    let color = format!("{rgb:08X}");
    if !state.is_lit() {
        write_to_file(&format!("{BASE_PATH}run"), 0);
        write_to_file(&format!("{BASE_PATH}hwen"), 0);
        return;
    }
    write_to_file(&format!("{BASE_PATH}hwen"), 1);
    let blink = state.effect == EffectType::Hardware
        || (state.effect == EffectType::Timed && state.on_ms > 0 && state.off_ms > 0);
    if blink {
        set_breath(&color, BREATH_PHASE_MS, BREATH_PHASE_MS, BREATH_PHASE_MS, BREATH_PHASE_MS);
    } else {
        for segment in 0..8 {
            write_to_file(&format!("{BASE_PATH}rgbcolor"), format!("{segment} {color}"));
        }
    }
}

#[derive(Default)]
struct Last {
    battery: State,
    notifications: State,
    attention: State,
    microphone: State,
    camera: State,
}

struct Lights {
    lights: Vec<HwLight>,
    notification_devices: bool,
    last: Mutex<Last>,
}

fn hw_light(t: LightType) -> HwLight {
    HwLight { id: i32::from(t.0), ordinal: 0, r#type: t }
}

impl Lights {
    fn new() -> Self {
        let notification_devices = has_notification_devices();
        let lights = if notification_devices {
            [LightType::BATTERY, LightType::NOTIFICATIONS, LightType::ATTENTION, LightType::MICROPHONE, LightType::CAMERA]
                .into_iter()
                .map(hw_light)
                .collect()
        } else {
            Vec::new()
        };
        Self { lights, notification_devices, last: Mutex::new(Last::default()) }
    }

    /// Shows the most important lit state: camera, microphone, notifications, attention, battery.
    fn update_notification_color(last: &Last) {
        let state = [&last.camera, &last.microphone, &last.notifications, &last.attention, &last.battery]
            .into_iter()
            .find(|s| s.is_lit())
            .copied()
            .unwrap_or_default();
        set_notification_state(&state);
    }
}

fn unsupported() -> Status {
    Status::new_exception(ExceptionCode::UNSUPPORTED_OPERATION, None)
}

impl Interface for Lights {
    fn dump(&self, writer: &mut dyn Write, _args: &[&CStr]) -> Result<(), StatusCode> {
        let mut text = String::from("Lights AIDL:\n\nLights:\n");
        for light in &self.lights {
            text.push_str(&format!("- {}: LightType::{:?}\n", light.id, light.r#type));
        }
        text.push_str(&format!(
            "\nDevices:\nAW21024 path: {BASE_PATH}, available: {}\n\n",
            i32::from(has_notification_devices())
        ));
        writer.write_all(text.as_bytes()).map_err(|_| StatusCode::UNKNOWN_ERROR)
    }
}

impl ILights for Lights {
    fn setLightState(&self, id: i32, hw_light_state: &HwLightState) -> binder::Result<()> {
        let state = State::from_aidl(hw_light_state);
        let mut last = self.last.lock().unwrap_or_else(|e| e.into_inner());
        let Ok(id) = i8::try_from(id) else { return Err(unsupported()) };
        match LightType(id) {
            LightType::BATTERY if self.notification_devices => last.battery = state,
            LightType::NOTIFICATIONS if self.notification_devices => last.notifications = state,
            LightType::ATTENTION if self.notification_devices => last.attention = state,
            LightType::MICROPHONE => last.microphone = state,
            LightType::CAMERA => last.camera = state,
            _ => return Err(unsupported()),
        }
        Self::update_notification_color(&last);
        Ok(())
    }

    fn getLights(&self) -> binder::Result<Vec<HwLight>> {
        Ok(self.lights.clone())
    }
}

fn main() {
    logger::init(
        logger::Config::default()
            .with_tag_on_device("android.hardware.light-service.onyx")
            .with_max_level(LevelFilter::Info),
    );
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    if rustutils::android::system_properties::read("ro.boot.hwc").ok().flatten().as_deref() != Some("CN") {
        info!("Non-CN variant; registering empty Lights HAL");
    }
    for _ in 0..10 {
        if has_notification_devices() {
            break;
        }
        thread::sleep(Duration::from_millis(500));
    }
    if !has_notification_devices() {
        info!("AW21024 unavailable; registering empty Lights HAL");
    }

    binder::ProcessState::set_thread_pool_max_thread_count(0);
    let lights = BnLights::new_binder(Lights::new(), BinderFeatures::default());
    let instance = format!("{}/default", Lights::get_descriptor());
    if let Err(e) = binder::add_service(&instance, lights.as_binder()) {
        error!("Failed to register Lights HAL: {e:?}");
        std::process::exit(1);
    }
    binder::ProcessState::join_thread_pool();
}
