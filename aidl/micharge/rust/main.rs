// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! vendor.xiaomi.hardware.micharge-service-dummy in Rust: a port of `aidl/micharge/service.cpp`.
//! MiuiBatteryService and friends look up IMiCharge; every getter answers empty or false and
//! every setter 0, as the C++ dummy did.

use binder::{BinderFeatures, Interface};
use vendor_xiaomi_hardware_micharge::aidl::vendor::xiaomi::hardware::micharge::IMiCharge::{
    BnMiCharge, IMiCharge,
};

struct MiCharge;

impl Interface for MiCharge {}

impl IMiCharge for MiCharge {
    fn getBatteryAuthentic(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryCapacity(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryChargeFull(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryChargeType(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryCycleCount(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryIbat(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryResistance(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatterySoh(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryTbat(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryThermaLevel(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBatteryVbat(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getBtTransferStartState(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getCarChargingType(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getChargingPowerMax(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getCoolModeState(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getFastChargeModeStatus(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getInputSuspendState(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getMiChargePath(&self, _: &str) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getNightChargingState(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getPSValue(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getPdApdoMax(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getPdAuthentication(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getQuickChargeType(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getSBState(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getSocDecimal(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getSocDecimalRate(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getTxAdapt(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getUsbCurrent(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getUsbVoltage(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getWirelessChargingStatus(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getWirelessFwStatus(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn getWirelessReverseStatus(&self) -> binder::Result<String> {
        Ok(String::new())
    }

    fn isBatteryLifeFunctionSupported(&self) -> binder::Result<bool> {
        Ok(false)
    }

    fn isDPConnected(&self) -> binder::Result<bool> {
        Ok(false)
    }

    fn isFunctionSupported(&self, _: &str) -> binder::Result<bool> {
        Ok(false)
    }

    fn isUSB32(&self) -> binder::Result<bool> {
        Ok(false)
    }

    fn isWirelessChargingSupported(&self) -> binder::Result<bool> {
        Ok(false)
    }

    fn isWiressFwUpdateSupported(&self) -> binder::Result<bool> {
        Ok(false)
    }

    fn setBtState(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setBtTransferStartState(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setCoolModeState(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setInputSuspendState(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setMiChargePath(&self, _: &str, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setNightChargingState(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setRxCr(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setSBState(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setSmCountReset(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setUpdateWirelessFw(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn setWirelessChargingEnabled(&self, _: bool) -> binder::Result<i32> {
        Ok(0)
    }

    fn setWlsTxSpeed(&self, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn getTypeCCommonInfo(&self, _: &str) -> binder::Result<String> {
        Ok(String::new())
    }

    fn setTypeCCommonInfo(&self, _: &str, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn getChargeCommonInfo(&self, _: &str) -> binder::Result<String> {
        Ok(String::new())
    }

    fn setChargeCommonInfo(&self, _: &str, _: &str) -> binder::Result<i32> {
        Ok(0)
    }

    fn getBatteryCommonInfo(&self, _: &str) -> binder::Result<String> {
        Ok(String::new())
    }

    fn setBatteryCommonInfo(&self, _: &str, _: &str) -> binder::Result<i32> {
        Ok(0)
    }
}

fn main() {
    logger::init(
        logger::Config::default().with_tag_on_device("vendor.xiaomi.hardware.micharge-service-dummy").with_max_level(log::LevelFilter::Info),
    );
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    binder::ProcessState::set_thread_pool_max_thread_count(0);
    let service = BnMiCharge::new_binder(MiCharge, BinderFeatures::default());
    let instance = format!("{}/default", MiCharge::get_descriptor());
    if binder::add_service(&instance, service.as_binder()).is_err() {
        std::process::exit(1);
    }
    binder::ProcessState::join_thread_pool();
}
