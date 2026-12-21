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

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include <health-impl/Health.h>

namespace aidl::android::hardware::health::impl::rockchip {

// AOSP's Health (BatteryMonitor over /sys/class/power_supply) with the
// Rockchip board specifics applied.  The battery and charger information is
// read from the kernel's power_supply class, so no ioctl or private sysfs
// node is needed.
class Health : public ::aidl::android::hardware::health::Health {
  public:
    Health(std::string_view instance_name, std::unique_ptr<struct healthd_config>&& config);

  protected:
    // Called by Health::getHealthInfo() before returning HealthInfo.
    void UpdateHealthInfo(HealthInfo* health_info) override;

  private:
    std::string charger_status_path_;
};

// Adjust the healthd_config before the Health instance is constructed.
// BatteryMonitor discovers the battery's power_supply on its own, but it only
// looks for properties below that battery directory; a charger-provided
// temperature has to be given to it through the config.
void InitRockchipHealthdConfig(struct healthd_config* config);

}  // namespace aidl::android::hardware::health::impl::rockchip
