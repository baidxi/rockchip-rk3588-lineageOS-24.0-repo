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

#include "CameraProvider.h"

#include <algorithm>
#include <utility>

#include <log/log.h>

#include "CameraDevice.h"
#include "CameraV4l2.h"
#include "IspCapture.h"
#include "FlashController.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::common::TorchModeStatus;
using ::aidl::android::hardware::camera::common::VendorTagSection;
using ::aidl::android::hardware::camera::device::ICameraDevice;
using ::aidl::android::hardware::camera::provider::CameraIdAndStreamCombination;
using ::aidl::android::hardware::camera::provider::ConcurrentCameraIdCombination;
using ::aidl::android::hardware::camera::provider::ICameraProviderCallback;

constexpr int kBackWidth = 3264;
constexpr int kBackHeight = 2448;
constexpr int kFrontWidth = 2592;
constexpr int kFrontHeight = 1944;
// The back camera's binned mode, the one the ISP runs it in (the full-size
// mode stalls in the ISP driver): what a camera on the ISP is found with.
constexpr int kBackBinnedWidth = 1632;
constexpr int kBackBinnedHeight = 1224;
constexpr int kMaxVideoNodes = 12;
constexpr uint32_t kAidlDeviceMajor = 1;
constexpr uint32_t kAidlDeviceMinor = 4;  // ICameraDevice V4

ndk::ScopedAStatus ErrorStatus(Status status) {
    return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

}  // namespace

std::string CameraProvider::DeviceName(const CameraInfo& info) {
    return "device@" + std::to_string(kAidlDeviceMajor) + "." +
           std::to_string(kAidlDeviceMinor) + "/internal/" + std::to_string(info.id);
}

CameraProvider::CameraProvider() : iq_(std::make_shared<IqStore>()) {
    flash_ = std::make_shared<FlashController>("camera-flash");
    if (!flash_->Present()) {
        flash_ = std::make_shared<FlashController>("gpio-flash");
    }
    DiscoverCameras();
}

void CameraProvider::DiscoverCameras() {
    CameraInfo back;
    CameraInfo front;
    bool have_back = false;
    bool have_front = false;

    // The ISPs first (the image with the hardware ISP has no raw nodes):
    // rkisp0 for the back camera, rkisp1 for the front one.
    for (int index = 0; index < 2 && !(have_back && have_front); ++index) {
        IspNodes nodes;
        if (!FindIsp(index, &nodes)) {
            continue;
        }
        CameraInfo info;
        info.isp = true;
        info.video_node = nodes.video_node;
        // Both sensors are mounted rotated relative to the portrait panel
        // (the stock camera3_profiles_rk3588.xml reports 270 for both).
        info.orientation = 270;
        if (nodes.sensor_name.compare(0, 6, "gc5035") == 0) {
            info.id = 1;
            info.sensor_width = kFrontWidth;
            info.sensor_height = kFrontHeight;
            info.front = true;
            info.has_flash = false;
            front = info;
            have_front = true;
        } else {
            info.id = 0;
            info.sensor_width = kBackBinnedWidth;
            info.sensor_height = kBackBinnedHeight;
            info.front = false;
            info.has_flash = flash_ && flash_->Present();
            back = info;
            have_back = true;
        }
    }

    for (int i = 0; i < kMaxVideoNodes && !(have_back && have_front); ++i) {
        const std::string node = "/dev/video" + std::to_string(i);
        if (!have_back && CameraV4l2::Probe(node, kBackWidth, kBackHeight)) {
            back.id = 0;
            back.video_node = node;
            back.sensor_width = kBackWidth;
            back.sensor_height = kBackHeight;
            back.front = false;
            // The stock camera3_profiles_rk3588.xml reports 270 for both
            // sensors: the modules are mounted rotated relative to the
            // portrait panel, so the raw image must be rotated 90 degrees
            // counter-clockwise to appear upright.
            back.orientation = 270;
            back.has_flash = flash_ && flash_->Present();
            have_back = true;
            continue;
        }
        if (!have_front && CameraV4l2::Probe(node, kFrontWidth, kFrontHeight)) {
            front.id = 1;
            front.video_node = node;
            front.sensor_width = kFrontWidth;
            front.sensor_height = kFrontHeight;
            front.front = true;
            front.orientation = 270;
            front.has_flash = false;
            have_front = true;
        }
    }

    cameras_.clear();
    if (have_back) {
        cameras_.push_back(back);
    }
    if (have_front) {
        cameras_.push_back(front);
    }
    for (const CameraInfo& info : cameras_) {
        ALOGW("camera: found %s at %s (%dx%d%s)", DeviceName(info).c_str(),
              info.video_node.c_str(), info.sensor_width, info.sensor_height,
              info.has_flash ? ", flash" : "");
    }
    if (cameras_.empty()) {
        ALOGE("camera: neither an ISP nor an rk-vicap camera node found");
    }
}

void CameraProvider::NotifyTorchModeStatus(const std::string& device_name,
                                           TorchModeStatus status) {
    std::shared_ptr<ICameraProviderCallback> callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = callback_;
    }
    if (!callback) {
        return;
    }
    ndk::ScopedAStatus res = callback->torchModeStatusChange(device_name, status);
    if (!res.isOk()) {
        ALOGW("camera: torchModeStatusChange(%s, %d) failed: %s", device_name.c_str(),
              static_cast<int>(status), res.getMessage());
    }
}

ndk::ScopedAStatus CameraProvider::setCallback(
    const std::shared_ptr<ICameraProviderCallback>& callback) {

    if (callback == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    callback_ = callback;
    
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraProvider::getVendorTags(
        std::vector<VendorTagSection>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraProvider::getCameraIdList(std::vector<std::string>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();
    for (const CameraInfo& info : cameras_) {
        _aidl_return->push_back(DeviceName(info));
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraProvider::getCameraDeviceInterface(
        const std::string& cameraDeviceName, std::shared_ptr<ICameraDevice>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->reset();
    const CameraInfo* info = nullptr;
    for (const CameraInfo& candidate : cameras_) {
        if (DeviceName(candidate) == cameraDeviceName) {
            info = &candidate;
            break;
        }
    }
    if (info == nullptr) {
        ALOGE("camera: unknown camera device %s", cameraDeviceName.c_str());
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    const std::string name = DeviceName(*info);
    auto device = ndk::SharedRefBase::make<CameraDevice>(
            *info, flash_, iq_, [this, name](TorchModeStatus status) {
                NotifyTorchModeStatus(name, status);
            });
    *_aidl_return = device;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraProvider::notifyDeviceStateChange(int64_t deviceState) {
    (void)deviceState;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraProvider::getConcurrentCameraIds(
        std::vector<ConcurrentCameraIdCombination>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    _aidl_return->clear();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraProvider::isConcurrentStreamCombinationSupported(
        const std::vector<CameraIdAndStreamCombination>& configs, bool* _aidl_return) {
    (void)configs;
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = false;
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::camera::rockchip
