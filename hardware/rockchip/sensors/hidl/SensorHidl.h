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

#include "Sensor.h"

#include <android/hardware/sensors/1.0/types.h>
#include <android/hardware/sensors/2.1/types.h>

#include <vector>

#include <rockchip/sensors/IioSensor.h>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace implementation {
namespace rockchip {

// A continuous sensor of the HIDL 2.1 HAL backed by one IIO channel.  It
// plugs into the AOSP shared Sensors base (android.hardware.sensors@2.X-
// shared-impl) which provides the event and wake lock message queues.
class RockchipSensor : public V2_X::implementation::Sensor {
  public:
    RockchipSensor(int32_t sensorHandle,
                   V2_X::implementation::ISensorsEventCallback* callback,
                   ::rockchip::sensors::IioChannelKind kind);
    bool valid() const { return mChannel != nullptr; }

  protected:
    std::vector<Event> readEvents() override;

  private:
    const ::rockchip::sensors::IioChannel* mChannel;
};

}  // namespace rockchip
}  // namespace implementation
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
