#
# lineage_rk3588s_fily_8pro - LineageOS product for the rk3588s Fily 8Pro
# (tablet form factor, mirroring the Rockchip SDK board of the same name).
#
# 64-bit only, like the BoardConfig (no TARGET_2ND_ARCH): core_64_bit.mk would
# select the 64+32 zygote and zygote_secondary would fail on the missing
# app_process32. To run 32-bit apps add TARGET_2ND_ARCH and inherit
# core_64_bit.mk instead.
#
# A development build. On userdebug and eng, WITH_ADB_INSECURE is LineageOS's
# own switch for ro.debuggable=1 and adb without key authentication (a shell
# on the serial console, adb root); a user build keeps the adb key dialog.
# WITH_SU adds /system/xbin/su, which root and shell may run without any
# prompt, so the serial console can become root; common.mk leaves it out of
# user builds by itself. Both are read by vendor/lineage/config/common.mk,
# so they have to be set before the inherits below.
ifneq ($(filter userdebug eng,$(TARGET_BUILD_VARIANT)),)
WITH_ADB_INSECURE := 1
WITH_SU := true
endif

$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
# full_base rather than bare generic_no_telephony: it brings the language list
# (PRODUCT_LOCALES, zh_CN included), without which the apps are built with
# their translations stripped and no language but English can be selected.
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base.mk)
$(call inherit-product, frameworks/native/build/tablet-10in-xhdpi-2048-dalvik-heap.mk)
$(call inherit-product, vendor/lineage/config/common_full_tablet_wifionly.mk)

# Debug builds (userdebug and eng): init's debug configuration.  Product
# variables cannot be set from a BoardConfig.
PRODUCT_PACKAGES_DEBUG += init-debug.rc

# The features of the tablet. android.software.app_widgets among them is what
# makes system_server start AppWidgetService; without it Launcher3 crashes on
# a null AppWidgetManager and there is no home screen.
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/tablet_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/tablet_core_hardware.xml

PRODUCT_NAME := lineage_rk3588s_fily_8pro
PRODUCT_DEVICE := rk3588s_fily_8pro
PRODUCT_BRAND := Rockchip
PRODUCT_MODEL := Fily 8Pro (RK3588S mainline)
PRODUCT_MANUFACTURER := Rockchip

# Launching with this release: the vendor API level init derives from it
# (202604) is what makes the user space use memfd instead of the ashmem
# mainline does not have.
PRODUCT_SHIPPING_API_LEVEL := 37
PRODUCT_CHARACTERISTICS := tablet
PRODUCT_USE_DYNAMIC_PARTITIONS := true
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

# First-stage mount fstab (in ramdisk) and vendor init/fstab
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/fstab.rk30board:$(TARGET_COPY_OUT_RAMDISK)/fstab.rk30board \
    device/rockchip/rk3588/rk3588s_fily_8pro/fstab.rk30board:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.rk30board \
    device/rockchip/rk3588/rk3588s_fily_8pro/init.rk30board.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.rk30board.rc

# The device nodes of the video decoder, for the Codec 2 HAL: AOSP's generic
# ueventd rules leave them root only.  ueventd loads /vendor/etc/ueventd.rc.
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/ueventd.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc

# USB: device mode is the AIDL IUsbGadget HAL on the mainline configfs gadget
# (adb, mtp, ptp, midi, rndis, ncm, uvc) with the init rc that creates the
# gadget tree; host mode uses the mainline xHCI/EHCI/OHCI controllers switched
# by Type-C role.  The feature XMLs are required: without FEATURE_USB_HOST
# SystemServer never starts UsbService (there is no legacy android_usb node on
# the mainline kernel), and FEATURE_MIDI exposes the MIDI gadget option.
# ro.usb.uvc.enabled shows the webcam option and starts DeviceAsWebcam;
# vendor.usb.rndis.config names the mainline configfs RNDIS instance (the
# default gsi.rndis is an Android vendor function that does not exist here).
PRODUCT_PACKAGES += \
    android.hardware.usb.gadget-service.rockchip \
    init.rk30board.usb.rc
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.software.midi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.midi.xml
PRODUCT_VENDOR_PROPERTIES += \
    ro.usb.uvc.enabled=true \
    vendor.usb.rndis.config=rndis.gs4

