/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Minimal vendor legacy WiFi HAL for the mainline brcmfmac driver (AP6275P /
// BCM43752 on the Fily 8 Pro).
//
// The AIDL IWifi service (hardware/rockchip/wifi/aidl) gets its wifi_hal_fn
// table from init_wifi_vendor_hal_func_table() below.  On this platform the
// kernel driver (brcmfmac, built in) is always probed and only creates the
// wlan0 netdev; all actual 802.11 operations are performed by wificond and
// wpa_supplicant over nl80211.  The calls the framework needs from the legacy
// HAL are therefore limited to describing the chip, the driver and the
// existing interface, plus the event loop teardown handshake.

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <dirent.h>
#include <net/if.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <hardware_legacy/wifi_hal.h>

// These two structs are the opaque wifi_info / wifi_interface_info of
// hardware_legacy/wifi_hal.h.
struct wifi_interface_info {
    wifi_info* parent;
    char name[IFNAMSIZ];
};

struct wifi_info {
    std::mutex lock;
    std::condition_variable event_cv;
    bool cleanup_requested = false;
    wifi_cleaned_up_handler cleanup_handler = nullptr;
    // Handles are cached per name and never freed while the process lives, so
    // a handle returned to the framework stays valid across refreshes.
    std::map<std::string, std::unique_ptr<wifi_interface_info>> known_ifaces;
    std::vector<wifi_interface_handle> iface_handles;
};

namespace {

// The board describes its WiFi hardware through vendor properties so that the
// same HAL binary serves boards with different WiFi chips/drivers.  The
// defaults are the AP6275P (BCM43752) / mainline brcmfmac of the Fily 8 Pro;
// the product makefile sets them explicitly.
constexpr const char kPropPrimaryIfaceName[] = "vendor.wifi.primary_iface";
constexpr const char kPropDriverVersion[] = "vendor.wifi.driver_version";
constexpr const char kPropFirmwareVersion[] = "vendor.wifi.firmware_version";
constexpr const char kDefaultPrimaryIfaceName[] = "wlan0";
constexpr const char kDefaultDriverVersion[] = "brcmfmac";
constexpr const char kDefaultFirmwareVersion[] = "BCM43752/2 (AP6275P)";
constexpr int kWaitDriverReadyRetries = 100;  // 10 s at 100 ms intervals.

// Read once: these properties are set at boot and never change.
const std::string& PrimaryIfaceName() {
    static const std::string value =
            android::base::GetProperty(kPropPrimaryIfaceName, kDefaultPrimaryIfaceName);
    return value;
}

const std::string& DriverVersion() {
    static const std::string value =
            android::base::GetProperty(kPropDriverVersion, kDefaultDriverVersion);
    return value;
}

const std::string& FirmwareVersion() {
    static const std::string value =
            android::base::GetProperty(kPropFirmwareVersion, kDefaultFirmwareVersion);
    return value;
}
constexpr useconds_t kWaitDriverReadySleepUs = 100 * 1000;

wifi_info* GetWifiInfo() {
    static wifi_info* info = new wifi_info();
    return info;
}

bool IsWirelessNetdev(const char* name) {
    const std::string phy_path = std::string("/sys/class/net/") + name + "/phy80211";
    struct stat st;
    return stat(phy_path.c_str(), &st) == 0;
}

std::vector<std::string> FindWlanIfaces() {
    std::vector<std::string> names;
    DIR* dir = opendir("/sys/class/net");
    if (!dir) {
        PLOG(ERROR) << "Failed to list /sys/class/net";
        return names;
    }
    while (struct dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        // P2P management devices (p2p-dev-wlan0) have no netdev of their own.
        if (strncmp(entry->d_name, "p2p-dev-", strlen("p2p-dev-")) == 0) continue;
        if (!IsWirelessNetdev(entry->d_name)) continue;
        names.emplace_back(entry->d_name);
    }
    closedir(dir);
    std::sort(names.begin(), names.end());
    return names;
}

void RefreshIfacesLocked(wifi_info* info) {
    info->iface_handles.clear();
    for (const std::string& name : FindWlanIfaces()) {
        auto it = info->known_ifaces.find(name);
        if (it == info->known_ifaces.end()) {
            auto iface = std::make_unique<wifi_interface_info>();
            iface->parent = info;
            std::snprintf(iface->name, sizeof(iface->name), "%s", name.c_str());
            it = info->known_ifaces.emplace(name, std::move(iface)).first;
        }
        info->iface_handles.push_back(it->second.get());
    }
}

wifi_error WifiInitialize(wifi_handle* handle) {
    if (!handle) return WIFI_ERROR_INVALID_ARGS;
    wifi_info* info = GetWifiInfo();
    {
        std::lock_guard<std::mutex> lock(info->lock);
        info->cleanup_requested = false;
        info->cleanup_handler = nullptr;
        RefreshIfacesLocked(info);
        LOG(INFO) << "wifi_initialize: found " << info->iface_handles.size()
                  << " wireless interface(s)";
    }
    *handle = info;
    return WIFI_SUCCESS;
}

wifi_error WifiWaitForDriverReady() {
    for (int i = 0; i < kWaitDriverReadyRetries; i++) {
        if (if_nametoindex(PrimaryIfaceName().c_str()) != 0 || !FindWlanIfaces().empty()) {
            return WIFI_SUCCESS;
        }
        usleep(kWaitDriverReadySleepUs);
    }
    LOG(ERROR) << "wifi_wait_for_driver_ready: no wireless interface after "
               << (kWaitDriverReadyRetries * kWaitDriverReadySleepUs) / 1000000 << " s";
    return WIFI_ERROR_TIMED_OUT;
}

void WifiCleanup(wifi_handle handle, wifi_cleaned_up_handler handler) {
    wifi_info* info = reinterpret_cast<wifi_info*>(handle);
    if (!info) {
        if (handler) handler(handle);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(info->lock);
        info->cleanup_handler = handler;
        info->cleanup_requested = true;
    }
    info->event_cv.notify_all();
}

void WifiEventLoop(wifi_handle handle) {
    wifi_info* info = reinterpret_cast<wifi_info*>(handle);
    if (!info) return;
    wifi_cleaned_up_handler handler = nullptr;
    {
        std::unique_lock<std::mutex> lock(info->lock);
        info->event_cv.wait(lock, [info] { return info->cleanup_requested; });
        info->cleanup_requested = false;
        handler = info->cleanup_handler;
        info->cleanup_handler = nullptr;
    }
    LOG(INFO) << "wifi_event_loop: stopping";
    // Call the cleaned-up handler from the event loop thread, as the
    // WifiLegacyHal::runEventLoop() wrapper expects the loop to return right
    // afterwards.
    if (handler) handler(handle);
}

// Feature set advertised to the framework: basic STA on 2.4 and 5 GHz.
// Everything else (P2P, AP, offloads, ...) stays unsupported; the framework
// then falls back to the paths that do not need vendor commands.
feature_set GetFeatureSet() {
    return WIFI_FEATURE_INFRA | WIFI_FEATURE_INFRA_5G;
}

wifi_error WifiGetSupportedFeatureSet(wifi_interface_handle /*iface*/, feature_set* set) {
    if (!set) return WIFI_ERROR_INVALID_ARGS;
    *set = GetFeatureSet();
    return WIFI_SUCCESS;
}

wifi_error WifiGetChipFeatureSet(wifi_handle /*handle*/, feature_set* set) {
    if (!set) return WIFI_ERROR_INVALID_ARGS;
    // No chip-global feature (RTT, SAR, MLO SAP, ...) is supported.
    *set = 0;
    return WIFI_SUCCESS;
}

wifi_error WifiGetConcurrencyMatrix(wifi_interface_handle /*iface*/, int set_size_max,
                                    feature_set set[], int* set_size) {
    if (!set || !set_size || set_size_max < 1) return WIFI_ERROR_INVALID_ARGS;
    set[0] = GetFeatureSet();
    *set_size = 1;
    return WIFI_SUCCESS;
}

wifi_error WifiGetIfaces(wifi_handle handle, int* num_ifaces, wifi_interface_handle** ifaces) {
    if (!handle || !num_ifaces || !ifaces) return WIFI_ERROR_INVALID_ARGS;
    wifi_info* info = reinterpret_cast<wifi_info*>(handle);
    std::lock_guard<std::mutex> lock(info->lock);
    RefreshIfacesLocked(info);
    *num_ifaces = static_cast<int>(info->iface_handles.size());
    *ifaces = info->iface_handles.empty() ? nullptr : info->iface_handles.data();
    return WIFI_SUCCESS;
}

wifi_error WifiGetIfaceName(wifi_interface_handle iface, char* name, size_t size) {
    if (!iface || !name || size == 0) return WIFI_ERROR_INVALID_ARGS;
    std::snprintf(name, size, "%s", iface->name);
    return WIFI_SUCCESS;
}

wifi_error WifiGetSupportedIfaceName(wifi_handle /*handle*/, u32 iface_type, char* name,
                                     size_t len) {
    if (!name || len == 0) return WIFI_ERROR_INVALID_ARGS;
    if (iface_type != WIFI_INTERFACE_TYPE_STA) return WIFI_ERROR_NOT_SUPPORTED;
    // The driver creates the primary STA interface named by the board.
    std::snprintf(name, len, "%s", PrimaryIfaceName().c_str());
    return WIFI_SUCCESS;
}

wifi_error WifiGetDriverVersion(wifi_interface_handle /*iface*/, char* buffer, int buffer_size) {
    if (!buffer || buffer_size <= 0) return WIFI_ERROR_INVALID_ARGS;
    std::snprintf(buffer, buffer_size, "%s", DriverVersion().c_str());
    return WIFI_SUCCESS;
}

wifi_error WifiGetFirmwareVersion(wifi_interface_handle /*iface*/, char* buffer,
                                  int buffer_size) {
    if (!buffer || buffer_size <= 0) return WIFI_ERROR_INVALID_ARGS;
    std::snprintf(buffer, buffer_size, "%s", FirmwareVersion().c_str());
    return WIFI_SUCCESS;
}

wifi_error WifiSetCountryCode(wifi_interface_handle /*iface*/, const char* /*code*/) {
    // The regulatory domain is applied by wpa_supplicant/wificond through
    // nl80211; accept the framework request without doing anything here.
    return WIFI_SUCCESS;
}

void WifiGetErrorInfo(wifi_error err, const char** msg) {
    if (!msg) return;
    switch (err) {
        case WIFI_SUCCESS:
            *msg = "success";
            break;
        case WIFI_ERROR_NOT_SUPPORTED:
            *msg = "not supported";
            break;
        case WIFI_ERROR_INVALID_ARGS:
            *msg = "invalid arguments";
            break;
        case WIFI_ERROR_NOT_AVAILABLE:
            *msg = "not available";
            break;
        case WIFI_ERROR_TIMED_OUT:
            *msg = "timed out";
            break;
        default:
            *msg = "unknown error";
            break;
    }
}

wifi_error WifiEarlyInitialize() {
    return WIFI_SUCCESS;
}

}  // namespace

extern "C" wifi_error init_wifi_vendor_hal_func_table(wifi_hal_fn* fn) {
    if (!fn) return WIFI_ERROR_INVALID_ARGS;

    // All remaining entries stay at the stubs installed by
    // initHalFuncTableWithStubs() (they return WIFI_ERROR_NOT_SUPPORTED).
    fn->wifi_initialize = WifiInitialize;
    fn->wifi_wait_for_driver_ready = WifiWaitForDriverReady;
    fn->wifi_cleanup = WifiCleanup;
    fn->wifi_event_loop = WifiEventLoop;
    fn->wifi_get_error_info = WifiGetErrorInfo;
    fn->wifi_get_supported_feature_set = WifiGetSupportedFeatureSet;
    fn->wifi_get_chip_feature_set = WifiGetChipFeatureSet;
    fn->wifi_get_concurrency_matrix = WifiGetConcurrencyMatrix;
    fn->wifi_get_ifaces = WifiGetIfaces;
    fn->wifi_get_iface_name = WifiGetIfaceName;
    fn->wifi_get_supported_iface_name = WifiGetSupportedIfaceName;
    fn->wifi_get_driver_version = WifiGetDriverVersion;
    fn->wifi_get_firmware_version = WifiGetFirmwareVersion;
    fn->wifi_set_country_code = WifiSetCountryCode;
    fn->wifi_early_initialize = WifiEarlyInitialize;

    return WIFI_SUCCESS;
}
