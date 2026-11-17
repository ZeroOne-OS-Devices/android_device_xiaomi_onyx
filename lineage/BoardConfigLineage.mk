#
# SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
# SPDX-License-Identifier: Apache-2.0
#

# The board side of lineage/lineage.mk, included by BoardConfig.mk on a Lineage based tree.

-include vendor/lineage/config/BoardConfigReservedSize.mk

# Sepolicy: the Lineage HALs. libperfmgr's is kept for vendor.powerhal.*, which the power HAL sets
# for onyx-thermalbreak (power/).
include device/lineage/sepolicy/libperfmgr/sepolicy.mk
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/lineage/sepolicy/vendor
