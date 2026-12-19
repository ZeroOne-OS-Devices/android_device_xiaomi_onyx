// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! vendor.lineage.touch-service.onyx in Rust: a port of `lineage/touch/service.cpp`.
//!
//! Glove mode and the high touch polling rate both go through Xiaomi's touchfeature HAL, the same
//! way ZeroEngine drives the touch game mode (xiaomi_touch.h mode ids).

use std::sync::{Arc, Mutex, MutexGuard, Weak};
use std::thread;

use binder::{BinderFeatures, DeathRecipient, IBinder, Interface, Strong};
use log::{error, warn, LevelFilter};
use vendor_lineage_touch::aidl::vendor::lineage::touch::{
    IGloveMode::{BnGloveMode, IGloveMode},
    IHighTouchPollingRate::{BnHighTouchPollingRate, IHighTouchPollingRate},
};
use vendor_xiaomi_hw_touchfeature::aidl::vendor::xiaomi::hw::touchfeature::ITouchFeature::{
    BpTouchFeature, ITouchFeature,
};

const TOUCH_ID: i32 = 0;
const MODE_GAME: i32 = 0; // Touch_Game_Mode
const MODE_GLOVE_STATUS: i32 = 101; // TOUCH_CLOUD_MODE_GLOVE_STATUS
const MODE_SUPER_REPORT: i32 = 202;
const MODE_THP_REPORT_RATE: i32 = 1011; // THP_REPORT_RATE
const RATE_DEFAULT: i32 = 120;
const RATE_HIGH: i32 = 240;

#[derive(Default)]
struct State {
    hal: Option<Strong<dyn ITouchFeature>>,
    death: Option<DeathRecipient>,
    glove: bool,
    high_rate: bool,
}

struct TouchFeature {
    state: Mutex<State>,
    me: Weak<TouchFeature>,
}

impl TouchFeature {
    fn new() -> Arc<Self> {
        Arc::new_cyclic(|me| Self { state: Mutex::new(State::default()), me: me.clone() })
    }

    fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn set_glove(&self, enabled: bool) {
        let mut s = self.lock();
        s.glove = enabled;
        self.apply_glove_locked(&mut s);
    }

    /// The THP picks its report rate from the touch mode (rate_normal in the normal one), so a
    /// report rate command alone has no effect outside the game mode. The high rate turns the
    /// game mode on, like a game in ZeroEngine does.
    fn set_high_rate(&self, enabled: bool) {
        let mut s = self.lock();
        s.high_rate = enabled;
        self.apply_high_rate_locked(&mut s);
    }

    fn glove(&self) -> bool {
        self.lock().glove
    }

    fn high_rate(&self) -> bool {
        self.lock().high_rate
    }

    fn hal_locked(&self, s: &mut State) -> Option<Strong<dyn ITouchFeature>> {
        if let Some(hal) = &s.hal {
            return Some(hal.clone());
        }
        let instance = format!("{}/default", BpTouchFeature::get_descriptor());
        let hal = match binder::wait_for_interface::<dyn ITouchFeature>(&instance) {
            Ok(hal) => hal,
            Err(e) => {
                error!("Cannot get {instance}: {e:?}");
                return None;
            }
        };
        // touchfeature forgets the modes when it restarts, so send them again.
        let me = self.me.clone();
        let mut death = DeathRecipient::new(move || {
            warn!("touchfeature died");
            let me = me.clone();
            thread::spawn(move || {
                let Some(me) = me.upgrade() else { return };
                let mut s = me.lock();
                s.hal = None;
                s.death = None;
                if s.glove {
                    me.apply_glove_locked(&mut s);
                }
                if s.high_rate {
                    me.apply_high_rate_locked(&mut s);
                }
            });
        });
        if let Err(e) = hal.as_binder().link_to_death(&mut death) {
            error!("Cannot link to the death of {instance}: {e:?}");
        }
        s.death = Some(death);
        s.hal = Some(hal.clone());
        Some(hal)
    }

    fn set_mode_locked(&self, s: &mut State, mode: i32, value: i32) {
        let Some(hal) = self.hal_locked(s) else { return };
        if let Err(e) = hal.setModeValue(TOUCH_ID, mode, value) {
            error!("setModeValue({mode}, {value}) failed: {e:?}");
        }
    }

    fn apply_glove_locked(&self, s: &mut State) {
        let value = i32::from(s.glove);
        self.set_mode_locked(s, MODE_GLOVE_STATUS, value);
    }

    fn apply_high_rate_locked(&self, s: &mut State) {
        let on = s.high_rate;
        self.set_mode_locked(s, MODE_GAME, i32::from(on));
        self.set_mode_locked(s, MODE_THP_REPORT_RATE, if on { RATE_HIGH } else { RATE_DEFAULT });
        self.set_mode_locked(s, MODE_SUPER_REPORT, i32::from(on));
    }
}

struct GloveMode(Arc<TouchFeature>);

impl Interface for GloveMode {}

impl IGloveMode for GloveMode {
    fn getEnabled(&self) -> binder::Result<bool> {
        Ok(self.0.glove())
    }

    fn setEnabled(&self, enabled: bool) -> binder::Result<()> {
        self.0.set_glove(enabled);
        Ok(())
    }
}

struct HighTouchPollingRate(Arc<TouchFeature>);

impl Interface for HighTouchPollingRate {}

impl IHighTouchPollingRate for HighTouchPollingRate {
    fn getEnabled(&self) -> binder::Result<bool> {
        Ok(self.0.high_rate())
    }

    fn setEnabled(&self, enabled: bool) -> binder::Result<()> {
        self.0.set_high_rate(enabled);
        Ok(())
    }
}

fn main() {
    logger::init(
        logger::Config::default()
            .with_tag_on_device("vendor.lineage.touch-service.onyx")
            .with_max_level(LevelFilter::Info),
    );
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    // One binder pool thread in addition to the main thread so the death notice of
    // ITouchFeature/default can always be delivered.
    binder::ProcessState::set_thread_pool_max_thread_count(1);
    binder::ProcessState::start_thread_pool();

    let touch = TouchFeature::new();

    let glove = BnGloveMode::new_binder(GloveMode(touch.clone()), BinderFeatures::default());
    let glove_instance = format!("{}/default", GloveMode::get_descriptor());
    binder::add_service(&glove_instance, glove.as_binder())
        .unwrap_or_else(|e| panic!("Failed to add service {glove_instance}: {e:?}"));

    let htpr = BnHighTouchPollingRate::new_binder(HighTouchPollingRate(touch), BinderFeatures::default());
    let htpr_instance = format!("{}/default", HighTouchPollingRate::get_descriptor());
    binder::add_service(&htpr_instance, htpr.as_binder())
        .unwrap_or_else(|e| panic!("Failed to add service {htpr_instance}: {e:?}"));

    binder::ProcessState::join_thread_pool();
}