# Graphics: AOSP's minigbm gralloc and drm_hwcomposer, each with the Rockchip
# backend from hardware/rockchip (panthor allocation, rockchip-drm scanout), and
# Mesa's Panfrost as the EGL/GLES driver (prebuilts built by build_mesa.sh).
# librockchip_grallocinfo (hardware/rockchip/grallocinfo) describes gralloc buffers (DRM format, plane
# layout) for Mesa through the platform's mapper: Mesa is built with the NDK
# and cannot ask libui itself, and without it it cannot import the video
# buffers, which kills SurfaceFlinger whenever it has to compose one with the
# GPU (tests in hardware/rockchip/mesa/tests).
PRODUCT_PACKAGES += \
    android.hardware.graphics.allocator-service.minigbm \
    mapper.minigbm \
    android.hardware.composer.hwc3-service.rockchip \
    librockchip_grallocinfo \
    libEGL_mesa \
    libGLESv1_CM_mesa \
    libGLESv2_mesa \
    libgallium_dri

# The mapper libui loads is the one the allocator names, the EGL libraries are
# libEGL_<ro.hardware.egl>.so, and panthor's GLES is 3.1.
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.gralloc=minigbm \
    ro.hardware.egl=mesa \
    ro.opengles.version=196610

# Audio: the Rockchip AIDL audio HALs (hardware/rockchip/audio, on AOSP's
# reference implementation) with AOSP's volume tables and the board's module
# layout. audioserver only accepts AIDL or HIDL audio HALs and crashes without
# one, which then blocks system_server.
# The tinyalsa tools (TMIX/tinyplay/tinycap) are the board's bring-up and
# debugging path for the ES8388 mixer controls, playback and capture; they are
# installed on /system because the board is normally driven over the serial
# console / adb shell.
PRODUCT_PACKAGES += \
    android.hardware.audio.service-aidl.rockchip \
    android.hardware.audio.effect.service-aidl.rockchip

ifneq ($(filter userdebug eng,$(TARGET_BUILD_VARIANT)),)
PRODUCT_PACKAGES += \
    tinymix \
    tinyplay \
    tinycap \
    tinypcminfo
endif

$(call inherit-product, frameworks/av/services/audiopolicy/audio_policy_config_vendor_1.mk)
$(call inherit-product, hardware/interfaces/audio/aidl/default/audio_effects.mk)
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    device/rockchip/rk3588/rk3588s_fily_8pro/audio/primary_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/primary_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration_7_0.xml

# Power: the Rockchip power HAL (hardware/rockchip/power), which turns the
# modes and boosts of the framework into CPU and GPU frequency limits.
PRODUCT_PACKAGES += android.hardware.power-service.rockchip

# Health: the Rockchip health HAL (hardware/rockchip/health), which reports the
# CW2015 fuel gauge and BQ25890 charger through IHealth/default.
PRODUCT_PACKAGES += android.hardware.health-service.rockchip

# WiFi: AP6275P (BCM43752) driven by the mainline brcmfmac driver (built into
# the kernel; its firmware is built into the kernel as well, see the kernel
# config).  The AIDL IWifi HAL in hardware/rockchip/wifi serves
# android.hardware.wifi.IWifi/default on top of the minimal Rockchip legacy
# HAL.  supplicant and hostapd are AOSP's AIDL services (nl80211), which is
# also what the framework on this release declares in the compatibility
# matrix (android.hardware.wifi.supplicant V5 and
# android.hardware.wifi.hostapd V3).  No HIDL WiFi HAL is installed: it is
# not part of the target compatibility matrix and would conflict with the
# AIDL services.
PRODUCT_PACKAGES += \
    android.hardware.wifi-service.rockchip \
    wpa_supplicant \
    hostapd
# wpa_supplicant/hostapd configs: the stock BSP values.
PRODUCT_COPY_FILES += \
    hardware/rockchip/wifi/config/wpa_supplicant.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    hardware/rockchip/wifi/config/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    hardware/rockchip/wifi/config/p2p_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/p2p_supplicant_overlay.conf
