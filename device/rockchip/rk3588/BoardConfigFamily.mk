#
# rk3588 family BoardConfig - shared by all rk3588/rk3588s boards.
# Mirrors the Rockchip SDK layout (device/rockchip/rk3588/BoardConfig.mk is
# the family config, boards live in subdirectories).
#
# Boards include this file, override their board-specific knobs, then include
# device/rockchip/common/BoardConfigRockchip.mk LAST (it registers and
# validates the firmware flow against the final knob values).
#

TARGET_ARCH := arm64
TARGET_CPU_ABI := arm64-v8a
# rk3588 and rk3588s share the same CPU complex (4x A76 + 4x A55, ARMv8.2-A);
# TARGET_ARCH_VARIANT must be an explicit soong arch variant ("armv8" alone
# is rejected by soong's variant validation).
TARGET_ARCH_VARIANT := armv8-2a
TARGET_CPU_VARIANT := cortex-a76
TARGET_CPU_VARIANT_RUNTIME := cortex-a55
TARGET_BOARD_PLATFORM := rk3588
TARGET_BOOTLOADER_BOARD_NAME := rk3588

# Boot chain is built by the rockchip firmware flow (rockchip-atf/-uboot),
# not by the platform build itself.
TARGET_NO_BOOTLOADER := true
TARGET_NO_RADIOIMAGE := true
TARGET_USERIMAGES_USE_EXT4 := true

# ---- firmware flow knobs (family defaults, per-board overrides below) -------
# ATF: mainline has a single rk3588 platform covering both rk3588 and rk3588s
PRODUCT_ATF_PLAT := rk3588

# U-Boot: mainline defconfig; DDR init comes from the rkbin TPL blob
# (mainline U-Boot for rk3588(x) expects an external TPL unless a board
# selects the mainline TPL DRAM driver).
PRODUCT_UBOOT_CONFIG := evb-rk3588
# Enable Android boot image / bootmeth_android / fastboot via Android-side fragment
PRODUCT_UBOOT_CONFIG_FRAGMENTS += device/rockchip/common/uboot/android-boot.config
# DDR-init blob passed to binman as ROCKCHIP_TPL.  Bare names are resolved
# under $(PRODUCT_RKBIN_PATH)/bin/<soc>/ (i.e. rkbin/bin/rk35/); a path
# relative to the tree root or absolute also works.  Boards should override
# this in their own BoardConfig.mk — pick the blob matching the board's RAM
# type (LP4/LP4x/LP5) and speed grade; the list of available blobs is
# `ls rkbin/bin/rk35/<plat>_ddr_*.bin`.
PRODUCT_UBOOT_TPL ?= rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.17.bin
# MiniLoaderAll template for loader.bin (upgrade_tool `ul` / `db`): DDR +
# usbplug + SPL; the DDR entry is overridden per board from PRODUCT_UBOOT_TPL
PRODUCT_LOADER_INI ?= rkbin/RKBOOT/RK3588MINIALL.ini

# Kernel: mainline 6.18 tree extracted at the top of the source tree.
# BOARD_KERNEL_IMAGE_NAME is required by vendor/lineage/build/tasks/kernel.mk
# and describes the packaging format for boot.img later.
PRODUCT_KERNEL_PATH := kernel/linux-6.18.67
# Mainline defconfig + the Android requirements fragment; boards append
# their own fragment after these.
PRODUCT_KERNEL_CONFIG := defconfig device/rockchip/common/kernel/android.config
BOARD_KERNEL_IMAGE_NAME := Image

# OP-TEE: mainline optee_os (cloned at the tree root); tee.bin is packed into
# u-boot.itb and entered via the bl31_params BL32 handoff.
PRODUCT_OPTEE_FLAVOR := rk3588
