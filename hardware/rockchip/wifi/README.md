# Rockchip WiFi HAL (RK3588S Fily 8 Pro / AP6275P)

WiFi on this board is an AP6275P (Broadcom BCM43752) on PCIe, driven by the
mainline `brcmfmac` kernel driver (built into the kernel image, no modules).
The stock BSP uses the out-of-tree `bcmdhd` driver and the Broadcom HIDL WiFi
HAL; neither is used here.

## Pieces

- **Firmware** — `device/rockchip/rk3588/firmware/brcm/`:
  - `brcmfmac43752-pcie.bin` (stock `fw_bcm43752a2_pcie_ag.bin`)
  - `brcmfmac43752-pcie.txt` (stock `nvram_AP6275P.txt`)
  - `brcmfmac43752-pcie.clm_blob` (stock `clm_bcm43752a2_pcie_ag.blob`)

  They are listed in `CONFIG_EXTRA_FIRMWARE` of
  `device/rockchip/rk3588/kernel/rk3588s-fily-8pro.config` because the PCI
  probe requests them before `/vendor` is mounted.  A copy is also installed
  to `/vendor/etc/firmware/brcm/` and the kernel command line sets
  `firmware_class.path=/vendor/etc/firmware` as a fallback.

- **`hal/wifi_hal_rockchip.cpp`** — `libwifi-hal-rockchip`, a minimal vendor
  legacy WiFi HAL (`wifi_hal_fn`).  It exposes the existing `wlan0` netdev
  created by brcmfmac, reports the driver/firmware description and a minimal
  feature set (2.4/5 GHz STA) and implements the event loop teardown
  handshake.  Scanning, association and key management are done by wificond
  and wpa_supplicant over nl80211, so the remaining legacy HAL entry points
  are left at the `WIFI_ERROR_NOT_SUPPORTED` stubs installed by the AIDL HAL's
  `initHalFuncTableWithStubs()`.  The board-specific strings come from
  vendor properties set in the product makefile (the built-in defaults are
  the AP6275P values below), so the same HAL serves boards with another WiFi
  chip:
  - `vendor.wifi.primary_iface` — name of the primary STA interface
    (default `wlan0`),
  - `vendor.wifi.driver_version` — kernel driver name reported to the
    framework (default `brcmfmac`),
  - `vendor.wifi.firmware_version` — chip/firmware description reported to
    the framework (default `BCM43752/2 (AP6275P)`).

- **`aidl/`** — the AIDL `IWifi/default` HAL, based on AOSP's reference
  implementation in `hardware/interfaces/wifi/aidl/default`, renamed to
  `android.hardware.wifi-service.rockchip`.  The only source change is in
  `wifi_legacy_hal_factory.cpp`: it calls
  `init_wifi_vendor_hal_func_table()` from the linked
  `libwifi-hal-rockchip` directly instead of `dlsym(RTLD_DEFAULT, ...)`, which
  would resolve to the AOSP fallback implementation in `libwifi-hal`.

- **`config/`** — the stock BSP wifi configuration files, installed to
  `/vendor/etc/wifi/`: `wpa_supplicant.conf` (template copied by the AIDL
  supplicant to `/data/vendor/wifi/wpa/wpa_supplicant.conf`), and the
  `wpa_supplicant_overlay.conf` / `p2p_supplicant_overlay.conf` overlays.

- **Supplicant / hostapd** — AOSP's AIDL services from
  `external/wpa_supplicant_8` (`wpa_supplicant` → ISupplicant/default V5,
  `hostapd` → IHostapd/default V3), installed to `/vendor/bin/hw`.  The
  board config sets `BOARD_WPA_SUPPLICANT_DRIVER := NL80211`,
  `BOARD_HOSTAPD_DRIVER := NL80211` and
  `WIFI_HIDL_UNIFIED_SUPPLICANT_SERVICE_RC_ENTRY := true`.

- **HIDL** — not provided.  The Android 17 compatibility matrix
  (`compatibility_matrix.202604.xml`) requires the AIDL WiFi/supplicant/
  hostapd interfaces only; the HIDL `android.hardware.wifi@1.5` default
  service of the Android 12 BSP does not exist in this tree and would
  register a second, conflicting HAL on this release.

## Notes

- `BOARD_WLAN_DEVICE` is intentionally left unset, so AOSP's `libwifi-hal`
  uses its fallback implementation (only its `DriverTool` and driver helpers
  are used, which are no-ops for a built-in driver).
- `WIFI_HAL_INTERFACE_COMBINATIONS := {{{STA}, 1}}`: the legacy HAL only
  describes the fixed `wlan0` interface and cannot create virtual interfaces,
  so only a single STA interface is advertised.
- `wifi.interface=wlan0` and `wifi.direct.interface=p2p-dev-wlan0` are set in
  the product vendor properties.
