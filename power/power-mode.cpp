/*
 * SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
 * SPDX-License-Identifier: Apache-2.0
 */

#include <aidl/android/hardware/power/BnPower.h>
#include <android-base/properties.h>

using ::aidl::android::hardware::power::Mode;

namespace aidl {
namespace android {
namespace hardware {
namespace power {
namespace impl {

// onyx-thermalbreak lifts mi_thermald's limits while this is 1. libperfmgr set it from
// powerhint.json for LAUNCH; here the LAUNCH mode sets it and the HAL then sends perfd its
// launch boost as usual.
static constexpr char kLaunchProp[] = "vendor.powerhal.onyx.interaction";

bool isDeviceSpecificModeSupported(Mode /* type */, bool* /* _aidl_return */) {
    return false;
}

bool setDeviceSpecificMode(Mode type, bool enabled) {
    if (type == Mode::LAUNCH) {
        ::android::base::SetProperty(kLaunchProp, enabled ? "1" : "0");
    }
    // Not handled: the HAL goes on with its own handling of every mode
    return false;
}

}  // namespace impl
}  // namespace power
}  // namespace hardware
}  // namespace android
}  // namespace aidl
