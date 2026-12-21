#
# Common BoardConfig fragment shared by all Rockchip platforms built from the
# mainline components at the top of this tree:
#
#   ATF    -> ATF/                 mainline ARM Trusted Firmware (bl31)
#   U-Boot -> u-boot/              mainline U-Boot, binman image packaging
#   Kernel -> PRODUCT_KERNEL_PATH  mainline Linux, per platform
#   rkbin  -> rkbin/               Rockchip blobs (TPL/ddr init, ...)
#   OP-TEE -> optee_os/            optional, built once populated
#
# A platform BoardConfig (device/rockchip/<plat>/BoardConfig.mk) sets the
# PRODUCT_* knobs it cares about BEFORE including this file; everything not
# set falls back to the defaults below.  This file then includes firmware.mk,
# which registers the build rules and hooks them into the normal platform
# build, so a plain `make` after lunch runs the ATF -> U-Boot and kernel
# flows for the lunched platform.
#

# --- ATF -------------------------------------------------------------------
# Source tree and build targets (usually bl31 only; bl32 once OP-TEE lands)
PRODUCT_ATF_PATH ?= ATF
PRODUCT_ATF_TARGETS ?= bl31
PRODUCT_ATF_BUILD_TYPE ?= release
PRODUCT_ATF_CROSS_COMPILE ?= aarch64-linux-gnu-

# --- U-Boot -----------------------------------------------------------------
# PRODUCT_UBOOT_CONFIG is the defconfig name (without _defconfig suffix is
# NOT supported here, pass the full name, e.g. evb-rk3588).
PRODUCT_UBOOT_PATH ?= u-boot
# PRODUCT_UBOOT_TPL: rkbin DDR init blob passed to binman as ROCKCHIP_TPL.
#   - a bare blob name resolves under $(PRODUCT_RKBIN_PATH)/bin/<soc>/
#     (e.g. "rk3588_ddr_lp4_2112MHz_lp5_2400MHz_v1.17.bin" -> rkbin/bin/rk35/)
#   - a path relative to the tree root or absolute is used as-is
#   - empty only for SoCs whose DRAM init lives in mainline U-Boot itself
# Per-board override goes in the board's BoardConfig.mk (RAM type/speed).
PRODUCT_UBOOT_TPL ?=
# PRODUCT_BOOT_CONF: board extlinux.conf (distro-boot config) linked into
# rkdev/<device>/extlinux.conf by the rkdev refresh step.
PRODUCT_BOOT_CONF ?=
# ---- parameter.txt (upgrade_tool / rkdeveloptool partition table) -----------
# First partition MUST be (uboot) at sector 0x4000: SPL reads the FIT from
# CONFIG_SYS_MMCSD_RAW_MODE_U_BOOT_SECTOR=0x4000 and BL31/TEE are inside the
# FIT (no separate trust partition).  Sizes/offsets are 512B sectors.
PRODUCT_PARAMETER_MACHINE ?= $(TARGET_BOARD_PLATFORM)_s
PRODUCT_PARAMETER_MTDPARTS ?= \
  0x00004000@0x00004000(uboot),0x00002000@0x00008000(misc),0x0000C000@0x0000A000(boot),0x00002000@0x00016000(dtbo),0x00000800@0x00018000(vbmeta),0x00400000@0x00018800(super),-@0x00418800(userdata:grow)
PRODUCT_PARAMETER_CMDLINE_EXTRA ?=
# PRODUCT_LOADER_INI: rkbin MINIALL.ini template packed into loader.bin — the
# MiniLoaderAll that `upgrade_tool ul` / `upgrade_tool db` take.  Its DDR
# entries are replaced with this board's PRODUCT_UBOOT_TPL, so loader and
# idbloader.img always share one DDR blob.  Empty disables loader.bin.
PRODUCT_LOADER_INI ?=
# boot_merger used to pack loader.bin (rkbin's; needs the flags-driven >=1.35 CLI)
PRODUCT_BOOT_MERGER ?= $(PRODUCT_RKBIN_PATH)/tools/boot_merger
# Extra make variables appended verbatim, e.g. "BL32=... EXTRA_CFLAGS=..."
PRODUCT_UBOOT_EXTRA_ARGS ?=
# U-Boot Kconfig fragments (tree-relative paths) merged on top of the board
# defconfig via olddefconfig, e.g. Android bootmeth / fastboot options.
PRODUCT_UBOOT_CONFIG_FRAGMENTS ?=

# --- Android boot.img -------------------------------------------------------
# Packed by gen-bootimg.sh (header v2: kernel + dtb + optional ramdisk) for
# `upgrade_tool di -b boot.img` and U-Boot CONFIG_BOOTMETH_ANDROID.
PRODUCT_MKBOOTIMG ?= system/tools/mkbootimg/mkbootimg.py
# boot_devices names the first-stage mount device. loglevel=4 keeps everything
# below errors off the serial console: with printk.devkmsg=on the userspace logs
# reach it too, and at loglevel=7 they make the console shell unusable.
PRODUCT_BOOT_CMDLINE ?= earlycon=uart8250,mmio32,0xfeb50000 console=ttyS2,1500000 rootwait loglevel=4 printk.devkmsg=on androidboot.hardware=rk30board androidboot.selinux=permissive

