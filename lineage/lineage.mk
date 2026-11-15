#
# SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
# SPDX-License-Identifier: Apache-2.0
#

# What onyx takes from LineageOS: its HALs, the overlays of the Lineage SDK and Settings, and the
# apps built on them. device.mk (the onyx core) needs none of it; BoardConfigLineage.mk is the
# board side. Products of a Lineage based tree inherit this after device.mk.

# IR
PRODUCT_PACKAGES += \
    android.hardware.ir-service.lineage

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.consumerir.xml:$(TARGET_COPY_OUT_ODM)/etc/permissions/android.hardware.consumerir.xml

# Overlays
PRODUCT_PACKAGES += \
    LineageSDKOverlayOnyx \
    LineageSDKOverlayOnyxCN \
    LineageSettingsOverlayOnyx

# Parts (built on the Lineage Settings resources)
PRODUCT_PACKAGES += \
    XiaomiParts

# Power: libperfmgr
PRODUCT_PACKAGES += \
    android.hardware.power-service.lineage-libperfmgr

PRODUCT_COPY_FILES += \
    device/xiaomi/onyx/configs/power/powerhint.json:$(TARGET_COPY_OUT_VENDOR)/etc/powerhint.json

PRODUCT_SOONG_NAMESPACES += \
    hardware/google/interfaces \
    hardware/google/pixel/pixelstats \
    hardware/google/pixel/power-libperfmgr \
    hardware/lineage/interfaces/power-libperfmgr

# Touch: glove mode and high touch polling rate over touchfeature
PRODUCT_PACKAGES += \
    vendor.lineage.touch-service.onyx
