#
# lineage_rk3588 - minimal LineageOS product for the rk3588 mainline
# bring-up.  Hardware enablement is added incrementally in this directory;
# the firmware flow (ATF/U-Boot/kernel) is already wired via BoardConfig.mk.
#
# 64-bit only, like the BoardConfig (no TARGET_2ND_ARCH); see the Fily 8 Pro
# product makefile for how to add 32-bit app support.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/generic_no_telephony.mk)
$(call inherit-product, vendor/lineage/config/common_full_phone.mk)

# userdebug is a development build here: ro.debuggable=1 gives a shell on the
# serial console and adb root (LineageOS's common.mk turns it off otherwise).
PRODUCT_NOT_DEBUGGABLE_IN_USERDEBUG :=

PRODUCT_NAME := lineage_rk3588
PRODUCT_DEVICE := rk3588
PRODUCT_BRAND := Rockchip
PRODUCT_MODEL := Rockchip RK3588 (mainline)
PRODUCT_MANUFACTURER := Rockchip
