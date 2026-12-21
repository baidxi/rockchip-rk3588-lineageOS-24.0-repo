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

#include "Sensor.h"

#include <android-base/logging.h>
#include <utils/SystemClock.h>

#include <chrono>
#include <utility>

namespace aidl::android::hardware::sensors::rockchip {

Sensor::Sensor(int32_t sensorHandle, const SensorInfo& info,
               const ::rockchip::sensors::IioChannel* channel, ISensorsEventCallback* callback)
    : mIsEnabled(false),
      mMode(OperationMode::NORMAL),
      mSamplingPeriodNs(static_cast<int64_t>(info.minDelayUs) * 1000),
      mLastSampleTimeNs(0),
      mSensorInfo(info),
      mChannel(channel),
      mCallback(callback),
      mStopThread(false) {
    mSensorInfo.sensorHandle = sensorHandle;
    mRunThread = std::thread([this] { run(); });
}

Sensor::~Sensor() {
    {
        std::unique_lock<std::mutex> lock(mRunMutex);
        mStopThread = true;
        mIsEnabled = false;
    }
    mWaitCV.notify_all();
    if (mRunThread.joinable()) {
        mRunThread.join();
    }
}

void Sensor::batch(int64_t samplingPeriodNs) {
    const int64_t minPeriod = static_cast<int64_t>(mSensorInfo.minDelayUs) * 1000;
    const int64_t maxPeriod = static_cast<int64_t>(mSensorInfo.maxDelayUs) * 1000;

    if (samplingPeriodNs < minPeriod) {
        samplingPeriodNs = minPeriod;
    } else if (samplingPeriodNs > maxPeriod) {
        samplingPeriodNs = maxPeriod;
    }
    if (samplingPeriodNs <= 0) {
        samplingPeriodNs = minPeriod;
    }

    std::unique_lock<std::mutex> lock(mRunMutex);
    if (mSamplingPeriodNs != samplingPeriodNs) {
        mSamplingPeriodNs = samplingPeriodNs;
        mWaitCV.notify_all();
    }
}

void Sensor::activate(bool enable) {
    std::unique_lock<std::mutex> lock(mRunMutex);
    if (mIsEnabled != enable) {
        mIsEnabled = enable;
        if (enable) {
            mLastSampleTimeNs = 0;
        }
        mWaitCV.notify_all();
    }
}

ndk::ScopedAStatus Sensor::flush() {
    if (!mIsEnabled ||
        (mSensorInfo.flags & SensorInfo::SENSOR_FLAG_BITS_ONE_SHOT_MODE)) {
        return ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(ISensors::ERROR_BAD_VALUE));
    }

    Event ev;
    ev.sensorHandle = mSensorInfo.sensorHandle;
    ev.sensorType = SensorType::META_DATA;
    EventPayload::MetaData meta = {
            .what = MetaDataEventType::META_DATA_FLUSH_COMPLETE,
    };
    ev.payload.set<EventPayload::Tag::meta>(meta);
    mCallback->postEvents(std::vector<Event>{ev}, isWakeUpSensor());

    return ndk::ScopedAStatus::ok();
}

void Sensor::setOperationMode(OperationMode mode) {
    {
        std::unique_lock<std::mutex> lock(mRunMutex);
        if (mMode == mode) {
            return;
        }
        mMode = mode;
    }
    mWaitCV.notify_all();
}

bool Sensor::supportsDataInjection() const {
    return (mSensorInfo.flags & SensorInfo::SENSOR_FLAG_BITS_DATA_INJECTION) != 0;
}

ndk::ScopedAStatus Sensor::injectEvent(const Event& event) {
    if (event.sensorType == SensorType::ADDITIONAL_INFO) {
        // In OperationMode::NORMAL this carries operation environment data.
        return ndk::ScopedAStatus::ok();
    }

    if (!supportsDataInjection()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    if (mMode == OperationMode::DATA_INJECTION) {
        mCallback->postEvents(std::vector<Event>{event}, isWakeUpSensor());
        return ndk::ScopedAStatus::ok();
    }

    return ndk::ScopedAStatus::fromServiceSpecificError(
            static_cast<int32_t>(ISensors::ERROR_BAD_VALUE));
}

bool Sensor::isWakeUpSensor() const {
    return (mSensorInfo.flags & SensorInfo::SENSOR_FLAG_BITS_WAKE_UP) != 0;
}

void Sensor::run() {
    std::unique_lock<std::mutex> runLock(mRunMutex);
    while (!mStopThread) {
        if (!mIsEnabled || mMode != OperationMode::NORMAL) {
            mWaitCV.wait(runLock, [&] {
                return (mIsEnabled && mMode == OperationMode::NORMAL) || mStopThread;
            });
            continue;
        }

        const int64_t now = ::android::elapsedRealtimeNano();
        const int64_t nextSampleTime = mLastSampleTimeNs + mSamplingPeriodNs;
        if (mLastSampleTimeNs == 0 || now >= nextSampleTime) {
            mLastSampleTimeNs = now;
            runLock.unlock();
            std::vector<Event> events = readEvents();
            if (!events.empty()) {
                mCallback->postEvents(events, isWakeUpSensor());
            }
            runLock.lock();
            continue;
        }

        mWaitCV.wait_for(runLock, std::chrono::nanoseconds(nextSampleTime - now));
    }
}

std::vector<Sensor::Event> Sensor::readEvents() {
    std::vector<Event> events;
    if (mChannel == nullptr) {
        return events;
    }

    Event event{};
    event.sensorHandle = mSensorInfo.sensorHandle;
    event.sensorType = mSensorInfo.type;

    if (mSensorInfo.type == SensorType::LIGHT) {
        int raw[3];
        if (!mChannel->ReadRaw(raw)) {
            return events;
        }

        event.timestamp = ::android::elapsedRealtimeNano();
        event.payload.set<EventPayload::Tag::scalar>(
                static_cast<float>(raw[0]) * kLightLuxPerCount);
        events.push_back(std::move(event));
        return events;
    }

    ::rockchip::sensors::IioVec3 value;
    if (!mChannel->Read(&value)) {
        return events;
    }
    value = ::rockchip::sensors::ApplyBoardOrientation(mChannel->kind(),
                                                       mChannel->device_name(), value);

    event.timestamp = ::android::elapsedRealtimeNano();

    EventPayload::Vec3 vec3;
    vec3.x = value.x;
    vec3.y = value.y;
    vec3.z = value.z;
    // The magnetometer is reported as it comes out of the chip, without the
    // offset calibration a compass needs.
    vec3.status = mSensorInfo.type == SensorType::MAGNETIC_FIELD
            ? SensorStatus::ACCURACY_MEDIUM
            : SensorStatus::ACCURACY_HIGH;
    event.payload.set<EventPayload::Tag::vec3>(vec3);

    events.push_back(std::move(event));
    return events;
}

}  // namespace aidl::android::hardware::sensors::rockchip
