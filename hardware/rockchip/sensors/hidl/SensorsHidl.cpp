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

#include "SensorsHidl.h"

#include <android-base/logging.h>
#include <fmq/MessageQueue.h>

#include <memory>
#include <vector>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace implementation {
namespace rockchip {

namespace {

constexpr int32_t kAccelerometerHandle = 1;
constexpr int32_t kGyroscopeHandle = 2;

}  // namespace

SensorsV2_1::SensorsV2_1() {
    // The shared AOSP Sensors base registers its example sensors in its
    // constructor; discard them and register the board's real IIO sensors.
    mSensors.clear();
    mNextHandle = 1;

    auto accel = std::make_shared<RockchipSensor>(
            kAccelerometerHandle, this, ::rockchip::sensors::IioChannelKind::kAccelerometer);
    if (accel->valid()) {
        LOG(INFO) << "Exposing " << accel->getSensorInfo().name.c_str();
        mSensors[kAccelerometerHandle] = accel;
    } else {
        LOG(ERROR) << "No accelerometer found in the IIO class";
    }

    auto gyro = std::make_shared<RockchipSensor>(
            kGyroscopeHandle, this, ::rockchip::sensors::IioChannelKind::kGyroscope);
    if (gyro->valid()) {
        LOG(INFO) << "Exposing " << gyro->getSensorInfo().name.c_str();
        mSensors[kGyroscopeHandle] = gyro;
    } else {
        LOG(ERROR) << "No gyroscope found in the IIO class";
    }
}

void SensorsV2_1::postEvents(const std::vector<V2_1::Event>& events, bool wakeup) {
    if (events.empty()) {
        return;
    }
    SensorsBase::postEvents(events, wakeup);
}

Return<void> SensorsV2_1::getSensorsList_2_1(ISensors::getSensorsList_2_1_cb _hidl_cb) {
    std::vector<SensorInfo> sensors;
    for (const auto& sensor : mSensors) {
        sensors.push_back(sensor.second->getSensorInfo());
    }
    _hidl_cb(sensors);
    return Void();
}

Return<void> SensorsV2_1::getSensorsList(V2_0::ISensors::getSensorsList_cb _hidl_cb) {
    std::vector<V1_0::SensorInfo> sensors;
    for (const auto& sensor : mSensors) {
        sensors.push_back(convertToOldSensorInfo(sensor.second->getSensorInfo()));
    }
    _hidl_cb(sensors);
    return Void();
}

Return<Result> SensorsV2_1::initialize_2_1(
        const ::android::hardware::MQDescriptorSync<V2_1::Event>& eventQueueDescriptor,
        const ::android::hardware::MQDescriptorSync<uint32_t>& wakeLockDescriptor,
        const sp<V2_1::ISensorsCallback>& sensorsCallback) {
    using EventMessageQueue = MessageQueue<V2_1::Event, kSynchronizedReadWrite>;

    auto eventQueue = std::make_unique<EventMessageQueue>(
            eventQueueDescriptor, true /* resetPointers */);
    std::unique_ptr<EventMessageQueueWrapperBase> wrapper =
            std::make_unique<EventMessageQueueWrapperV2_1>(eventQueue);
    mCallbackWrapper = new ISensorsCallbackWrapper(sensorsCallback);
    return initializeBase(wrapper, wakeLockDescriptor, mCallbackWrapper);
}

Return<Result> SensorsV2_1::injectSensorData_2_1(const V2_1::Event& event) {
    return injectSensorData(convertToOldEvent(event));
}

}  // namespace rockchip
}  // namespace implementation
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