# --- Kernel -----------------------------------------------------------------
PRODUCT_KERNEL_ARCH ?= arm64
# First entry is the base defconfig, the remaining ones are applied on top
# (kbuild `make fragment.config` style), like the RK SDK's PRODUCT_KERNEL_CONFIG.
PRODUCT_KERNEL_CONFIG ?= defconfig
# Space separated dts file names without suffix, built from
# arch/$(PRODUCT_KERNEL_ARCH)/boot/dts/$(PRODUCT_KERNEL_DTS_DIR)/
PRODUCT_KERNEL_DTS_DIR ?= rockchip
PRODUCT_KERNEL_IMAGE ?= Image
# auto: AOSP prebuilt clang when present, system aarch64 gcc otherwise
PRODUCT_KERNEL_TOOLCHAIN ?= auto
# Kernel source is kept as a tarball; prepare_kernel.sh extracts it on the
# first build and (re)applies the patch directories.  Set empty to use an
# already extracted source tree directly (no extraction / patching).
PRODUCT_KERNEL_ARCHIVE ?= $(PRODUCT_KERNEL_PATH).tar.xz
# Patch directories applied on top of the extracted tree, in order:
# common patches first, board patches last.  Relative to the tree root.
PRODUCT_KERNEL_PATCH_DIRS ?= device/rockchip/common/kernel/patches
# Directory holding the board's device tree(s), symlinked into the extracted
# kernel tree at arch/$(PRODUCT_KERNEL_ARCH)/boot/dts/$(PRODUCT_KERNEL_DTS_DIR)/
PRODUCT_KERNEL_DTS_SRC_DIR ?=
# Kernel modules (names without .ko) staged next to the kernel, in
# obj/ROCKCHIP/kernel/modules/.  Modules are built whenever the config asks
# for any, which the arm64 defconfig alone does (more than a thousand of
# them); a module only loads into the kernel built with it.
PRODUCT_KERNEL_MODULES ?=

# --- Blobs / optional components -------------------------------------------
PRODUCT_RKBIN_PATH ?= rkbin
# OP-TEE: disabled unless the platform sets PRODUCT_OPTEE_FLAVOR (e.g. rk3588)
PRODUCT_OPTEE_PATH ?= optee_os
PRODUCT_OPTEE_PLATFORM ?= rockchip
PRODUCT_OPTEE_FLAVOR ?=
PRODUCT_OPTEE_CROSS_COMPILE ?= aarch64-linux-gnu-
# 64-bit TAs only by default (the 32-bit TA dev kit needs an armhf toolchain)
PRODUCT_OPTEE_EXTRA_ARGS ?=

# --- Rockchip upgrade images (update.img / update_spi_*.img) -------------------
# RK_UPGRADE_IMAGE lists the Rockchip upgrade images to produce.  The full
# package is always built because the SPI/NVMe/SATA variants are signed copies
# of it; only the files in this list are copied to $(PRODUCT_OUT).  Boards
# select what they need in their BoardConfig.mk, e.g.
#   RK_UPGRADE_IMAGE := update.img update_spi_nvme.img update_spi_sata.img
RK_UPGRADE_IMAGE ?= update.img
# Pack tools (RKTools/linux/Linux_Pack_Firmware/rockdev by default).  The
# tools are copied into a writable stage by gen-updateimg.sh because the source
# tree is read-only inside the soong build.
PRODUCT_UPDATEIMG_TOOLS ?= RKTools/linux/Linux_Pack_Firmware/rockdev
# rkImageMaker chip id; empty = map TARGET_BOARD_PLATFORM in gen-updateimg.sh
PRODUCT_UPDATEIMG_CHIP ?=
# Optional board-specific package-file (tree-relative or absolute)
PRODUCT_UPDATEIMG_PACKAGE_FILE ?=
# Optional board-specific spinor parameter / package-file
PRODUCT_UPDATEIMG_SPINOR_PARAMETER ?=
PRODUCT_UPDATEIMG_SPINOR_PACKAGE_FILE ?=
# Loader and uboot partition images used in the package
PRODUCT_UPDATEIMG_LOADER ?= $(PRODUCT_OUT)/loader.bin
PRODUCT_UPDATEIMG_UBOOT ?= $(PRODUCT_OUT)/u-boot.itb
# Attach update.img to ALL_DEFAULT_INSTALLED_MODULES so a plain `make` packs
# it at the end of the build.  Boards that do not want this set it to false.
PRODUCT_UPDATEIMG_IN_DROIDCORE ?= true

# --- Graphics -----------------------------------------------------------------
# The Mali GPUs of these SoCs run on the panthor kernel driver and the display
# on rockchip-drm. Userspace is Mesa (staged by build_mesa.sh as prebuilts),
# AOSP's minigbm gralloc and drm_hwcomposer, each with the Rockchip backend
# from hardware/rockchip. minigbm picks its backend through this variable.
SOONG_CONFIG_NAMESPACES += minigbm
SOONG_CONFIG_minigbm += platform
SOONG_CONFIG_minigbm_platform := rockchip

# --- SELinux -----------------------------------------------------------------
# Vendor policy for the HALs under hardware/rockchip, shared by all platforms.
BOARD_VENDOR_SEPOLICY_DIRS += hardware/rockchip/sepolicy/vendor

# Pull in the build glue.  The include-once guard lives in firmware.mk; this
# guard keeps a platform from running it twice when BoardConfigs are stacked.
ifeq ($(ROCKCHIP_BOARD_CONFIG_COMMON),)
ROCKCHIP_BOARD_CONFIG_COMMON := true
-include device/rockchip/common/firmware.mk
endif
