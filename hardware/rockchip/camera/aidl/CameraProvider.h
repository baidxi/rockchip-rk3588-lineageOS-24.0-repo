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
#include <mutex>
#include <string>
#include <vector>

#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>

#include "CameraIq.h"
#include "CameraMetadataBuilder.h"

namespace aidl::android::hardware::camera::rockchip {

class FlashController;

// ICameraProvider for the two raw cameras of the board: device 0 is the back
// OV8858 (with the GPIO flash LED), device 1 the front GC5035.  Both are
// discovered from the /dev/video* nodes.
class CameraProvider : public ::aidl::android::hardware::camera::provider::BnCameraProvider {
  public:
    CameraProvider();

    // ICameraProvider
    ::ndk::ScopedAStatus setCallback(
            const std::shared_ptr<
                    ::aidl::android::hardware::camera::provider::ICameraProviderCallback>& callback)
            override;
    ::ndk::ScopedAStatus getVendorTags(
            std::vector<::aidl::android::hardware::camera::common::VendorTagSection>* _aidl_return)
            override;
    ::ndk::ScopedAStatus getCameraIdList(std::vector<std::string>* _aidl_return) override;
    ::ndk::ScopedAStatus getCameraDeviceInterface(
            const std::string& cameraDeviceName,
            std::shared_ptr<::aidl::android::hardware::camera::device::ICameraDevice>* _aidl_return)
            override;
    ::ndk::ScopedAStatus notifyDeviceStateChange(int64_t deviceState) override;
    ::ndk::ScopedAStatus getConcurrentCameraIds(
            std::vector<::aidl::android::hardware::camera::provider::ConcurrentCameraIdCombination>*
                    _aidl_return) override;
    ::ndk::ScopedAStatus isConcurrentStreamCombinationSupported(
            const std::vector<
                    ::aidl::android::hardware::camera::provider::CameraIdAndStreamCombination>&
                    configs,
            bool* _aidl_return) override;

  private:
    void DiscoverCameras();
    void NotifyTorchModeStatus(
            const std::string& device_name,
            ::aidl::android::hardware::camera::common::TorchModeStatus status);
    static std::string DeviceName(const CameraInfo& info);

    mutable std::mutex mutex_;
    std::shared_ptr<::aidl::android::hardware::camera::provider::ICameraProviderCallback>
            callback_;
    std::vector<CameraInfo> cameras_;
    std::shared_ptr<FlashController> flash_;
    std::shared_ptr<IqStore> iq_;
};

}  // namespace aidl::android::hardware::camera::rockchip
