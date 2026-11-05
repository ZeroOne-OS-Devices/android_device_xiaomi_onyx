#
# SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
# SPDX-License-Identifier: Apache-2.0
#

# What onyx takes from LineageOS: its HALs, the overlays of the Lineage SDK and Settings, and the
# apps built on them. device.mk (the onyx core) needs none of it; BoardConfigLineage.mk is the
# board side. Products of a Lineage based tree inherit this after device.mk.

# Health: Lineage charging control on MCA smart_chg endurance_pro. 65553 = enable |
# endurance_pro (BIT4) | soc_limit 1 (BIT16), which stops battery charging at any level while the
# charger keeps powering the device; 16 = endurance_pro off. smart_night stops only at a fixed
# 80%. smart_chg reads back a feature mask, not the written value, so LineageSDKOverlayOnyx sets
# config_chargingControlToggleSetAlways.
PRODUCT_PACKAGES += \
    vendor.lineage.health-service.default

$(call soong_config_set,lineage_health,charging_control_charging_path,/sys/class/xm_power/charger/smart_charge/smart_chg)
$(call soong_config_set,lineage_health,charging_control_charging_enabled,16)
$(call soong_config_set,lineage_health,charging_control_charging_disabled,65553)
$(call soong_config_set_bool,lineage_health,charging_control_supports_bypass,false)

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
