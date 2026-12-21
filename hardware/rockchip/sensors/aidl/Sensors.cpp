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

#include "Sensors.h"

#include <android-base/logging.h>

#include <rockchip/sensors/IioSensor.h>

namespace aidl::android::hardware::sensors::rockchip {

namespace {

constexpr int32_t kAccelerometerHandle = 1;
constexpr int32_t kGyroscopeHandle = 2;
constexpr int32_t kMagnetometerHandle = 3;
constexpr int32_t kLightHandle = 4;
constexpr int32_t kMinDelayUs = 10 * 1000;            // 100 Hz
constexpr int32_t kMaxDelayUs = 10 * 1000 * 1000;     // 0.1 Hz
// Every axis read of the magnetometer is a conversion of its own in the
// ak8975 driver, so a sample is three of them.
constexpr int32_t kMagnetometerMinDelayUs = 50 * 1000;  // 20 Hz
constexpr int32_t kLightMinDelayUs = 200 * 1000;        // 5 Hz
constexpr const char* kMma7660 = "mma7660";

SensorInfo MakeAccelerometerInfo(int32_t handle,
                                 const ::rockchip::sensors::IioChannel& channel) {
    const bool is_mma7660 = channel.device_name() == kMma7660;

    SensorInfo info;
    info.sensorHandle = handle;
    info.name = is_mma7660 ? "MMA7660 Accelerometer" : "MPU6500 Accelerometer";
    info.vendor = is_mma7660 ? "Freescale" : "InvenSense";
    info.version = 1;
    info.type = SensorType::ACCELEROMETER;
    info.typeAsString = "";
    // MPU6500 default full scale is +/-2g, MMA7660 is +/-1.5g.
    info.maxRange = is_mma7660 ? 14.709975f : 2.0f * 9.80665f;
    info.resolution = channel.scale();
    info.power = is_mma7660 ? 0.047f : 0.5f;
    info.minDelayUs = kMinDelayUs;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelayUs = kMaxDelayUs;
    info.flags = SensorInfo::SENSOR_FLAG_BITS_CONTINUOUS_MODE;
    return info;
}

SensorInfo MakeGyroscopeInfo(int32_t handle,
                             const ::rockchip::sensors::IioChannel& channel) {
    SensorInfo info;
    info.sensorHandle = handle;
    info.name = "MPU6500 Gyroscope";
    info.vendor = "InvenSense";
    info.version = 1;
    info.type = SensorType::GYROSCOPE;
    info.typeAsString = "";
    // MPU6500 default full scale is +/-250 deg/s.
    info.maxRange = 250.0f * 3.14159265f / 180.0f;
    info.resolution = channel.scale();
    info.power = 3.6f;
    info.minDelayUs = kMinDelayUs;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelayUs = kMaxDelayUs;
    info.flags = SensorInfo::SENSOR_FLAG_BITS_CONTINUOUS_MODE;
    return info;
}

SensorInfo MakeMagnetometerInfo(int32_t handle,
                                const ::rockchip::sensors::IioChannel& channel) {
    SensorInfo info;
    info.sensorHandle = handle;
    info.name = "AK8963 Magnetometer";
    info.vendor = "Asahi Kasei";
    info.version = 1;
    info.type = SensorType::MAGNETIC_FIELD;
    info.typeAsString = "";
    // The 14-bit output of the AK8963 covers +/-4912 uT.
    info.maxRange = 4912.0f;
    info.resolution = channel.scale();
    info.power = 0.9f;
    info.minDelayUs = kMagnetometerMinDelayUs;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelayUs = kMaxDelayUs;
    info.flags = SensorInfo::SENSOR_FLAG_BITS_CONTINUOUS_MODE;
    return info;
}

SensorInfo MakeLightInfo(int32_t handle) {
    SensorInfo info;
    info.sensorHandle = handle;
    info.name = "EM30918 Light Sensor";
    info.vendor = "Epticore";
    info.version = 1;
    info.type = SensorType::LIGHT;
    info.typeAsString = "";
    // The 12-bit result of the EM30918.
    info.maxRange = 4095.0f * kLightLuxPerCount;
    info.resolution = kLightLuxPerCount;
    // In milliamperes, like the other sensors: the sibling EM30713 draws
    // 95 uA with its proximity part off.
    info.power = 0.095f;
    info.minDelayUs = kLightMinDelayUs;
    info.fifoReservedEventCount = 0;
    info.fifoMaxEventCount = 0;
    info.requiredPermission = "";
    info.maxDelayUs = kMaxDelayUs;
    info.flags = SensorInfo::SENSOR_FLAG_BITS_CONTINUOUS_MODE;
    return info;
}

}  // namespace

Sensors::Sensors() {
    if (const auto* accel = ::rockchip::sensors::GetIioChannel(
                ::rockchip::sensors::IioChannelKind::kAccelerometer);
        accel != nullptr) {
        const SensorInfo info = MakeAccelerometerInfo(kAccelerometerHandle, *accel);
        LOG(INFO) << "Exposing " << info.name << " from " << accel->device_path();
        mSensors[kAccelerometerHandle] = std::make_shared<Sensor>(
                kAccelerometerHandle, info, accel, this);
    } else {
        LOG(ERROR) << "No accelerometer found in the IIO class";
    }

    if (const auto* gyro = ::rockchip::sensors::GetIioChannel(
                ::rockchip::sensors::IioChannelKind::kGyroscope);
        gyro != nullptr) {
        const SensorInfo info = MakeGyroscopeInfo(kGyroscopeHandle, *gyro);
        LOG(INFO) << "Exposing " << info.name << " from " << gyro->device_path();
        mSensors[kGyroscopeHandle] =
                std::make_shared<Sensor>(kGyroscopeHandle, info, gyro, this);
    } else {
        LOG(ERROR) << "No gyroscope found in the IIO class";
    }

    if (const auto* magn = ::rockchip::sensors::GetIioChannel(
                ::rockchip::sensors::IioChannelKind::kMagneticField);
        magn != nullptr) {
        const SensorInfo info = MakeMagnetometerInfo(kMagnetometerHandle, *magn);
        LOG(INFO) << "Exposing " << info.name << " from " << magn->device_path();
        mSensors[kMagnetometerHandle] = std::make_shared<Sensor>(
                kMagnetometerHandle, info, magn, this);
    } else {
        LOG(INFO) << "No magnetometer found in the IIO class";
    }

    if (const auto* light = ::rockchip::sensors::GetIioChannel(
                ::rockchip::sensors::IioChannelKind::kLight);
        light != nullptr) {
        const SensorInfo info = MakeLightInfo(kLightHandle);
        LOG(INFO) << "Exposing " << info.name << " from " << light->device_path();
        mSensors[kLightHandle] =
                std::make_shared<Sensor>(kLightHandle, info, light, this);
    } else {
        LOG(INFO) << "No ambient light sensor found in the IIO class";
    }
}

Sensors::~Sensors() {
    mSensors.clear();
    std::lock_guard<std::mutex> lock(mWriteLock);
    deleteEventFlagLocked();
}

void Sensors::deleteEventFlagLocked() {
    if (mEventQueueFlag != nullptr) {
        const auto status = ::android::hardware::EventFlag::deleteEventFlag(&mEventQueueFlag);
        if (status != 0) {
            LOG(WARNING) << "Failed to delete event flag: " << status;
        }
        mEventQueueFlag = nullptr;
    }
}

ndk::ScopedAStatus Sensors::activate(int32_t in_sensorHandle, bool in_enabled) {
    auto sensor = mSensors.find(in_sensorHandle);
    if (sensor == mSensors.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    sensor->second->activate(in_enabled);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Sensors::batch(int32_t in_sensorHandle, int64_t in_samplingPeriodNs,
                                  int64_t /* in_maxReportLatencyNs */) {
    auto sensor = mSensors.find(in_sensorHandle);
    if (sensor == mSensors.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    sensor->second->batch(in_samplingPeriodNs);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Sensors::configDirectReport(int32_t /* in_sensorHandle */,
                                               int32_t /* in_channelHandle */,
                                               ISensors::RateLevel /* in_rate */,
                                               int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Sensors::flush(int32_t in_sensorHandle) {
    auto sensor = mSensors.find(in_sensorHandle);
    if (sensor == mSensors.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    return sensor->second->flush();
}

ndk::ScopedAStatus Sensors::getSensorsList(std::vector<SensorInfo>* _aidl_return) {
    _aidl_return->clear();
    for (const auto& sensor : mSensors) {
        _aidl_return->push_back(sensor.second->getSensorInfo());
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Sensors::initialize(
        const MQDescriptor<Event, SynchronizedReadWrite>& in_eventQueueDescriptor,
        const MQDescriptor<int32_t, SynchronizedReadWrite>& in_wakeLockDescriptor,
        const std::shared_ptr<ISensorsCallback>& in_sensorsCallback) {
    LOG(INFO) << "Initializing Rockchip AIDL sensors HAL";

    if (in_sensorsCallback == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    for (auto& sensor : mSensors) {
        sensor.second->activate(false);
    }

    mCallback = in_sensorsCallback;

    std::lock_guard<std::mutex> lock(mWriteLock);
    deleteEventFlagLocked();

    mEventQueue = std::make_unique<::android::AidlMessageQueue<Event, SynchronizedReadWrite>>(
            in_eventQueueDescriptor, true /* resetPointers */);
    mWakeLockQueue = std::make_unique<::android::AidlMessageQueue<int32_t, SynchronizedReadWrite>>(
            in_wakeLockDescriptor, true /* resetPointers */);

    if (::android::hardware::EventFlag::createEventFlag(mEventQueue->getEventFlagWord(),
                                                        &mEventQueueFlag) != 0) {
        mEventQueue.reset();
        mWakeLockQueue.reset();
        mEventQueueFlag = nullptr;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Sensors::injectSensorData(const Event& in_event) {
    auto sensor = mSensors.find(in_event.sensorHandle);
    if (sensor == mSensors.end()) {
        return ndk::ScopedAStatus::fromServiceSpecificError(
                static_cast<int32_t>(ISensors::ERROR_BAD_VALUE));
    }
    return sensor->second->injectEvent(in_event);
}

ndk::ScopedAStatus Sensors::registerDirectChannel(const ISensors::SharedMemInfo& /* in_mem */,
                                                  int32_t* _aidl_return) {
    *_aidl_return = EX_UNSUPPORTED_OPERATION;
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Sensors::setOperationMode(ISensors::OperationMode in_mode) {
    for (auto& sensor : mSensors) {
        sensor.second->setOperationMode(in_mode);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Sensors::unregisterDirectChannel(int32_t /* in_channelHandle */) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

void Sensors::postEvents(const std::vector<Event>& events, bool /* wakeup */) {
    if (events.empty()) {
        return;
    }

    std::lock_guard<std::mutex> lock(mWriteLock);
    if (mEventQueue == nullptr || mEventQueueFlag == nullptr) {
        return;
    }

    if (mEventQueue->write(events.data(), events.size())) {
        mEventQueueFlag->wake(
                static_cast<uint32_t>(ISensors::EVENT_QUEUE_FLAG_BITS_READ_AND_PROCESS));
    }
}

}  // namespace aidl::android::hardware::sensors::rockchip
