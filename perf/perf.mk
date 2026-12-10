#
# SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
# SPDX-License-Identifier: Apache-2.0
#

# Qualcomm's perf HAL (perfd) with stock's configs, and BoostFramework, the framework side that
# sends perfd the hints the power HAL cannot (subsequent launch, pre-fling, drag, animations,
# rotation, FPS updates, package names). perfd, its configs and BoostFramework are stock
# OS4.0.2.0 (vendor/xiaomi/onyx-perf), with our tuning in perfboostsconfig.xml.
# DerpFest's frameworks/base sends BoostFramework's hints when config_supportsBoostFramework is
# true (FrameworkOverlayOnyx).

$(call inherit-product, vendor/xiaomi/onyx-perf/onyx-perf-vendor.mk)

# BoostFramework finds Performance and UxPerformance with Class.forName, so they are boot jars
PRODUCT_BOOT_JARS += \
    QPerformance \
    UxPerformance

# HIDL interfaces the perf clients and perfd's feature libraries link against, built from source
PRODUCT_PACKAGES += \
    vendor.display.config@1.0.vendor \
    vendor.qti.hardware.perf@2.0 \
    vendor.qti.hardware.perf@2.1 \
    vendor.qti.hardware.perf@2.2 \
    vendor.qti.hardware.perf@2.3 \
    vendor.qti.hardware.servicetracker@1.0.vendor \
    vendor.qti.hardware.servicetracker@1.1.vendor

# OS4's perfservice links the HIDL thermal interfaces; @1.0 is already in the system image
PRODUCT_PACKAGES += \
    android.hardware.thermal@2.0

# The workload classifier's model library (vendor/xiaomi/onyx-perf) runs TensorFlow Lite in the app
PRODUCT_PACKAGES += \
    libtextclassifier_hash \
    libtflite

# perfservice: the binder service apps reach perfd through (vendor.perfservice)
PRODUCT_COPY_FILES += \
    device/xiaomi/onyx/perf/perfservice.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/perfservice.rc

# Seccomp policy of perfservice: stock's, plus the syscalls Android 17 needs
PRODUCT_COPY_FILES += \
    device/xiaomi/onyx/perf/seccomp/perfservice.policy:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/seccomp_policy/perfservice.policy

# As stock vendor/build.prop. Stock's product/etc/build.prop turns the scroll optimizer
# (ro.vendor.perf.scroll_opt, QXPerformance) off, so it is left unset (false) here too.
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.perf-hal.ver=3.0