# Firmware copy on /vendor is only a fallback (firmware_class.path); the
# brcmfmac probe at boot gets the same files built into the kernel.
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/firmware/brcm/brcmfmac43752-pcie.bin:$(TARGET_COPY_OUT_VENDOR)/etc/firmware/brcm/brcmfmac43752-pcie.bin \
    device/rockchip/rk3588/firmware/brcm/brcmfmac43752-pcie.txt:$(TARGET_COPY_OUT_VENDOR)/etc/firmware/brcm/brcmfmac43752-pcie.txt \
    device/rockchip/rk3588/firmware/brcm/brcmfmac43752-pcie.clm_blob:$(TARGET_COPY_OUT_VENDOR)/etc/firmware/brcm/brcmfmac43752-pcie.clm_blob
PRODUCT_VENDOR_PROPERTIES += \
    wifi.interface=wlan0 \
    wifi.direct.interface=p2p-dev-wlan0 \
    wifi.supplicant_scan_interval=15
# The Rockchip WiFi HAL (hardware/rockchip/wifi/hal) describes the WiFi
# hardware of the board through vendor properties, so the same HAL serves
# boards with another chip: the primary STA interface name, the kernel driver
# and the chip/firmware description reported to the framework.
PRODUCT_VENDOR_PROPERTIES += \
    vendor.wifi.primary_iface=wlan0 \
    vendor.wifi.driver_version=brcmfmac \
    vendor.wifi.firmware_version=BCM43752/2 (AP6275P)
# WifiService checks for the declaration of the supplicant service before
# using the vendor AIDL implementation; the feature permissions declare WiFi
# to the framework.
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml

# Bluetooth: AP6275P (BCM43752) Bluetooth on UART9 (the stock BSP
# bt_vendor.conf uses UartPort = /dev/ttyS9).  The mainline DTS binds UART9 to
# the hci_uart_bcm serdev driver, which owns the UART and exposes hci0, so the
# AIDL HCI HAL talks to the controller through the kernel HCI user channel;
# vendor.ser.bt-uart is only the serial fallback path of the HAL.
PRODUCT_PACKAGES += android.hardware.bluetooth-service.rockchip
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml
# BCM4362A2.hcd is the Broadcom patchram of the AP6275P (its embedded version
# string is "BCM43752A2 ... Ampak AP6275P").  hci_uart_bcm requests
# brcm/BCM4362A2.hcd at probe, before /vendor is mounted, so it is built into
# the kernel too (CONFIG_EXTRA_FIRMWARE); this copy is the fallback.
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/firmware/brcm/BCM4362A2.hcd:$(TARGET_COPY_OUT_VENDOR)/etc/firmware/brcm/BCM4362A2.hcd
PRODUCT_VENDOR_PROPERTIES += \
    vendor.ser.bt-uart=/dev/ttyS9
# Bluetooth profile services are gated by Android's BluetoothProperties
# sysprops (com.android.bluetooth.btservice.Config).  Without them only GATT
# and ASHA start, so a paired device finds no A2DP/HFP/AVRCP profile, closes
# the ACL immediately and looks unpaired.  Use the AOSP goldfish phone/tablet
# set (BR/EDR audio, HID, MAP/OPP/PAN/PBAP).
PRODUCT_PRODUCT_PROPERTIES += \
    bluetooth.profile.a2dp.source.enabled=true \
    bluetooth.profile.avrcp.target.enabled=true \
    bluetooth.profile.gatt.enabled=true \
    bluetooth.profile.hfp.ag.enabled=true \
    bluetooth.profile.hid.device.enabled=true \
    bluetooth.profile.hid.host.enabled=true \
    bluetooth.profile.map.server.enabled=true \
    bluetooth.profile.mcp.server.enabled=true \
    bluetooth.profile.opp.enabled=true \
    bluetooth.profile.pan.nap.enabled=true \
    bluetooth.profile.pan.panu.enabled=true \
    bluetooth.profile.pbap.server.enabled=true

