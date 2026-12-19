// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! android.hardware.vibrator-service.onyx in Rust: a port of `aidl/vibrator`, which plays the RAM
//! waveforms of the SiH688x / Awinic haptics drivers through the input force feedback API.

mod effects;

use std::fs;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::atomic::{AtomicU16, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::thread;
use std::time::{Duration, Instant};

use android_hardware_vibrator::aidl::android::hardware::vibrator::{
    Braking::Braking, CompositeEffect::CompositeEffect, CompositePrimitive::CompositePrimitive,
    Effect::Effect, EffectStrength::EffectStrength, IVibrator as vib,
    IVibratorCallback::IVibratorCallback, PrimitivePwle::PrimitivePwle,
};
use binder::{BinderFeatures, ExceptionCode, Interface, Status, Strong};
use effects::{Primitive, WaveStep};
use log::{error, info, LevelFilter};
use vib::{BnVibrator, IVibrator};

const HAPTICS_DEVICES: [&str; 3] = ["si_haptic", "awinic_haptic", "aw8697_haptic"];

// linux/input.h, linux/input-event-codes.h, asm-generic/ioctl.h
const EV_FF: u16 = 0x15;
const FF_PERIODIC: u16 = 0x51;
const FF_CONSTANT: u16 = 0x52;
const FF_CUSTOM: u16 = 0x5d;
const FF_GAIN: u16 = 0x60;
const FF_CNT: usize = 0x80;
const IOC_WRITE: u32 = 1;
const IOC_READ: u32 = 2;

const fn ioc(dir: u32, nr: u32, size: usize) -> u32 {
    (dir << 30) | ((size as u32) << 16) | ((b'E' as u32) << 8) | nr
}

/// struct input_event on LP64: a struct timeval, then type, code and value.
#[repr(C)]
struct InputEvent {
    time: [i64; 2],
    r#type: u16,
    code: u16,
    value: i32,
}

/// struct ff_periodic_effect
#[repr(C)]
#[derive(Clone, Copy)]
struct FfPeriodic {
    waveform: u16,
    period: u16,
    magnitude: i16,
    offset: i16,
    phase: u16,
    envelope: [u16; 4],
    custom_len: u32,
    custom_data: *mut i16,
}

/// struct ff_constant_effect
#[repr(C)]
#[derive(Clone, Copy)]
struct FfConstant {
    level: i16,
    envelope: [u16; 4],
}

/// The union of struct ff_effect; its largest member is ff_periodic_effect.
#[repr(C)]
union FfUnion {
    periodic: FfPeriodic,
    constant: FfConstant,
}

/// struct ff_effect
#[repr(C)]
struct FfEffect {
    r#type: u16,
    id: i16,
    direction: u16,
    trigger: [u16; 2],
    /// replay.length, replay.delay
    replay: [u16; 2],
    u: FfUnion,
}

const _: () = assert!(std::mem::size_of::<InputEvent>() == 24);
const _: () = assert!(std::mem::size_of::<FfPeriodic>() == 32);
const _: () = assert!(std::mem::size_of::<FfEffect>() == 48);
const _: () = assert!(std::mem::offset_of!(FfEffect, u) == 16);
const _: () = assert!(std::mem::offset_of!(FfPeriodic, custom_len) == 20);

const EVIOCSFF: u32 = ioc(IOC_WRITE, 0x80, std::mem::size_of::<FfEffect>());

fn errno() -> i32 {
    std::io::Error::last_os_error().raw_os_error().unwrap_or(libc::EIO)
}

#[derive(Debug)]
enum PlayError {
    Cancelled,
    Io,
}

/// The FF slots; each kind of effect reuses one, and effects are never removed: the drivers queue
/// a stop on removal and a start on play, and when the two run back to back the stop also sees
/// the new effect active and plays it, so the waveform played twice.
struct Slots {
    wave_id: i16,
    constant_id: i16,
    constant_end: Option<Instant>,
}

struct Inner {
    fd: Option<OwnedFd>,
    device: Mutex<Slots>,
    magnitude: AtomicU16,
    cancel_lock: Mutex<()>,
    cancel_cv: Condvar,
    generation: AtomicU64,
}

/// The SiH driver measures the LRA's resonance at probe and trims every RAM waveform to it. Stock
/// (Xiaomi's vibratorfeature HAL) replaces that with the factory value, so do the same. The Awinic
/// driver takes a trim code in f0_save, not a frequency, so Awinic units keep their own.
fn load_factory_f0(event: &str) {
    const CAL_DIR: &str = "/mnt/vendor/persist/haptics/";
    let check = fs::read_to_string(format!("{CAL_DIR}vib_cal_f0_check"));
    let f0 = match check {
        Ok(c) if c.trim() == "1" => fs::read_to_string(format!("{CAL_DIR}vib_cal_f0"))
            .ok()
            .and_then(|v| v.trim().parse::<i32>().ok())
            .filter(|f0| (1600..=1800).contains(f0)),
        _ => None,
    };
    let Some(f0) = f0 else {
        info!("No usable factory f0 calibration");
        return;
    };
    let node = format!("/sys/class/input/{event}/device/device/f0_save");
    if let Err(e) = fs::write(&node, f0.to_string()) {
        error!("Failed to write {node}: {e}");
        return;
    }
    info!("Loaded factory f0 {f0}");
}

fn open_device() -> Option<OwnedFd> {
    let dir = match fs::read_dir("/dev/input") {
        Ok(d) => d,
        Err(e) => {
            error!("Failed to open /dev/input: {e}");
            return None;
        }
    };
    for entry in dir.flatten() {
        let file = entry.file_name();
        let Some(file) = file.to_str() else { continue };
        if !file.starts_with("event") {
            continue;
        }
        let path = format!("/dev/input/{file}\0");
        let raw = loop {
            // SAFETY: path is NUL terminated and outlives the call.
            let r = unsafe { libc::open(path.as_ptr().cast(), libc::O_RDWR | libc::O_CLOEXEC) };
            if r < 0 && errno() == libc::EINTR {
                continue;
            }
            break r;
        };
        if raw < 0 {
            continue;
        }
        // SAFETY: raw is a file descriptor we just opened and own.
        let fd = unsafe { OwnedFd::from_raw_fd(raw) };
        let mut name = [0u8; 32];
        let mut ff_bits = [0u8; FF_CNT / 8];
        // SAFETY: name holds 32 bytes and the request asks for at most 31.
        let got_name =
            unsafe { libc::ioctl(fd.as_raw_fd(), ioc(IOC_READ, 0x06, name.len() - 1) as _, name.as_mut_ptr()) } >= 0;
        let end = name.iter().position(|b| *b == 0).unwrap_or(name.len());
        let name = String::from_utf8_lossy(&name[..end]).into_owned();
        let matched = got_name
            && HAPTICS_DEVICES.contains(&name.as_str())
            // SAFETY: ff_bits is as large as the size encoded in the request.
            && unsafe {
                libc::ioctl(
                    fd.as_raw_fd(),
                    ioc(IOC_READ, 0x20 + u32::from(EV_FF), ff_bits.len()) as _,
                    ff_bits.as_mut_ptr(),
                )
            } >= 0
            && test_bit(FF_CUSTOM.into(), &ff_bits)
            && test_bit(FF_GAIN.into(), &ff_bits);
        if matched {
            info!("Using {name} at /dev/input/{file}");
            if name == "si_haptic" {
                load_factory_f0(file);
            }
            return Some(fd);
        }
    }
    error!("No haptics input device found");
    None
}

fn test_bit(bit: usize, bits: &[u8]) -> bool {
    bits[bit / 8] & (1 << (bit % 8)) != 0
}

impl Inner {
    fn lock_device(&self) -> MutexGuard<'_, Slots> {
        self.device.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn cancel(&self) -> u64 {
        let generation = {
            let _lock = self.cancel_lock.lock().unwrap_or_else(|e| e.into_inner());
            self.generation.fetch_add(1, Ordering::SeqCst) + 1
        };
        self.cancel_cv.notify_all();
        generation
    }

    /// Waits `ms`; false when a newer request cancelled this one first.
    fn wait_for(&self, generation: u64, ms: i32) -> bool {
        let lock = self.cancel_lock.lock().unwrap_or_else(|e| e.into_inner());
        let timeout = Duration::from_millis(ms.max(0) as u64);
        let (_lock, result) = self
            .cancel_cv
            .wait_timeout_while(lock, timeout, |_| self.generation.load(Ordering::SeqCst) == generation)
            .unwrap_or_else(|e| e.into_inner());
        result.timed_out()
    }

    fn write_event(&self, code: u16, value: i32) -> Result<(), PlayError> {
        let Some(fd) = &self.fd else { return Ok(()) };
        let event = InputEvent { time: [0, 0], r#type: EV_FF, code, value };
        loop {
            // SAFETY: event is a readable input_event of the size passed.
            let n = unsafe {
                libc::write(fd.as_raw_fd(), (&event as *const InputEvent).cast(), std::mem::size_of::<InputEvent>())
            };
            if n >= 0 {
                return Ok(());
            }
            if errno() != libc::EINTR {
                error!("Failed to write FF event {code}: {}", std::io::Error::last_os_error());
                return Err(PlayError::Io);
            }
        }
    }

    /// A constant vibration is stopped explicitly, because the driver holds up any upload until
    /// its timer has run out.
    fn stop_constant_locked(&self, slots: &mut Slots) {
        if self.fd.is_none() || slots.constant_id < 0 {
            return;
        }
        match slots.constant_end {
            Some(end) if Instant::now() < end => {}
            _ => return,
        }
        let _ = self.write_event(slots.constant_id as u16, 0);
        slots.constant_end = None;
    }

    fn upload_locked(&self, effect: &mut FfEffect, slot: &mut i16) -> Result<(), PlayError> {
        let Some(fd) = &self.fd else { return Ok(()) };
        effect.id = *slot;
        // SAFETY: effect is a valid ff_effect; custom_data, when set, points to a live buffer of
        // custom_len bytes.
        if unsafe { libc::ioctl(fd.as_raw_fd(), EVIOCSFF as _, effect as *mut FfEffect) } < 0 {
            error!("EVIOCSFF failed for effect type {}: {}", effect.r#type, std::io::Error::last_os_error());
            return Err(PlayError::Io);
        }
        *slot = effect.id;
        Ok(())
    }

    fn play_wave(&self, generation: u64, wave_id: i16, magnitude: u16) -> Result<(), PlayError> {
        let mut slots = self.lock_device();
        if self.generation.load(Ordering::SeqCst) != generation {
            return Err(PlayError::Cancelled);
        }
        if self.fd.is_none() {
            return Ok(());
        }
        self.stop_constant_locked(&mut slots);

        // The driver returns the play length in data[1] (s) and data[2] (ms).
        let mut data: [i16; 3] = [wave_id, 0, 0];
        let mut effect = FfEffect {
            r#type: FF_PERIODIC,
            id: 0,
            direction: 0,
            trigger: [0; 2],
            replay: [0; 2],
            u: FfUnion {
                periodic: FfPeriodic {
                    waveform: FF_CUSTOM,
                    period: 0,
                    magnitude: magnitude as i16,
                    offset: 0,
                    phase: 0,
                    envelope: [0; 4],
                    custom_len: std::mem::size_of_val(&data) as u32,
                    custom_data: data.as_mut_ptr(),
                },
            },
        };
        let mut slot = slots.wave_id;
        self.upload_locked(&mut effect, &mut slot)?;
        slots.wave_id = slot;
        self.write_event(slots.wave_id as u16, 1)
    }

    fn play_constant(&self, generation: u64, timeout_ms: i32) -> Result<(), PlayError> {
        let mut slots = self.lock_device();
        if self.generation.load(Ordering::SeqCst) != generation {
            return Err(PlayError::Cancelled);
        }
        if self.fd.is_none() {
            return Ok(());
        }
        self.stop_constant_locked(&mut slots);

        // The drivers ignore the constant level and play at the last FF gain, which an effect or
        // primitive may have changed, so set it again.
        let magnitude = self.magnitude.load(Ordering::SeqCst);
        self.write_event(FF_GAIN, i32::from(magnitude))?;

        let mut effect = FfEffect {
            r#type: FF_CONSTANT,
            id: 0,
            direction: 0,
            trigger: [0; 2],
            replay: [timeout_ms as u16, 0],
            u: FfUnion { constant: FfConstant { level: magnitude as i16, envelope: [0; 4] } },
        };
        let mut slot = slots.constant_id;
        self.upload_locked(&mut effect, &mut slot)?;
        slots.constant_id = slot;
        slots.constant_end = Some(Instant::now() + Duration::from_millis(timeout_ms as u64));
        self.write_event(slots.constant_id as u16, 1)
    }

    fn complete(callback: &Strong<dyn IVibratorCallback>) {
        if callback.onComplete().is_err() {
            error!("Failed to call onComplete");
        }
    }

    fn complete_after(self: &Arc<Self>, generation: u64, ms: i32, callback: &Strong<dyn IVibratorCallback>) {
        let me = self.clone();
        let callback = callback.clone();
        thread::spawn(move || {
            me.wait_for(generation, ms);
            Self::complete(&callback);
        });
    }

    fn compose_thread(&self, generation: u64, composite: Vec<(i32, Primitive, f32)>, callback: Strong<dyn IVibratorCallback>) {
        'outer: for (delay_ms, primitive, scale) in composite {
            if delay_ms > 0 && !self.wait_for(generation, delay_ms) {
                break;
            }
            let primitive_scale =
                if primitive == Primitive::Click && scale >= effects::FULL_GAIN_CLICK_SCALE { 1.0 } else { scale };
            for WaveStep { wave_id, gain, duration_ms } in primitive.steps() {
                let scale = primitive_scale * gain;
                if scale > 0.0
                    && matches!(
                        self.play_wave(generation, wave_id, effects::magnitude_for_scale(scale)),
                        Err(PlayError::Cancelled)
                    )
                {
                    break 'outer;
                }
                if !self.wait_for(generation, duration_ms + effects::START_LATENCY_MS) {
                    break 'outer;
                }
            }
        }
        Self::complete(&callback);
    }
}

struct Vibrator(Arc<Inner>);

fn exception(code: ExceptionCode) -> Status {
    Status::new_exception(code, None)
}

impl Interface for Vibrator {}

impl IVibrator for Vibrator {
    fn getCapabilities(&self) -> binder::Result<i32> {
        Ok(vib::CAP_ON_CALLBACK | vib::CAP_PERFORM_CALLBACK | vib::CAP_AMPLITUDE_CONTROL | vib::CAP_COMPOSE_EFFECTS)
    }

    fn off(&self) -> binder::Result<()> {
        self.0.cancel();
        let mut slots = self.0.lock_device();
        self.0.stop_constant_locked(&mut slots);
        Ok(())
    }

    fn on(&self, timeout_ms: i32, callback: &Strong<dyn IVibratorCallback>) -> binder::Result<()> {
        if timeout_ms <= 0 {
            return Err(exception(ExceptionCode::ILLEGAL_ARGUMENT));
        }
        let generation = self.0.cancel();
        if self.0.play_constant(generation, timeout_ms).is_err() {
            return Err(exception(ExceptionCode::SERVICE_SPECIFIC));
        }
        self.0.complete_after(generation, timeout_ms, callback);
        Ok(())
    }

    fn perform(
        &self,
        effect: Effect,
        strength: EffectStrength,
        callback: &Strong<dyn IVibratorCallback>,
    ) -> binder::Result<i32> {
        if !effects::SUPPORTED_EFFECTS.contains(&effect.0) {
            return Err(exception(ExceptionCode::UNSUPPORTED_OPERATION));
        }
        let Some(intensity) = effects::strength_intensity(strength.0) else {
            return Err(exception(ExceptionCode::UNSUPPORTED_OPERATION));
        };
        let wave = effects::effect_wave(effect.0);
        let step_ms = effects::WAVE_LENGTH_MS[wave as usize] + effects::START_LATENCY_MS;
        let mag = effects::magnitude_for_scale(intensity);
        let generation = self.0.cancel();
        if self.0.play_wave(generation, wave, mag).is_err() {
            return Err(exception(ExceptionCode::SERVICE_SPECIFIC));
        }

        if effect.0 == effects::EFFECT_DOUBLE_CLICK {
            let total_ms = step_ms * 2 + effects::DOUBLE_CLICK_GAP_MS;
            let me = self.0.clone();
            let callback = callback.clone();
            thread::spawn(move || {
                if me.wait_for(generation, step_ms + effects::DOUBLE_CLICK_GAP_MS)
                    && me.play_wave(generation, wave, mag).is_ok()
                {
                    me.wait_for(generation, step_ms);
                }
                Inner::complete(&callback);
            });
            return Ok(total_ms);
        }

        self.0.complete_after(generation, step_ms, callback);
        Ok(step_ms)
    }

    fn getSupportedEffects(&self) -> binder::Result<Vec<Effect>> {
        Ok(effects::SUPPORTED_EFFECTS.iter().map(|e| Effect(*e)).collect())
    }

    fn setAmplitude(&self, amplitude: f32) -> binder::Result<()> {
        // NaN fails this check too, as in the C++ HAL
        if !(amplitude > 0.0 && amplitude <= 1.0) {
            return Err(exception(ExceptionCode::ILLEGAL_ARGUMENT));
        }
        let magnitude = effects::magnitude_for_amplitude(amplitude);
        self.0.magnitude.store(magnitude, Ordering::SeqCst);
        let _slots = self.0.lock_device();
        if self.0.fd.is_some() && self.0.write_event(FF_GAIN, i32::from(magnitude)).is_err() {
            return Err(exception(ExceptionCode::SERVICE_SPECIFIC));
        }
        Ok(())
    }

    fn setExternalControl(&self, _enabled: bool) -> binder::Result<()> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getCompositionDelayMax(&self) -> binder::Result<i32> {
        Ok(effects::COMPOSE_DELAY_MAX_MS)
    }

    fn getCompositionSizeMax(&self) -> binder::Result<i32> {
        Ok(effects::COMPOSE_SIZE_MAX)
    }

    fn getSupportedPrimitives(&self) -> binder::Result<Vec<CompositePrimitive>> {
        Ok((0..=8).map(CompositePrimitive).collect())
    }

    fn getPrimitiveDuration(&self, primitive: CompositePrimitive) -> binder::Result<i32> {
        match Primitive::from_aidl(primitive.0) {
            Some(p) => Ok(p.duration_ms()),
            None => Err(exception(ExceptionCode::UNSUPPORTED_OPERATION)),
        }
    }

    fn compose(&self, composite: &[CompositeEffect], callback: &Strong<dyn IVibratorCallback>) -> binder::Result<()> {
        if composite.len() > effects::COMPOSE_SIZE_MAX as usize {
            return Err(exception(ExceptionCode::ILLEGAL_ARGUMENT));
        }
        let mut steps = Vec::with_capacity(composite.len());
        for e in composite {
            if e.delayMs < 0 || e.delayMs > effects::COMPOSE_DELAY_MAX_MS {
                return Err(exception(ExceptionCode::ILLEGAL_ARGUMENT));
            }
            if e.scale < 0.0 || e.scale > 1.0 {
                return Err(exception(ExceptionCode::ILLEGAL_ARGUMENT));
            }
            let Some(primitive) = Primitive::from_aidl(e.primitive.0) else {
                return Err(exception(ExceptionCode::UNSUPPORTED_OPERATION));
            };
            steps.push((e.delayMs, primitive, e.scale));
        }
        let generation = self.0.cancel();
        let me = self.0.clone();
        let callback = callback.clone();
        thread::spawn(move || me.compose_thread(generation, steps, callback));
        Ok(())
    }

    fn getSupportedAlwaysOnEffects(&self) -> binder::Result<Vec<Effect>> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn alwaysOnEnable(&self, _id: i32, _effect: Effect, _strength: EffectStrength) -> binder::Result<()> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn alwaysOnDisable(&self, _id: i32) -> binder::Result<()> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getResonantFrequency(&self) -> binder::Result<f32> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getQFactor(&self) -> binder::Result<f32> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getFrequencyResolution(&self) -> binder::Result<f32> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getFrequencyMinimum(&self) -> binder::Result<f32> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getBandwidthAmplitudeMap(&self) -> binder::Result<Vec<f32>> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getPwlePrimitiveDurationMax(&self) -> binder::Result<i32> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getPwleCompositionSizeMax(&self) -> binder::Result<i32> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn getSupportedBraking(&self) -> binder::Result<Vec<Braking>> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }

    fn composePwle(&self, _composite: &[PrimitivePwle], _callback: &Strong<dyn IVibratorCallback>) -> binder::Result<()> {
        Err(exception(ExceptionCode::UNSUPPORTED_OPERATION))
    }
}

fn main() {
    logger::init(
        logger::Config::default()
            .with_tag_on_device("android.hardware.vibrator-service.onyx")
            .with_max_level(LevelFilter::Info),
    );
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    binder::ProcessState::set_thread_pool_max_thread_count(0);
    let inner = Inner {
        fd: open_device(),
        device: Mutex::new(Slots { wave_id: -1, constant_id: -1, constant_end: None }),
        magnitude: AtomicU16::new(effects::STRONG_MAGNITUDE),
        cancel_lock: Mutex::new(()),
        cancel_cv: Condvar::new(),
        generation: AtomicU64::new(0),
    };
    let vibrator = BnVibrator::new_binder(Vibrator(Arc::new(inner)), BinderFeatures::default());
    let instance = format!("{}/default", Vibrator::get_descriptor());
    if let Err(e) = binder::add_service(&instance, vibrator.as_binder()) {
        error!("Failed to register Vibrator HAL: {e:?}");
        std::process::exit(1);
    }
    binder::ProcessState::join_thread_pool();
}
