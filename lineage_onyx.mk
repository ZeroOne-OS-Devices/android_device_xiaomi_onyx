#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

# Exclude Accord music player
TARGET_INCLUDE_ACCORD := false

# ZeroOne device configuration (read by vendor/lineage/config/zeroone.mk)
ZEROONE_MAINTAINER := fakhrads
IS_DEVICE_SUPPORT_BLUETOOTH_HD_CALLS := true
IS_DEVICE_SUPPORT_BOOST_FRAMEWORK := true
IS_DEVICE_SUPPORT_DUAL_ALS := true
TARGET_DUAL_ALS_SENSOR_TYPE := 33171055
TARGET_DUAL_ALS_HBM_MIN_LUX := 4475
TARGET_DUAL_ALS_TOUCH_COVER_RECT := 0,0,1440,750
IS_DEVICE_SUPPORT_SMOOTH_DARKENING := true
IS_DEVICE_SUPPORT_ZEROFRAME := true
TARGET_BLOCK_PLAY_GCAM := true
TARGET_BT_A2DP_KEEP_CODEC_ON_CONTEXT_SWITCH := true

# Reverse charging (22.5W wired via MCA)
IS_DEVICE_SUPPORT_REVERSE_CHARGING := true
TARGET_REVERSE_CHARGING_TYPE := wired
TARGET_REVERSE_CHARGING_NODE := /sys/class/xm_power/charger/charger_common/start_quick_revchg

# Inherit some common Lineage stuff.
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# Inherit from onyx device
$(call inherit-product, device/xiaomi/onyx/device.mk)
$(call inherit-product, device/xiaomi/onyx/lineage/lineage.mk)

# Exclude FossifyGallery and stock gallery apps
PRODUCT_PACKAGES += \
    OnyxRemovePackages

# Boot animation
TARGET_SCREEN_HEIGHT := 2772
TARGET_SCREEN_WIDTH := 1280

# Evolution X
TARGET_HAS_UDFPS := true

PRODUCT_NAME := lineage_onyx
PRODUCT_DEVICE := onyx
PRODUCT_MANUFACTURER := Xiaomi
PRODUCT_BRAND := POCO
PRODUCT_MODEL := 25053PC47G

PRODUCT_SYSTEM_NAME := onyx_global
PRODUCT_SYSTEM_DEVICE := onyx

PRODUCT_BUILD_PROP_OVERRIDES += \
    BuildDesc="onyx_global-user 17 CP2A.260605.016 17OS4.0.261119.233507133.QCPEGL.S release-keys" \
    BuildSystemDesc="onyx_global-user 17 CP2A.260605.016 17OS4.0.261119.233507133.QCPEGL.S release-keys" \
    BuildFingerprint=POCO/onyx_global/onyx:17/CP2A.260605.016/17OS4.0.261119.233507133.QCPEGL.S:user/release-keys \
    BuildSystemFingerprint=POCO/onyx_global/onyx:17/CP2A.260605.016/17OS4.0.261119.233507133.QCPEGL.S:user/release-keys \
    BuildFlavor=onyx_global-user \
    DeviceName=$(PRODUCT_SYSTEM_DEVICE) \
    DeviceProduct=$(PRODUCT_SYSTEM_NAME)

PRODUCT_GMS_CLIENTID_BASE := android-xiaomi
