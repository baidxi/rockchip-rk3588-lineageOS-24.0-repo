#
# rk3588s Fily 8Pro board (mainline bring-up).
# Reference configs live in the Rockchip Android_12 SDK:
#   - vendor kernel dts : kernel-5.10/arch/arm64/boot/dts/rockchip/
#                           rk3588s-fily-8pro.dts (+ rk3588s-fily-tablet.dtsi)
#   - vendor u-boot     : u-boot/configs/rk3588-fily-8pro_defconfig
#
include device/rockchip/rk3588/BoardConfigFamily.mk

# Rockchip upgrade images: build the normal update.img plus the SPI NOR/NVMe
# and SPI NOR/SATA variants.  The list is read by
# device/rockchip/common/firmware.mk and gen-updateimg.sh.
RK_UPGRADE_IMAGE := update.img update_spi_nvme.img update_spi_sata.img

# U-Boot: mainline board port (rk3588s-fily-8pro.dts + fily-8pro-rk3588s_defconfig)
PRODUCT_UBOOT_CONFIG := fily-8pro-rk3588s
PRODUCT_UBOOT_CONFIG_FRAGMENTS += device/rockchip/rk3588/rk3588s_fily_8pro/uboot/charger.config
# RK806 system PMIC: power-key long-press config, system power-off (needed for power-off charging)
PRODUCT_UBOOT_CONFIG_FRAGMENTS += device/rockchip/rk3588/rk3588s_fily_8pro/uboot/pmic.config

# Partition layout aligned with the Fily 8 Pro BSP (512-byte sectors):
#   uboot 6MiB @0x4000, misc 4MiB @0x9000 (BCB for bootmeth_android),
#   boot 100MiB @0xd800 (fits 47MiB mainline kernel + ramdisk + dtb),
#   super ~3.1GiB, userdata grows to end of eMMC.
PRODUCT_PARAMETER_MTDPARTS := \
  0x00002000@0x00002000(security),0x00003000@0x00004000(uboot),0x00002000@0x00007000(trust),0x00002000@0x00009000(misc),0x00002000@0x0000b000(dtbo),0x00000800@0x0000d000(vbmeta),0x00032000@0x0000d800(boot),0x00036000@0x0003f800(recovery),0x000ba000@0x00075800(backup),0x000c0000@0x0012f800(cache),0x00008000@0x001ef800(metadata),0x00000800@0x001f7800(baseparameter),0x00614000@0x001f8000(super),-@0x0080c000(userdata:grow)

# Kernel: mainline port of the BSP board description
# (rk3588s-fily-8pro.dts + the panel driver it binds to)
PRODUCT_KERNEL_DTS := rk3588s-fily-8pro
PRODUCT_KERNEL_CONFIG += device/rockchip/rk3588/kernel/rk3588s-fily-8pro.config
# The kernel tree (kernel/linux-6.18.67) is extracted from its tarball and
# patched on the first build.  Platform-independent driver patches come first
# (device/common/kernel/patches), then the Rockchip family patches, then the
# board's own patches last; the board dts is symlinked from this board
# directory into the extracted tree.
PRODUCT_KERNEL_PATCH_DIRS := \
    device/common/kernel/patches \
    device/rockchip/common/kernel/patches \
    device/rockchip/rk3588/rk3588s_fily_8pro/kernel/patches
PRODUCT_KERNEL_DTS_SRC_DIR := device/rockchip/rk3588/rk3588s_fily_8pro/kernel
# The video codec drivers are modules while they are under development: a new
# build goes on the board with adb push + insmod instead of a kernel flash.
# firmware.mk installs the modules in the vendor image (/vendor/lib/modules),
# where init.kernel-modules.rc loads them at boot, in this order: the decoders
# need v4l2-mem2mem, v4l2-h264 and v4l2-vp9 first, and the AV1 decoder
# (hantro-vpu, the Verisilicon VPU981 on the av1d node) needs v4l2-jpeg as
# well.  hantro-vpu also binds the vpu121/vepu121 nodes of the SoC, whose
# H.264 decoder node would otherwise come before rkvdec's and be the one the
# Codec 2 HAL finds for H.264; it therefore loads after rockchip-vdec.  They
# have no Kconfig prompt and follow the decoder (the =y for them in the kernel
# config fragment has no effect), so they are staged and loaded with it.
# rknpu is the Rockchip RKNPU2 driver (patch 0016, vendor ioctl ABI for the
# RKNN runtime); it is a module as well and loads from the vendor image.
PRODUCT_KERNEL_MODULES := v4l2-mem2mem v4l2-h264 v4l2-vp9 v4l2-jpeg rockchip-vdec rockchip-rkvenc hantro-vpu rknpu

# WiFi: AP6275P (BCM43752) on PCIe driven by the mainline brcmfmac driver,
# which is built into the kernel.  The firmware is built into the kernel too
# (CONFIG_EXTRA_FIRMWARE in the kernel config) because the PCI probe happens
# before /vendor is mounted; the copy on /vendor/etc/firmware is only a
# fallback for requests made after boot.
# BOARD_WLAN_DEVICE is intentionally not set: AOSP's bcmdhd vendor HAL does
# not match the mainline brcmfmac interface.  The Rockchip AIDL IWifi HAL in
# hardware/rockchip/wifi uses its own libwifi-hal-rockchip instead.
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
BOARD_HOSTAPD_DRIVER := NL80211
WIFI_HIDL_UNIFIED_SUPPLICANT_SERVICE_RC_ENTRY := true
# One STA interface; the legacy HAL does not create virtual interfaces.
WIFI_HAL_INTERFACE_COMBINATIONS := {{{STA}, 1}}

