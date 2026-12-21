#
# rk3588 EVB reference board (mainline bring-up baseline).
# The firmware flow (ATF / U-Boot / kernel) is driven by the PRODUCT_* knobs
# and registered by device/rockchip/common/BoardConfigRockchip.mk.
#
include device/rockchip/rk3588/BoardConfigFamily.mk

# EVB reference: LPDDR4x + LPDDR5 combo blob, default speed grade.  Bare names
# resolve under rkbin/bin/<soc>/ (see BoardConfigFamily.mk); adjust per board RAM.
PRODUCT_UBOOT_TPL := rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.17.bin

# distro-boot config surfaced in rkdev/<device>/extlinux.conf
PRODUCT_BOOT_CONF := device/rockchip/rk3588/boot/extlinux.conf

PRODUCT_KERNEL_DTS := rk3588-evb1-v10

include device/rockchip/common/BoardConfigRockchip.mk