# Battery capacity for the power profile: AOSP's default power_profile.xml has
# the placeholder battery.capacity of 2 (mAh), which PowerProfile and battery
# apps such as DevCheck report as 2000 mAh.  The pack of this board is 5000 mAh
# (charge-full-design-microamp-hours = <5000000> in the device tree).  The
# overlay is a copy of frameworks/base/core/res/res/xml/power_profile.xml with
# only battery.capacity changed.  Its values/config.xml makes the hall switch
# of the flip cover (gpio-keys in the board dts) sleep the device when the
# cover closes and wake it when it opens (config_lidControlsSleep).
DEVICE_PACKAGE_OVERLAYS += device/rockchip/rk3588/rk3588s_fily_8pro/overlay

# Navigation: gesture navigation is the default.  AOSP ships the navigation
# mode as runtime overlays; enabling the gestural one in the product overlay
# configuration is the supported way to make it the initial state, and it
# keeps "three button navigation" in Settings working as before (it enables
# the three-button overlay instead):
#   - back:        swipe in from the left or right edge of the screen
#   - home:        swipe up from the bottom
#   - recent apps: swipe up from the bottom and hold
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/overlay-config/config.xml:$(TARGET_COPY_OUT_PRODUCT)/overlay/config/config.xml

# Lights: the Rockchip lights HAL (hardware/rockchip/lights), which exposes the
# pwm-backlight panel backlight as LightType::BACKLIGHT.  Its init rc also fixes
# the ownership of the backlight sysfs nodes, which the display composer
# (drm_hwcomposer, SurfaceFlinger's brightness path) runs as system to write.
PRODUCT_PACKAGES += android.hardware.lights-service.rockchip

# Sensors: the Rockchip AIDL sensors HAL (hardware/rockchip/sensors), which
# exposes the MPU6500 accelerometer and gyroscope (with the MMA7660 as
# accelerometer fallback), the AK8963 magnetometer and the EM30918 ambient
# light sensor from the kernel IIO class as ISensors/default.  The hall switch
# of the flip cover is not a sensor of the HAL: the kernel reports it as the
# lid switch (see the overlay above).
# Only the AIDL service is installed: this framework (target-level 202604)
# requires the AIDL interface.  The HIDL 2.1 implementation in the same
# directory (android.hardware.sensors@2.1-service.rockchip) is kept buildable
# for older clients but must not be installed alongside it.
PRODUCT_PACKAGES += android.hardware.sensors-service.rockchip
# tablet_core_hardware.xml already declares the accelerometer and compass
# features; the gyroscope and light sensor features have to be declared
# separately.
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml

# Media: the software codecs of the com.android.media.swcodec APEX and, for
# H.264, the decoder of the Rockchip Codec 2 HAL.  The framework lists no codec
# at all without a media_codecs.xml (scrcpy finds no H.264 or Opus encoder);
# the device's one includes AOSP's software lists and the Rockchip decoder.
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/media/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    device/rockchip/rk3588/rk3588s_fily_8pro/media/media_codecs_rockchip_c2_video.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_rockchip_c2_video.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_audio.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_c2_video.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_c2_video.xml
# The Codec 2 HAL to look for is AIDL: the default of this property is "hidl",
# and then the framework ignores the AIDL software store that runs from the
# APEX, leaving one codec (the in-process AAC decoder) in the list.
PRODUCT_VENDOR_PROPERTIES += media.c2.hal.selection=aidl

# The Rockchip Codec 2 HAL (hardware/rockchip/media), the component store
# "default" with the H.264 decoder on rkvdec, c2.rk.avc.decoder.
PRODUCT_PACKAGES += android.hardware.media.c2-service.rockchip
# The HAL runs on the video decoder and encoder kernel modules, which the
# vendor image carries in /vendor/lib/modules (device/rockchip/common/
# firmware.mk, PRODUCT_KERNEL_MODULES in BoardConfig.mk) and this rc loads
# at boot, before the HALs start.
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/init.kernel-modules.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.kernel-modules.rc
# hardware/rockchip/media is a Soong namespace of its own, importing
# external/v4l2_codec2, whose component framework and decode components it
# builds on.  The modules of a namespace are installed only once the product
# lists it here.
PRODUCT_SOONG_NAMESPACES += external/v4l2_codec2 hardware/rockchip/media