# ---- AOSP / LineageOS 24.0 (Android 17, non-A/B, dynamic partitions) --------
# Bypass vendor/lineage/build/tasks/kernel.mk; our firmware.mk provides
# $(PRODUCT_OUT)/kernel and $(PRODUCT_OUT)/dtb.img directly.
TARGET_NO_KERNEL_OVERRIDE := true
AB_OTA_UPDATER := false

# Android boot.img (header v2: kernel + ramdisk + dtb.img).
# Uses standard Android default base/kernel_offset so mainline U-Boot's
# loadaddr=0x1ffff800 boots the kernel zero-copy at 0x20000000 (2MiB aligned).
BOARD_BOOT_HEADER_VERSION := 2
BOARD_INCLUDE_DTB_IN_BOOTIMG := true
BOARD_KERNEL_BASE := 0x10000000
BOARD_KERNEL_PAGESIZE := 2048
BOARD_KERNEL_OFFSET := 0x00008000
BOARD_RAMDISK_OFFSET := 0x01000000
BOARD_SECOND_OFFSET := 0x00f00000
BOARD_TAGS_OFFSET := 0x00000100
BOARD_DTB_OFFSET := 0x01f00000
# no_console_suspend keeps the serial console alive while the devices are put
# to sleep, so the last thing before a failed suspend is on the console; drop
# it once standby works.
# Bring-up: loglevel=7 so init's service exit status/signal lines and the
# service's stdio_to_kmsg output are visible on the serial console.
# cma=512M: the AV1 decoder (hantro-vpu) allocates its bitstream and
# reference (CAPTURE) buffers with vb2-dma-contig, 12 frames of the picture
# plus two bitstream buffers; 16 MB (the kernel's 32 MB default CMA pool) is
# not enough even for 1280x720.  The board has 8 GB of RAM.
BOARD_KERNEL_CMDLINE := \
  earlycon=uart8250,mmio32,0xfeb50000 console=ttyS2,1500000 rootwait loglevel=7 \
  printk.devkmsg=on initcall_debug no_console_suspend cma=512M \
  firmware_class.path=/vendor/etc/firmware \
  androidboot.hardware=rk30board androidboot.boot_devices=fe2e0000.mmc \
  androidboot.selinux=permissive
BOARD_MKBOOTIMG_ARGS += --header_version $(BOARD_BOOT_HEADER_VERSION)
BOARD_MKBOOTIMG_ARGS += --dtb_offset $(BOARD_DTB_OFFSET)

BOARD_BOOTIMAGE_PARTITION_SIZE := 104857600
BOARD_RECOVERYIMAGE_PARTITION_SIZE := 113246208
TARGET_RECOVERY_FSTAB := device/rockchip/rk3588/rk3588s_fily_8pro/fstab.rk30board

# Dynamic partitions (super.img aligned with BSP 0x614000 sectors = 3263168512 B)
BOARD_SUPER_PARTITION_SIZE := 3263168512
BOARD_SUPER_PARTITION_GROUPS := rockchip_dynamic_partitions
BOARD_ROCKCHIP_DYNAMIC_PARTITIONS_SIZE := 3258974208
BOARD_ROCKCHIP_DYNAMIC_PARTITIONS_PARTITION_LIST := system system_ext vendor product odm
BOARD_BUILD_SUPER_IMAGE_BY_DEFAULT := true

BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_SYSTEM_EXTIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_PRODUCTIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_ODMIMAGE_FILE_SYSTEM_TYPE := ext4
TARGET_COPY_OUT_VENDOR := vendor
TARGET_COPY_OUT_PRODUCT := product
TARGET_COPY_OUT_SYSTEM_EXT := system_ext
TARGET_COPY_OUT_ODM := odm

BOARD_USERDATAIMAGE_FILE_SYSTEM_TYPE := f2fs
BOARD_USERDATAIMAGE_PARTITION_SIZE := 1073741824
BOARD_CACHEIMAGE_FILE_SYSTEM_TYPE := ext4
BOARD_CACHEIMAGE_PARTITION_SIZE := 402653184
BOARD_FLASH_BLOCK_SIZE := 131072
# fstab.rk30board mounts /metadata in the first stage. The build only creates
# the /metadata mount point in the (read-only) system image with this flag:
# without it init cannot move the mount under /system and reboots to bootloader.
BOARD_USES_METADATA_PARTITION := true

# VINTF
DEVICE_MANIFEST_FILE := device/rockchip/rk3588/rk3588s_fily_8pro/manifest.xml
# The device-specific AIDL HALs (rockchip.rknn, declared by the HAL module's
# vintf_fragments) must also appear in the device framework compatibility
# matrix, or check_vintf_all rejects the merged device manifest.
DEVICE_FRAMEWORK_COMPATIBILITY_MATRIX_FILE += \
    device/rockchip/rk3588/rk3588s_fily_8pro/framework_compatibility_matrix.xml

include device/rockchip/common/BoardConfigRockchip.mk
