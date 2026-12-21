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

#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <aidl/android/hardware/camera/common/CameraResourceCost.h>
#include <aidl/android/hardware/camera/common/TorchModeStatus.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>

#include "CameraDeviceSession.h"
#include "CameraMetadataBuilder.h"

namespace aidl::android::hardware::camera::rockchip {

class FlashController;

// ICameraDevice for one raw V4L2 camera.  It exposes the static metadata, the
// torch/flash controls (back camera flash LED) and creates the capture session
// returned by open().
class CameraDevice : public ::aidl::android::hardware::camera::device::BnCameraDevice {
  public:
    using TorchNotify = std::function<
            void(::aidl::android::hardware::camera::common::TorchModeStatus)>;

    CameraDevice(const CameraInfo& info, const std::shared_ptr<FlashController>& flash,
                 const std::shared_ptr<IqStore>& iq, TorchNotify torch_notify);
    ~CameraDevice() override;

    // ICameraDevice
    ::ndk::ScopedAStatus getCameraCharacteristics(
            ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) override;
    ::ndk::ScopedAStatus getPhysicalCameraCharacteristics(
            const std::string& physicalCameraId,
            ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) override;
    ::ndk::ScopedAStatus getResourceCost(
            ::aidl::android::hardware::camera::common::CameraResourceCost* _aidl_return) override;
    ::ndk::ScopedAStatus isStreamCombinationSupported(
            const ::aidl::android::hardware::camera::device::StreamConfiguration& streams,
            bool* _aidl_return) override;
    ::ndk::ScopedAStatus open(
            const std::shared_ptr<
                    ::aidl::android::hardware::camera::device::ICameraDeviceCallback>& callback,
            std::shared_ptr<
                    ::aidl::android::hardware::camera::device::ICameraDeviceSession>* _aidl_return)
            override;
    ::ndk::ScopedAStatus openInjectionSession(
            const std::shared_ptr<
                    ::aidl::android::hardware::camera::device::ICameraDeviceCallback>& callback,
            std::shared_ptr<
                    ::aidl::android::hardware::camera::device::ICameraInjectionSession>* _aidl_return)
            override;
    ::ndk::ScopedAStatus setTorchMode(bool on) override;
    ::ndk::ScopedAStatus turnOnTorchWithStrengthLevel(int32_t torchStrength) override;
    ::ndk::ScopedAStatus getTorchStrengthLevel(int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus constructDefaultRequestSettings(
            ::aidl::android::hardware::camera::device::RequestTemplate type,
            ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) override;
    ::ndk::ScopedAStatus isStreamCombinationWithSettingsSupported(
            const ::aidl::android::hardware::camera::device::StreamConfiguration& streams,
            bool* _aidl_return) override;
    ::ndk::ScopedAStatus getSessionCharacteristics(
            const ::aidl::android::hardware::camera::device::StreamConfiguration& sessionConfig,
            ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) override;
    ::ndk::ScopedAStatus warmUp() override;

  private:
    bool HasFlash() const;
    void OnSessionClosed();

    const CameraInfo info_;
    std::shared_ptr<FlashController> flash_;
    std::shared_ptr<IqStore> iq_;
    TorchNotify torch_notify_;
    std::mutex mutex_;
    std::shared_ptr<CameraDeviceSession> session_;
};

}  // namespace aidl::android::hardware::camera::rockchip