# An encoder fed from a Surface (scrcpy, camera recording) needs an input
# surface.  With the default, 0, the framework asks the Codec 2 services for
# one and then the OMX service: the software store has none, this product has
# no OMX service, and MediaCodec.createInputSurface() dies in a null
# dereference in its caller.  -1 makes the framework create the surface
# itself, in the process that uses the codec.  The emulator and Cuttlefish
# set it too: they have the same software codecs and no others.  (1 would
# take the surface from the Codec 2 store above.)
PRODUCT_VENDOR_PROPERTIES += debug.stagefright.c2inputsurface=-1

# Camera: the Rockchip AIDL camera provider HAL (hardware/rockchip/camera)
# serves ICameraProvider/internal/0 with the two raw V4L2 capture nodes:
# device 0 is the back OV8858 (with the GPIO3_C1 flash LED) and device 1 the
# front GC5035.  There is no ISP/camera HAL in the BSP here, so the HAL
# converts the raw frames in software (AE/AWB, debayer, digital zoom crop,
# JPEG).  The provider also declares the camera features to the framework.
PRODUCT_PACKAGES += android.hardware.camera.provider-service.rockchip
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.camera.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml

# Generic AIDL HALs for initial bring-up (replaced one-by-one with Rockchip HALs)
PRODUCT_PACKAGES += \
    android.hardware.vibrator-service.example \
    android.hardware.security.keymint-service.nonsecure \
    android.hardware.drm-service.clearkey

# The Rockchip USB HAL (android.hardware.usb-service.rockchip, hardware/rockchip/usb)
# implements IUsb on the mainline Type-C class (fusb302/tcpm): port status,
# role switching (host/device) and the Type-C attributes for UsbPortManager.
PRODUCT_PACKAGES += android.hardware.usb-service.rockchip

# ---- camera IQ files (rkcam-tune) ----
# The calibration and tuning of each camera of the software ISP
# (hardware/rockchip/camera): vendor.camera.iq.N names the IQ file of camera
# N.  Without one a camera runs on the HAL's built-in defaults.  The files
# are written by rkcam-tune (`export`); the tuning GUI's "solidify" puts them
# here.  Rebuild the vendor image to ship a change.
PRODUCT_COPY_FILES += \
    device/rockchip/rk3588/rk3588s_fily_8pro/camera/ov8858_fily_8pro.conf:$(TARGET_COPY_OUT_VENDOR)/etc/camera/rkcam/ov8858_fily_8pro.conf \
    device/rockchip/rk3588/rk3588s_fily_8pro/camera/gc5035_fily_8pro.conf:$(TARGET_COPY_OUT_VENDOR)/etc/camera/rkcam/gc5035_fily_8pro.conf

PRODUCT_VENDOR_PROPERTIES += \
    vendor.camera.iq.0=/vendor/etc/camera/rkcam/ov8858_fily_8pro.conf \
    vendor.camera.iq.1=/vendor/etc/camera/rkcam/gc5035_fily_8pro.conf
# ---- camera IQ files end ----

# NPU: the independent RKNN runtime (vendor/rockchip/rknnrt, /vendor/lib64/
# librknnrt.so) for the mainline rknpu driver (rknpu.ko, loaded by
# init.kernel-modules.rc).  It reads .rknn models and offers the rknn_api
# subset in vendor/rockchip/rknnrt/include/rknn_api.h.
#
# Applications do not link the vendor library: the RKNN AIDL HAL service
# (hardware/rockchip/rknn, rockchip.rknn.IRknn/default) loads the model and
# runs the NPU, and the shim library librknnrt_shim (installed as
# /system/lib64/librknnrt.so) is the app-facing rknn_api.h implementation
# that talks to the service over binder with memfd-shared tensors.  The
# service is declared as a VINTF AIDL HAL by the fragment built from
# hardware/rockchip/rknn/android.hardware.rknn-service.rockchip.xml.
PRODUCT_PACKAGES += \
    librknnrt \
    librknnrt_shim \
    android.hardware.rknn-service.rockchip
