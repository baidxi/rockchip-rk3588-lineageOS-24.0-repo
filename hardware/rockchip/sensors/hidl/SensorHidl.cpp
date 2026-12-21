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

#include "SensorHidl.h"

#include <utils/SystemClock.h>

#include <cmath>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace implementation {
namespace rockchip {

namespace {

constexpr int32_t kMinDelayUs = 10 * 1000;         // 100 Hz
constexpr int32_t kMaxDelayUs = 10 * 1000 * 1000;  // 0.1 Hz

}  // namespace

RockchipSensor::RockchipSensor(int32_t sensorHandle,
                               V2_X::implementation::ISensorsEventCallback* callback,
                               ::rockchip::sensors::IioChannelKind kind)
    : V2_X::implementation::Sensor(callback),
      mChannel(::rockchip::sensors::GetIioChannel(kind)) {
    using ::rockchip::sensors::IioChannelKind;

    mSensorInfo.sensorHandle = sensorHandle;
    mSensorInfo.version = 1;
    mSensorInfo.typeAsString = "";
    mSensorInfo.minDelay = kMinDelayUs;
    mSensorInfo.maxDelay = kMaxDelayUs;
    mSensorInfo.fifoReservedEventCount = 0;
    mSensorInfo.fifoMaxEventCount = 0;
    mSensorInfo.requiredPermission = "";
    mSensorInfo.flags =
            static_cast<uint32_t>(::android::hardware::sensors::V1_0::SensorFlagBits::CONTINUOUS_MODE);
    mSensorInfo.resolution = mChannel != nullptr ? mChannel->scale() : 0.0f;

    if (kind == IioChannelKind::kAccelerometer) {
        const bool is_mma7660 = mChannel != nullptr && mChannel->device_name() == "mma7660";
        mSensorInfo.name = is_mma7660 ? "MMA7660 Accelerometer" : "MPU6500 Accelerometer";
        mSensorInfo.vendor = is_mma7660 ? "Freescale" : "InvenSense";
        mSensorInfo.type = SensorType::ACCELEROMETER;
        // MPU6500 default full scale is +/-2g, MMA7660 is +/-1.5g.
        mSensorInfo.maxRange = is_mma7660 ? 14.709975f : 2.0f * 9.80665f;
        mSensorInfo.power = is_mma7660 ? 0.047f : 0.5f;
    } else {
        mSensorInfo.name = "MPU6500 Gyroscope";
        mSensorInfo.vendor = "InvenSense";
        mSensorInfo.type = SensorType::GYROSCOPE;
        // MPU6500 default full scale is +/-250 deg/s.
        mSensorInfo.maxRange = 250.0f * 3.14159265f / 180.0f;
        mSensorInfo.power = 3.6f;
    }
}

std::vector<RockchipSensor::Event> RockchipSensor::readEvents() {
    std::vector<Event> events;
    if (mChannel == nullptr) {
        return events;
    }

    ::rockchip::sensors::IioVec3 value;
    if (!mChannel->Read(&value)) {
        return events;
    }
    value = ::rockchip::sensors::ApplyBoardOrientation(mChannel->kind(),
                                                       mChannel->device_name(), value);

    Event event{};
    event.timestamp = ::android::elapsedRealtimeNano();
    event.sensorHandle = mSensorInfo.sensorHandle;
    event.sensorType = mSensorInfo.type;
    event.u.vec3.x = value.x;
    event.u.vec3.y = value.y;
    event.u.vec3.z = value.z;
    event.u.vec3.status = ::android::hardware::sensors::V1_0::SensorStatus::ACCURACY_HIGH;

    events.push_back(event);
    return events;
}

}  // namespace rockchip
}  // namespace implementation
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
