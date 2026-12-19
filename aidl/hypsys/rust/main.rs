// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! xiaomi.system.hypsys.common-service-dummy in Rust: a port of `aidl/hypsys/service.cpp`.
//! Takes the HyperOS telemetry events and drops them, as the C++ dummy did.

use binder::{BinderFeatures, Interface};
use xiaomi_system_hypsys_common::aidl::xiaomi::system::hypsys::common::{
    IHypSysSsi::{BnHypSysSsi, IHypSysSsi},
    IHypSysSsiIntl::{BnHypSysSsiIntl, IHypSysSsiIntl},
};

struct HypSysSsi;

impl Interface for HypSysSsi {}

impl IHypSysSsi for HypSysSsi {
    fn reportSimpleEvent(&self, _: i32, _: &str) -> binder::Result<()> {
        Ok(())
    }

    fn reportEventV2(&self, _: &str, _: &str, _: &str, _: bool) -> binder::Result<()> {
        Ok(())
    }

    fn reportNativeFeatureEvent(&self, _: &str, _: &str, _: &str) -> binder::Result<()> {
        Ok(())
    }

    fn appCaptureLog(&self, _: &str, _: &str, _: &str, _: &str) -> binder::Result<()> {
        Ok(())
    }

    fn reportEventsV2(&self, _: &str, _: &[String], _: &str, _: bool) -> binder::Result<()> {
        Ok(())
    }

    fn reportOneTrackEvent(&self, _: &str, _: &str, _: &str, _: i32) -> binder::Result<i32> {
        Ok(0)
    }

    fn reportOneTrackEvents(&self, _: &str, _: &str, _: &mut Vec<String>, _: i32) -> binder::Result<i32> {
        Ok(0)
    }
}

struct HypSysSsiIntl;

impl Interface for HypSysSsiIntl {}

impl IHypSysSsiIntl for HypSysSsiIntl {
    fn transferMessage(&self, _: &str, _: &str) -> binder::Result<()> {
        Ok(())
    }
}

fn main() {
    logger::init(
        logger::Config::default().with_tag_on_device("xiaomi.system.hypsys.common-service-dummy").with_max_level(log::LevelFilter::Info),
    );
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    binder::ProcessState::set_thread_pool_max_thread_count(0);
    let ssi = BnHypSysSsi::new_binder(HypSysSsi, BinderFeatures::default());
    let ssi_intl = BnHypSysSsiIntl::new_binder(HypSysSsiIntl, BinderFeatures::default());
    let ssi_instance = format!("{}/default", HypSysSsi::get_descriptor());
    let ssi_intl_instance = format!("{}/default", HypSysSsiIntl::get_descriptor());
    if binder::add_service(&ssi_instance, ssi.as_binder()).is_err() {
        std::process::exit(1);
    }
    if binder::add_service(&ssi_intl_instance, ssi_intl.as_binder()).is_err() {
        std::process::exit(1);
    }
    binder::ProcessState::join_thread_pool();
}
