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

#include "Health.h"

#include <dirent.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/strings.h>

namespace aidl::android::hardware::health::impl::rockchip {

namespace {

constexpr const char* kPowerSupplyPath = "/sys/class/power_supply";

// Read the power supply type of a /sys/class/power_supply entry ("Battery",
// "USB", "Mains", ...).  The type is what BatteryMonitor uses to decide if an
// entry is the battery or a charger.
std::string ReadPowerSupplyType(const std::string& name) {
    std::string type;
    if (!::android::base::ReadFileToString(std::string(kPowerSupplyPath) + "/" + name + "/type",
                                            &type)) {
        return {};
    }
    return ::android::base::Trim(type);
}

// Return the path of the first power supply R_OK for @property.  @battery
// selects battery (true) or charger (false) supplies.
std::string FindPowerSupplyPath(bool battery, const char* property) {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(kPowerSupplyPath), closedir);
    if (dir == nullptr) {
        LOG(WARNING) << "Cannot open " << kPowerSupplyPath << ": " << strerror(errno);
        return {};
    }

    struct dirent* entry;
    while ((entry = readdir(dir.get())) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;

        const std::string type = ReadPowerSupplyType(entry->d_name);
        if (type.empty()) continue;
        if ((type == "Battery") != battery) continue;

        std::string path = std::string(kPowerSupplyPath) + "/" + entry->d_name + "/" + property;
        if (access(path.c_str(), R_OK) == 0) return path;
    }
    return {};
}

}  // namespace

void InitRockchipHealthdConfig(struct healthd_config* config) {
    // BatteryMonitor reads every battery property from a file below the
    // battery's own power_supply directory and only fills the paths that are
    // empty.  The fuel gauge (CW2015) reports capacity, status, voltage and
    // current but has no temperature node; the charger's NTC does.  When the
    // battery has no temperature of its own, point the config at the first
    // charger that has one.
    if (FindPowerSupplyPath(/* battery */ true, "temp").empty()) {
        std::string charger_temp = FindPowerSupplyPath(/* battery */ false, "temp");
        if (!charger_temp.empty()) {
            LOG(INFO) << "Battery has no temperature, using " << charger_temp;
            config->batteryTemperaturePath = ::android::String8(charger_temp.c_str());
        }
    }

    // The CW2015's charge_counter property counts charger attach events, not
    // charge (see cw2015_battery.c); the gauge exports the remaining charge as
    // charge_now.  HealthInfo.batteryChargeCounterUah is the remaining capacity
    // in uAh, so read charge_now when the battery has it.
    std::string charge_now = FindPowerSupplyPath(/* battery */ true, "charge_now");
    if (!charge_now.empty()) {
        LOG(INFO) << "Using " << charge_now << " as the battery charge counter";
        config->batteryChargeCounterPath = ::android::String8(charge_now.c_str());
    }
}

Health::Health(std::string_view instance_name, std::unique_ptr<struct healthd_config>&& config)
    : ::aidl::android::hardware::health::Health(instance_name, std::move(config)),
      charger_status_path_(FindPowerSupplyPath(/* battery */ false, "status")) {}

void Health::UpdateHealthInfo(HealthInfo* health_info) {
    // The fuel gauge derives its status from whether a supplier is online
    // (power_supply_am_i_supplied()) and only reports FULL at 100%.  The
    // charger's own state machine knows about termination and pause, so when
    // a charger is online let it refine the status reported by the gauge.
    if (!health_info->chargerUsbOnline && !health_info->chargerAcOnline &&
        !health_info->chargerWirelessOnline && !health_info->chargerDockOnline) {
        return;
    }
    if (charger_status_path_.empty()) return;

    std::string status;
    if (!::android::base::ReadFileToString(charger_status_path_, &status)) return;
    status = ::android::base::Trim(status);

    if (status == "Full") {
        health_info->batteryStatus = BatteryStatus::FULL;
    } else if (status == "Not charging") {
        health_info->batteryStatus = BatteryStatus::NOT_CHARGING;
    }
}

}  // namespace aidl::android::hardware::health::impl::rockchip
