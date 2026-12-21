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

#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/sensors/BnSensors.h>
#include <aidl/android/hardware/sensors/ISensorsCallback.h>

#include <fmq/AidlMessageQueue.h>
#include <fmq/EventFlag.h>

#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "Sensor.h"

namespace aidl::android::hardware::sensors::rockchip {

using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;

// The AIDL sensors HAL of the Rockchip boards.  It registers the MPU6500
// accelerometer and gyroscope (and the MMA7660 as accelerometer fallback),
// the AK8963 magnetometer and the EM30918 ambient light sensor as
// ISensors/default, following the framework-facing implementation in
// hardware/interfaces/sensors/aidl/default.
class Sensors : public BnSensors, public ISensorsEventCallback {
  public:
    Sensors();
    ~Sensors() override;

    ndk::ScopedAStatus activate(int32_t in_sensorHandle, bool in_enabled) override;
    ndk::ScopedAStatus batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                             int64_t in_maxReportLatencyNs) override;
    ndk::ScopedAStatus configDirectReport(int32_t in_sensorHandle, int32_t in_channelHandle,
                                          ISensors::RateLevel in_rate,
                                          int32_t* _aidl_return) override;
    ndk::ScopedAStatus flush(int32_t in_sensorHandle) override;
    ndk::ScopedAStatus getSensorsList(std::vector<SensorInfo>* _aidl_return) override;
    ndk::ScopedAStatus initialize(
            const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
            const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
            const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) override;
    ndk::ScopedAStatus injectSensorData(const Event& in_event) override;
    ndk::ScopedAStatus registerDirectChannel(const ISensors::SharedMemInfo& in_mem,
                                             int32_t* _aidl_return) override;
    ndk::ScopedAStatus setOperationMode(ISensors::OperationMode in_mode) override;
    ndk::ScopedAStatus unregisterDirectChannel(int32_t in_channelHandle) override;

    void postEvents(const std::vector<Event>& events, bool wakeup) override;

  private:
    void deleteEventFlagLocked();

    std::unique_ptr<::android::AidlMessageQueue<Event, SynchronizedReadWrite>> mEventQueue;
    std::unique_ptr<::android::AidlMessageQueue<int32_t, SynchronizedReadWrite>> mWakeLockQueue;
    ::android::hardware::EventFlag* mEventQueueFlag = nullptr;
    std::shared_ptr<ISensorsCallback> mCallback;
    std::map<int32_t, std::shared_ptr<Sensor>> mSensors;
    std::mutex mWriteLock;
};

}  // namespace aidl::android::hardware::sensors::rockchip
