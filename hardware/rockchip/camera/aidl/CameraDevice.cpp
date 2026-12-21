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

#include "CameraDevice.h"

#include <log/log.h>

#include "FlashController.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

using ::aidl::android::hardware::camera::common::CameraResourceCost;
using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::common::TorchModeStatus;
using ::aidl::android::hardware::camera::device::ICameraDeviceCallback;
using ::aidl::android::hardware::camera::device::ICameraDeviceSession;
using ::aidl::android::hardware::camera::device::ICameraInjectionSession;
using ::aidl::android::hardware::camera::device::Stream;
using ::aidl::android::hardware::camera::device::StreamConfiguration;
using ::aidl::android::hardware::camera::device::StreamType;

ndk::ScopedAStatus ErrorStatus(Status status) {
    return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

bool CheckStreamConfiguration(const CameraInfo& info, const StreamConfiguration& config) {
    if (config.streams.empty()) {
        return false;
    }
    for (const Stream& stream : config.streams) {
        if (stream.streamType != StreamType::OUTPUT) {
            return false;
        }
        AidlHalStream hal_stream;
        if (!CameraMetadataBuilder::OverrideStream(info, stream, &hal_stream)) {
            return false;
        }
    }
    return true;
}

}  // namespace

CameraDevice::CameraDevice(const CameraInfo& info, const std::shared_ptr<FlashController>& flash,
                           const std::shared_ptr<IqStore>& iq, TorchNotify torch_notify)
    : info_(info), flash_(flash), iq_(iq), torch_notify_(std::move(torch_notify)) {}

CameraDevice::~CameraDevice() {
    std::shared_ptr<CameraDeviceSession> session;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        session = session_;
        session_.reset();
    }
    if (session) {
        // Ensure the worker thread and the V4L2 node are released with the
        // device interface.
        session->close();
    }
}

bool CameraDevice::HasFlash() const {
    return info_.has_flash && flash_ && flash_->Present();
}

void CameraDevice::OnSessionClosed() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        session_.reset();
    }
    if (HasFlash() && torch_notify_) {
        torch_notify_(TorchModeStatus::AVAILABLE_OFF);
    }
}

ndk::ScopedAStatus CameraDevice::getCameraCharacteristics(
        ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = CameraMetadataBuilder::BuildCharacteristics(info_);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::getPhysicalCameraCharacteristics(
        const std::string& physicalCameraId,
        ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) {
    (void)physicalCameraId;
    if (_aidl_return != nullptr) {
        *_aidl_return = ::aidl::android::hardware::camera::device::CameraMetadata();
    }
    return ErrorStatus(Status::ILLEGAL_ARGUMENT);
}

ndk::ScopedAStatus CameraDevice::getResourceCost(CameraResourceCost* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    CameraResourceCost cost;
    cost.resourceCost = 100;
    *_aidl_return = cost;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::isStreamCombinationSupported(const StreamConfiguration& streams,
                                                               bool* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = CheckStreamConfiguration(info_, streams);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::isStreamCombinationWithSettingsSupported(
        const StreamConfiguration& streams, bool* _aidl_return) {
    return isStreamCombinationSupported(streams, _aidl_return);
}

ndk::ScopedAStatus CameraDevice::open(const std::shared_ptr<ICameraDeviceCallback>& callback,
                                      std::shared_ptr<ICameraDeviceSession>* _aidl_return) {
    if (callback == nullptr || _aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_ != nullptr) {
        return ErrorStatus(Status::CAMERA_IN_USE);
    }
    if (HasFlash()) {
        // An open camera owns the flash; the standalone torch is disabled.
        flash_->SetTorch(false);
    }
    auto session = ndk::SharedRefBase::make<CameraDeviceSession>(
            info_, callback, flash_, iq_, [this]() { OnSessionClosed(); });
    session_ = session;
    *_aidl_return = session;
    if (HasFlash() && torch_notify_) {
        torch_notify_(TorchModeStatus::NOT_AVAILABLE);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::openInjectionSession(
        const std::shared_ptr<ICameraDeviceCallback>& callback,
        std::shared_ptr<ICameraInjectionSession>* _aidl_return) {
    (void)callback;
    if (_aidl_return != nullptr) {
        _aidl_return->reset();
    }
    return ErrorStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDevice::setTorchMode(bool on) {
    if (!HasFlash()) {
        return ErrorStatus(Status::OPERATION_NOT_SUPPORTED);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_ != nullptr) {
            return ErrorStatus(Status::CAMERA_IN_USE);
        }
        if (!flash_->SetTorch(on)) {
            return ErrorStatus(Status::INTERNAL_ERROR);
        }
    }
    if (torch_notify_) {
        torch_notify_(on ? TorchModeStatus::AVAILABLE_ON : TorchModeStatus::AVAILABLE_OFF);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::turnOnTorchWithStrengthLevel(int32_t torchStrength) {
    if (!HasFlash()) {
        return ErrorStatus(Status::OPERATION_NOT_SUPPORTED);
    }
    if (torchStrength != 1) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    return setTorchMode(true);
}

ndk::ScopedAStatus CameraDevice::getTorchStrengthLevel(int32_t* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    if (!HasFlash()) {
        return ErrorStatus(Status::OPERATION_NOT_SUPPORTED);
    }
    *_aidl_return = 1;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::constructDefaultRequestSettings(
        ::aidl::android::hardware::camera::device::RequestTemplate type,
        ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = CameraMetadataBuilder::BuildDefaultRequest(info_, type);
    if (_aidl_return->metadata.empty()) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::getSessionCharacteristics(
        const StreamConfiguration& sessionConfig,
        ::aidl::android::hardware::camera::device::CameraMetadata* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    if (!CheckStreamConfiguration(info_, sessionConfig)) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = CameraMetadataBuilder::BuildSessionCharacteristics(info_);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDevice::warmUp() {
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::camera::rockchip
