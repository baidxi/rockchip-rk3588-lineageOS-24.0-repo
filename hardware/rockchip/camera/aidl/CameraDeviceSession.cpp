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

#include "CameraDeviceSession.h"

#include <fcntl.h>
#include <inttypes.h>
#include <sync/sync.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

#include <aidl/android/hardware/camera/device/CameraBlob.h>
#include <aidl/android/hardware/camera/device/CameraBlobId.h>
#include <aidl/android/hardware/camera/device/ErrorCode.h>
#include <aidl/android/hardware/camera/device/ErrorMsg.h>
#include <aidl/android/hardware/camera/device/NotifyMsg.h>
#include <aidl/android/hardware/camera/device/ShutterMsg.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/file.h>
#include <cutils/native_handle.h>
#include <hardware/gralloc.h>
#include <log/log.h>
#include <system/camera_metadata.h>
#include <system/graphics.h>
#include <ui/GraphicBufferMapper.h>
#include <ui/GraphicTypes.h>
#include <ui/Rect.h>

#include "FlashController.h"
#include "ThreadPool.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

using ::aidl::android::hardware::camera::common::Status;
using ::aidl::android::hardware::camera::device::CameraBlob;
using ::aidl::android::hardware::camera::device::CameraBlobId;
using ::aidl::android::hardware::camera::device::ErrorCode;
using ::aidl::android::hardware::camera::device::ErrorMsg;
using ::aidl::android::hardware::camera::device::NotifyMsg;
using ::aidl::android::hardware::camera::device::ShutterMsg;
using ::aidl::android::hardware::camera::device::StreamRotation;
using ::aidl::android::hardware::camera::device::StreamType;
using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using ::android::OK;

constexpr int kCaptureTimeoutMs = 200;
constexpr int kFenceTimeoutMs = 500;
// The binned mode of the back camera (the OV8858's half resolution) is
// taken for streams up to this size in sensor coordinates: 1080p comes from
// it scaled up by 1.18, which costs less sharpness than 30 fps instead of
// 15 is worth.  Larger streams (a full-resolution JPEG) need the full mode.
constexpr int kBinnedWidth = 1920;
constexpr int kBinnedHeight = 1440;
// The frames after a stream start that are not exposed properly yet.
constexpr int kSkipFrames = 2;
// A stream that stops delivering frames (a full-size sensor mode stalls
// after its first frame in some starts) is started again, this many times
// without a quiet second in between.
constexpr int kMaxStallRestarts = 4;
constexpr int kSteadyFrames = 60;
// How long the node stays closed before it is opened again.
constexpr int kStallIdleMs = 300;
// The flash.  Metering under it starts from this exposure (log2 of time x
// gain in units of the longest exposure at 1x: 10 ms at 1x).  The sensor
// applies a change two frames later, so the AE steps on every other frame
// (FlashMeterHolds) and is ready after kFlashMeterFrames frames.  The
// exposure is then held for the still capture, and the LED goes out with the
// trigger's cancel, or after the timeout when none comes.  Afterwards the
// exposure returns to what it was, and the frames until that reaches the
// sensor are not measured.
constexpr float kFlashStartLog2 = -1.74f;
constexpr int kFlashSettleFrames = 2;
constexpr int kFlashMeterFrames = 10;
constexpr int kFlashTimeoutFrames = 60;
constexpr int kFlashAfterCaptureFrames = 8;
constexpr int kRestoreFrames = 2;
// The scene is dark enough for the flash to matter when the AE needs more
// exposure than this without it (time x gain): 1/60 s at four times the gain.
constexpr float kFlashExposureS = 1.0f / 15.0f;

// The threads the conversions of every session share: with the calling
// worker, four lanes on the eight cores.
ThreadPool& WorkerPool() {
    static ThreadPool* pool = new ThreadPool(3);
    return *pool;
}

::android::base::unique_fd DupFenceFd(const AidlNativeHandle& fence) {
    if (fence.fds.empty()) {
        return ::android::base::unique_fd();
    }
    const int fd = fcntl(fence.fds.front().get(), F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
        ALOGE("camera: failed to dup fence: %s", strerror(errno));
        return ::android::base::unique_fd();
    }
    return ::android::base::unique_fd(fd);
}

AidlNativeHandle MakeFenceHandle(int fd) {
    if (fd < 0) {
        return AidlNativeHandle();
    }
    typedef decltype(native_handle_t::version) T;
    T data[sizeof(native_handle_t) / sizeof(T) + 1];
    native_handle_t* handle = native_handle_init(reinterpret_cast<char*>(data), 1, 0);
    handle->data[0] = fd;
    return ::android::makeToAidl(handle);
}

}  // namespace

ndk::ScopedAStatus CameraDeviceSession::ErrorStatus(Status status) {
    return ndk::ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(status));
}

CameraDeviceSession::CameraDeviceSession(
        const CameraInfo& info, const std::shared_ptr<AidlICameraDeviceCallback>& callback,
        const std::shared_ptr<FlashController>& flash, const std::shared_ptr<IqStore>& iq,
        std::function<void()> on_closed)
    : info_(info),
      callback_(callback),
      flash_(flash),
      iq_(iq),
      on_closed_(std::move(on_closed)),
      buffers_(std::make_unique<BufferCache>()),
      pipeline_(std::make_unique<RawPipeline>(&WorkerPool())) {}

CameraDeviceSession::~CameraDeviceSession() {
    StopWorker();
    StopStreaming();
    buffers_->Clear();
}

void CameraDeviceSession::StopStreaming() {
    if (v4l2_.IsOpen()) {
        v4l2_.Stop();
        v4l2_.Close();
    }
    streaming_ = false;
    skip_frames_ = 0;
}

void CameraDeviceSession::StartWorker() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (worker_.joinable()) {
        return;
    }
    stopping_ = false;
    worker_ = std::thread(&CameraDeviceSession::WorkerLoop, this);
}

void CameraDeviceSession::StopWorker() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        cv_.notify_all();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = false;
        flushing_ = false;
        queue_.clear();
        inflight_ = 0;
    }
}

void CameraDeviceSession::FinishRequest() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (inflight_ > 0) {
        --inflight_;
    }
    cv_.notify_all();
}

void CameraDeviceSession::WorkerLoop() {
    while (true) {
        Request request;
        bool flush = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (stopping_) {
                break;
            }
            request = std::move(queue_.front());
            queue_.pop_front();
            flush = flushing_;
        }
        if (flush) {
            SendErrorResult(request);
        } else {
            ProcessRequest(request);
        }
        FinishRequest();
    }
}

ndk::ScopedAStatus CameraDeviceSession::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return ndk::ScopedAStatus::ok();
        }
        closed_ = true;
    }
    StopWorker();
    StopStreaming();
    buffers_->Clear();
    if ((request_torch_on_ || flash_phase_ != FlashPhase::kIdle) && flash_) {
        flash_->Set(false);
    }
    request_torch_on_ = false;
    flash_phase_ = FlashPhase::kIdle;
    const std::function<void()> on_closed = on_closed_;
    on_closed_ = nullptr;
    if (on_closed) {
        on_closed();
    }
    return ndk::ScopedAStatus::ok();
}

bool CameraDeviceSession::Configure(const AidlStreamConfiguration& config,
                                    std::vector<AidlHalStream>* hal_streams) {
    if (hal_streams == nullptr) {
        return false;
    }
    hal_streams->clear();
    if (config.streams.empty()) {
        ALOGE("camera: empty stream configuration");
        return false;
    }
    if (config.operationMode != AidlStreamConfigurationMode::NORMAL_MODE) {
        ALOGE("camera: unsupported stream configuration mode %d",
              static_cast<int>(config.operationMode));
        return false;
    }

    std::map<int32_t, StreamConfig> new_streams;
    std::vector<AidlHalStream> hal;
    hal.reserve(config.streams.size());
    for (const AidlStream& stream : config.streams) {
        if (stream.streamType != StreamType::OUTPUT) {
            ALOGE("camera: input stream %d is not supported", stream.id);
            return false;
        }
        if (new_streams.count(stream.id) != 0) {
            ALOGE("camera: duplicate stream id %d", stream.id);
            return false;
        }
        AidlHalStream hal_stream;
        if (!CameraMetadataBuilder::OverrideStream(info_, stream, &hal_stream)) {
            return false;
        }
        StreamConfig sc;
        sc.id = stream.id;
        sc.width = stream.width;
        sc.height = stream.height;
        sc.format = hal_stream.overrideFormat;
        sc.data_space = hal_stream.overrideDataSpace;
        sc.buffer_size = stream.bufferSize;
        sc.max_buffers = hal_stream.maxBuffers;
        ALOGI("camera: stream %d: %dx%d format=0x%x dataspace=0x%x buffers=%d", sc.id, sc.width,
              sc.height, static_cast<uint32_t>(sc.format), static_cast<uint32_t>(sc.data_space),
              sc.max_buffers);
        new_streams.emplace(sc.id, sc);
        hal.push_back(std::move(hal_stream));
    }

    // The framework only calls configureStreams when no capture is in flight.
    StopWorker();
    StopStreaming();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& entry : streams_) {
            if (new_streams.count(entry.first) == 0) {
                buffers_->RemoveStream(entry.first);
            }
        }
        streams_ = std::move(new_streams);
        stream_config_counter_ = config.streamConfigCounter;
        have_last_settings_ = false;
    }
    precapture_pending_ = false;
    if (flash_phase_ != FlashPhase::kIdle && flash_) {
        flash_->Set(false);
        flash_phase_ = FlashPhase::kIdle;
    }
    restore_frames_ = 0;
    stall_restarts_ = 0;
    steady_frames_ = 0;

    // The back camera has a binned mode of half its resolution: it takes it
    // when every stream is at most 1080p-sized (a quarter of the samples to
    // convert, and 30 fps instead of 15).  A driver that cannot switch modes
    // keeps the full resolution.
    int mode_width = 0;
    int mode_height = 0;
    if (!info_.front) {
        bool binned = true;
        for (const auto& entry : streams_) {
            const StreamConfig& sc = entry.second;
            const int sensor_width = std::max(sc.width, sc.height);
            const int sensor_height = std::min(sc.width, sc.height);
            if (sensor_width > kBinnedWidth || sensor_height > kBinnedHeight) {
                binned = false;
            }
        }
        if (binned) {
            mode_width = kBinnedWidth;
            mode_height = kBinnedHeight;
        }
    }

    if (info_.isp) {
        const bool ok = ConfigureIsp();
        if (ok) {
            *hal_streams = std::move(hal);
        }
        return ok;
    }
    if (!v4l2_.Open(info_.video_node, mode_width, mode_height)) {
        ALOGE("camera: failed to open %s", info_.video_node.c_str());
        return false;
    }
    const CameraIq iq = iq_->Get(info_.id);
    const float gain_units =
            iq.sensor.analog_units_per_x > 0.0f ? iq.sensor.analog_units_per_x : 64.0f;
    sensor_ = std::make_unique<SensorExposureV4l2>(&v4l2_, v4l2_.width(), v4l2_.height(),
                                                   gain_units, iq.sensor.digital_units_per_x);
    sensor_->Probe();
    if (!v4l2_.Start()) {
        ALOGE("camera: failed to start streaming on %s", info_.video_node.c_str());
        v4l2_.Close();
        return false;
    }
    streaming_ = true;
    pipeline_->Reset();
    sensor_->Forget();
    skip_frames_ = kSkipFrames;
    StartWorker();

    *hal_streams = std::move(hal);
    return true;
}

// The ISP's mainpath: NV12 of the sensor's frame, as far as the largest
// stream needs it.  The back camera stays in its binned mode (the full-size
// mode stalls, AGENTS.md "Hardware ISP"), which is the sensor size this
// camera was found with.
bool CameraDeviceSession::ConfigureIsp() {
    // The ISP output's width that covers every stream: a stream as wide as
    // or wider than the sensor (in aspect) needs its width, a narrower one
    // needs the width of a crop of its aspect over the sensor's height.
    int needed = 0;
    const float sensor_aspect = static_cast<float>(info_.sensor_width) / info_.sensor_height;
    for (const auto& entry : streams_) {
        const StreamConfig& sc = entry.second;
        const float aspect = static_cast<float>(sc.width) / std::max(1, sc.height);
        needed = std::max(needed, aspect >= sensor_aspect
                                        ? sc.width
                                        : static_cast<int>(sc.height * sensor_aspect));
    }
    const int isp_width = std::clamp((needed + 15) & ~15, 640, info_.sensor_width) & ~1;
    const int isp_height =
            std::max(2, ((isp_width & ~1) * info_.sensor_height / info_.sensor_width) & ~1);
    ALOGI("camera: ISP %s: %dx%d for streams up to %d pixels wide", info_.video_node.c_str(),
          isp_width, isp_height, needed);

    if (!v4l2_.OpenIsp(info_.video_node, isp_width, isp_height)) {
        ALOGE("camera: failed to open %s", info_.video_node.c_str());
        return false;
    }
    // The frame the ISP takes (the sensor's mode): the blanking is counted
    // in its lines.
    int mode_width = info_.sensor_width, mode_height = info_.sensor_height;
    v4l2_.InputSize(&mode_width, &mode_height);
    const CameraIq iq = iq_->Get(info_.id);
    const float gain_units =
            iq.sensor.analog_units_per_x > 0.0f ? iq.sensor.analog_units_per_x : 64.0f;
    sensor_ = std::make_unique<SensorExposureV4l2>(&v4l2_, mode_width, mode_height, gain_units,
                                                   iq.sensor.digital_units_per_x);
    sensor_->Probe();
    isp_ = std::make_unique<IspPipeline>(&v4l2_, &WorkerPool());
    isp_->Start(iq.sensor, iq.tuning);
    if (!v4l2_.Start()) {
        ALOGE("camera: failed to start streaming on %s", info_.video_node.c_str());
        v4l2_.Close();
        return false;
    }
    ALOGI("camera: ISP stream %dx%d from a %dx%d frame", v4l2_.width(), v4l2_.height(), mode_width,
          mode_height);
    streaming_ = true;
    sensor_->Forget();
    skip_frames_ = kSkipFrames;
    StartWorker();
    return true;
}

ndk::ScopedAStatus CameraDeviceSession::configureStreams(
        const AidlStreamConfiguration& requestedConfiguration,
        std::vector<AidlHalStream>* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    if (closed_) {
        return ErrorStatus(Status::INTERNAL_ERROR);
    }
    if (!Configure(requestedConfiguration, _aidl_return)) {
        _aidl_return->clear();
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::configureStreamsV2(
        const AidlStreamConfiguration& requestedConfiguration,
        AidlConfigureStreamsRet* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    if (closed_) {
        return ErrorStatus(Status::INTERNAL_ERROR);
    }
    if (!Configure(requestedConfiguration, &_aidl_return->halStreams)) {
        _aidl_return->halStreams.clear();
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::constructDefaultRequestSettings(
        AidlRequestTemplate type, AidlCameraMetadata* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = CameraMetadataBuilder::BuildDefaultRequest(info_, type);
    if (_aidl_return->metadata.empty()) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closed_) {
        return ErrorStatus(Status::INTERNAL_ERROR);
    }
    flushing_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this] { return (queue_.empty() && inflight_ == 0) || stopping_; });
    flushing_ = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::getCaptureRequestMetadataQueue(
        AidlMQDescriptor* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    // No fast message queue: the framework falls back to inline metadata.
    *_aidl_return = AidlMQDescriptor();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::getCaptureResultMetadataQueue(
        AidlMQDescriptor* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = AidlMQDescriptor();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::isReconfigurationRequired(
        const AidlCameraMetadata& oldSessionParams, const AidlCameraMetadata& newSessionParams,
        bool* _aidl_return) {
    (void)oldSessionParams;
    (void)newSessionParams;
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = false;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::signalStreamFlush(
        const std::vector<int32_t>& streamIds, int32_t streamConfigCounter) {
    (void)streamIds;
    if (streamConfigCounter < stream_config_counter_) {
        return ndk::ScopedAStatus::ok();
    }
    // Nothing to do: the worker returns every result as soon as it is
    // processed and the framework flushes before reconfiguring.
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus CameraDeviceSession::switchToOffline(
        const std::vector<int32_t>& streamsToKeep,
        AidlCameraOfflineSessionInfo* offlineSessionInfo,
        std::shared_ptr<AidlICameraOfflineSession>* _aidl_return) {
    (void)streamsToKeep;
    (void)offlineSessionInfo;
    if (_aidl_return != nullptr) {
        _aidl_return->reset();
    }
    return ErrorStatus(Status::OPERATION_NOT_SUPPORTED);
}

ndk::ScopedAStatus CameraDeviceSession::repeatingRequestEnd(
        int32_t frameNumber, const std::vector<int32_t>& streamIds) {
    (void)frameNumber;
    (void)streamIds;
    return ndk::ScopedAStatus::ok();
}

bool CameraDeviceSession::ParseSettings(const AidlCameraMetadata& md,
                                        RequestSettings* out) const {
    *out = RequestSettings();
    out->crop = {0, 0, info_.sensor_width, info_.sensor_height};
    out->crop_request = out->crop;
    out->color_correction_mode = ANDROID_COLOR_CORRECTION_MODE_FAST;
    out->flash_mode = ANDROID_FLASH_MODE_OFF;
    out->ae_mode = ANDROID_CONTROL_AE_MODE_ON;
    out->awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
    out->ae_lock = ANDROID_CONTROL_AE_LOCK_OFF;
    out->awb_lock = ANDROID_CONTROL_AWB_LOCK_OFF;
    out->jpeg_quality = 90;

    if (md.metadata.empty()) {
        return false;
    }
    const camera_metadata_t* meta =
            reinterpret_cast<const camera_metadata_t*>(md.metadata.data());
    size_t expected_size = md.metadata.size();
    const int validation = validate_camera_metadata_structure(meta, &expected_size);
    if (validation != OK && validation != CAMERA_METADATA_VALIDATION_SHIFTED) {
        ALOGE("camera: malformed request metadata (%d)", validation);
        return false;
    }
    camera_metadata_ro_entry_t entry;

    if (find_camera_metadata_ro_entry(meta, ANDROID_SCALER_CROP_REGION, &entry) == OK &&
        entry.type == TYPE_INT32 && entry.count >= 4) {
        out->crop = {entry.data.i32[0], entry.data.i32[1], entry.data.i32[2], entry.data.i32[3]};
    }
    out->crop_request = out->crop;
    // The zoom ratio: the crop region is then in the zoomed coordinates
    // (the active array scaled by its inverse), and NormalizeCrop() scales
    // it to the sensor's.
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_ZOOM_RATIO, &entry) == OK &&
        entry.type == TYPE_FLOAT && entry.count >= 1) {
        out->zoom_ratio = std::max(1.0f, entry.data.f[0]);
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_JPEG_ORIENTATION, &entry) == OK &&
        entry.type == TYPE_INT32 && entry.count >= 1) {
        out->jpeg_orientation = entry.data.i32[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_JPEG_QUALITY, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->jpeg_quality = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_FLASH_MODE, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->flash_mode = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AE_MODE, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->ae_mode = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
                                      &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->ae_precapture_trigger = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AE_LOCK, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->ae_lock = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AWB_LOCK, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->awb_lock = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AWB_MODE, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->awb_mode = entry.data.u8[0];
    }
    // Fixed focus (AF off): the mode and the trigger go into the results,
    // where an app's capture sequence looks for them.
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AF_MODE, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->af_mode = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AF_TRIGGER, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->af_trigger = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
                                      &entry) == OK &&
        entry.type == TYPE_INT32 && entry.count >= 1) {
        out->ev_comp =
                entry.data.i32[0] / static_cast<float>(CameraMetadataBuilder::kEvCompStepDenominator);
    }
    // Colour correction: TRANSFORM_MATRIX takes the gains and the transform
    // of the request.
    if (find_camera_metadata_ro_entry(meta, ANDROID_COLOR_CORRECTION_MODE, &entry) == OK &&
        entry.type == TYPE_BYTE && entry.count >= 1) {
        out->color_correction_mode = entry.data.u8[0];
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_COLOR_CORRECTION_GAINS, &entry) == OK &&
        entry.type == TYPE_FLOAT && entry.count >= 4) {
        for (int i = 0; i < 4; i++) {
            out->gains[i] = entry.data.f[i];
        }
        out->has_gains = true;
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_COLOR_CORRECTION_TRANSFORM, &entry) == OK &&
        entry.type == TYPE_RATIONAL && entry.count >= 9) {
        for (int i = 0; i < 9; i++) {
            out->transform[i] = static_cast<float>(entry.data.r[i].numerator) /
                                std::max(1, entry.data.r[i].denominator);
        }
        out->has_transform = true;
    }
    // AE off: the exposure time and the sensitivity of the request.
    if (out->ae_mode == ANDROID_CONTROL_AE_MODE_OFF) {
        out->manual_exposure = true;
        if (find_camera_metadata_ro_entry(meta, ANDROID_SENSOR_EXPOSURE_TIME, &entry) == OK &&
            entry.type == TYPE_INT64 && entry.count >= 1) {
            out->exposure_ns = entry.data.i64[0];
        }
        if (find_camera_metadata_ro_entry(meta, ANDROID_SENSOR_SENSITIVITY, &entry) == OK &&
            entry.type == TYPE_INT32 && entry.count >= 1) {
            out->sensitivity = entry.data.i32[0];
        }
    }
    if (find_camera_metadata_ro_entry(meta, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, &entry) == OK &&
        entry.type == TYPE_INT32 && entry.count >= 2) {
        out->fps_range = {entry.data.i32[0], entry.data.i32[1]};
    }
    return true;
}

void CameraDeviceSession::NormalizeCrop(RequestSettings* settings) const {
    // The request's crop region as a region of the sensor's active array.
    const int32_t array_w = info_.sensor_width;
    const int32_t array_h = info_.sensor_height;
    double left = settings->crop[0], top = settings->crop[1];
    double width = settings->crop[2], height = settings->crop[3];
    if (width <= 0 || height <= 0) {
        left = 0;
        top = 0;
        width = array_w;
        height = array_h;
    }
    // With a zoom ratio other than 1 the region's coordinates are those of
    // the zoomed field of view, the centre 1/z of the array, written as a
    // (0, 0, array) system: (0, 0, W, H) at 2x is the centre half of the
    // array, the same as (W/4, H/4, W/2, H/2) at 1x.
    const float z = settings->zoom_ratio;
    if (z > 1.001f) {
        const double view_w = array_w / z, view_h = array_h / z;
        const double scale_x = view_w / array_w, scale_y = view_h / array_h;
        left = (array_w - view_w) / 2.0 + left * scale_x;
        top = (array_h - view_h) / 2.0 + top * scale_y;
        width *= scale_x;
        height *= scale_y;
    }
    // Inside the array, with even edges and sizes.
    width = std::clamp(width, 2.0, static_cast<double>(array_w));
    height = std::clamp(height, 2.0, static_cast<double>(array_h));
    const int32_t w = static_cast<int32_t>(std::lround(width)) & ~1;
    const int32_t h = static_cast<int32_t>(std::lround(height)) & ~1;
    const int32_t l = std::clamp(static_cast<int32_t>(std::lround(left)) & ~1, 0, array_w - w);
    const int32_t t = std::clamp(static_cast<int32_t>(std::lround(top)) & ~1, 0, array_h - h);
    settings->crop = {l, t, w, h};
}

bool CameraDeviceSession::PrepareRequest(const AidlCaptureRequest& aidl, Request* out) {
    out->frame_number = aidl.frameNumber;
    if (aidl.fmqSettingsSize != 0) {
        ALOGE("camera: request %d uses the request metadata queue, which is not supported",
              aidl.frameNumber);
        return false;
    }
    RequestSettings settings;
    if (!aidl.settings.metadata.empty()) {
        if (!ParseSettings(aidl.settings, &settings)) {
            ALOGE("camera: request %d has malformed settings", aidl.frameNumber);
            return false;
        }
        last_settings_ = settings;
        have_last_settings_ = true;
    } else {
        if (!have_last_settings_) {
            ALOGE("camera: request %d has empty settings before any settings", aidl.frameNumber);
            return false;
        }
        settings = last_settings_;
    }
    NormalizeCrop(&settings);
    out->settings = settings;

    if (aidl.inputBuffer.streamId >= 0 || aidl.inputBuffer.bufferId != 0) {
        ALOGE("camera: request %d has an input buffer, reprocessing is not supported",
              aidl.frameNumber);
        return false;
    }
    if (aidl.outputBuffers.empty()) {
        ALOGE("camera: request %d has no output buffers", aidl.frameNumber);
        return false;
    }

    out->outputs.clear();
    out->outputs.reserve(aidl.outputBuffers.size());
    for (const AidlStreamBuffer& sb : aidl.outputBuffers) {
        if (streams_.count(sb.streamId) == 0) {
            ALOGE("camera: request %d references unknown stream %d", aidl.frameNumber,
                  sb.streamId);
            return false;
        }
        OutputBuffer buffer;
        buffer.stream_id = sb.streamId;
        buffer.buffer_id = sb.bufferId;
        if (!buffers_->Resolve(sb, &buffer.handle)) {
            return false;
        }
        buffer.acquire_fence = DupFenceFd(sb.acquireFence);
        buffer.status = AidlBufferStatus::OK;
        out->outputs.push_back(std::move(buffer));
    }
    return true;
}

ndk::ScopedAStatus CameraDeviceSession::processCaptureRequest(
        const std::vector<AidlCaptureRequest>& requests,
        const std::vector<AidlBufferCache>& cachesToRemove, int32_t* _aidl_return) {
    if (_aidl_return == nullptr) {
        return ErrorStatus(Status::ILLEGAL_ARGUMENT);
    }
    *_aidl_return = 0;
    if (closed_) {
        return ErrorStatus(Status::INTERNAL_ERROR);
    }
    for (const AidlBufferCache& cache : cachesToRemove) {
        buffers_->Remove(cache.streamId, cache.bufferId);
    }
    if (requests.empty()) {
        return ndk::ScopedAStatus::ok();
    }

    std::vector<Request> prepared;
    prepared.reserve(requests.size());
    for (const AidlCaptureRequest& aidl : requests) {
        Request request;
        if (!PrepareRequest(aidl, &request)) {
            return ErrorStatus(Status::ILLEGAL_ARGUMENT);
        }
        prepared.push_back(std::move(request));
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || stopping_) {
            return ErrorStatus(Status::INTERNAL_ERROR);
        }
        for (Request& request : prepared) {
            queue_.push_back(std::move(request));
        }
        inflight_ += prepared.size();
    }
    cv_.notify_all();
    *_aidl_return = static_cast<int32_t>(requests.size());
    return ndk::ScopedAStatus::ok();
}

void CameraDeviceSession::DrainStaleFrames() {
    for (int i = 0; i < 8; ++i) {
        CameraV4l2::Frame stale;
        if (!v4l2_.Dequeue(&stale, 0)) {
            break;
        }
        v4l2_.Queue(stale.index);
    }
}

void CameraDeviceSession::NotifyShutter(int32_t frame_number, int64_t timestamp_ns) {
    if (!callback_) {
        return;
    }
    ShutterMsg shutter;
    shutter.frameNumber = frame_number;
    shutter.timestamp = timestamp_ns;
    shutter.readoutTimestamp = timestamp_ns;
    NotifyMsg msg;
    msg.set<NotifyMsg::Tag::shutter>(shutter);
    std::vector<NotifyMsg> msgs;
    msgs.push_back(std::move(msg));
    callback_->notify(msgs);
}

void CameraDeviceSession::NotifyError(int32_t frame_number, int32_t stream_id, ErrorCode code) {
    if (!callback_) {
        return;
    }
    ErrorMsg error;
    error.frameNumber = frame_number;
    error.errorStreamId = stream_id;
    error.errorCode = code;
    NotifyMsg msg;
    msg.set<NotifyMsg::Tag::error>(error);
    std::vector<NotifyMsg> msgs;
    msgs.push_back(std::move(msg));
    callback_->notify(msgs);
}

void CameraDeviceSession::SendErrorResult(Request& req) {
    NotifyError(req.frame_number, -1, ErrorCode::ERROR_REQUEST);
    if (!callback_) {
        return;
    }
    AidlCaptureResult result;
    result.frameNumber = req.frame_number;
    result.fmqResultSize = 0;
    result.partialResult = 0;
    result.inputBuffer.streamId = -1;
    result.inputBuffer.bufferId = 0;
    result.inputBuffer.status = AidlBufferStatus::OK;
    result.outputBuffers.reserve(req.outputs.size());
    for (OutputBuffer& output : req.outputs) {
        AidlStreamBuffer sb;
        sb.streamId = output.stream_id;
        sb.bufferId = output.buffer_id;
        sb.status = AidlBufferStatus::ERROR;
        if (output.acquire_fence.ok()) {
            sb.releaseFence = MakeFenceHandle(output.acquire_fence.release());
        }
        result.outputBuffers.push_back(std::move(sb));
    }
    std::vector<AidlCaptureResult> results;
    results.push_back(std::move(result));
    callback_->processCaptureResult(results);
}

CropRegion CameraDeviceSession::RawCrop(const std::array<int32_t, 4>& region) const {
    // The crop region is in active array coordinates; the raw frame may be a
    // smaller sensor mode.
    const float scale = static_cast<float>(v4l2_.width()) / static_cast<float>(info_.sensor_width);
    CropRegion crop;
    crop.left = static_cast<int>(std::lround(region[0] * scale)) & ~1;
    crop.top = static_cast<int>(std::lround(region[1] * scale)) & ~1;
    crop.width = std::max(2, static_cast<int>(std::lround(region[2] * scale)) & ~1);
    crop.height = std::max(2, static_cast<int>(std::lround(region[3] * scale)) & ~1);
    crop.left = std::clamp(crop.left, 0, std::max(0, v4l2_.width() - 2));
    crop.top = std::clamp(crop.top, 0, std::max(0, v4l2_.height() - 2));
    crop.width = std::min(crop.width, v4l2_.width() - crop.left);
    crop.height = std::min(crop.height, v4l2_.height() - crop.top);
    return crop;
}

CropRegion CameraDeviceSession::StreamCrop(const RequestSettings& settings, int out_width,
                                           int out_height) const {
    CropRegion crop = RawCrop(settings.crop);
    // A stream of another aspect ratio than the crop region shows the
    // centre of it (camera3: never squeeze).
    const double stream_aspect = static_cast<double>(out_width) / out_height;
    const double crop_aspect = static_cast<double>(crop.width) / crop.height;
    if (crop_aspect > stream_aspect && crop_aspect > 0.0) {
        const int width = std::max(2, static_cast<int>(crop.height * stream_aspect) & ~1);
        crop.left += ((crop.width - width) / 2) & ~1;
        crop.width = width;
    } else if (crop_aspect < stream_aspect) {
        const int height = std::max(2, static_cast<int>(crop.width / stream_aspect) & ~1);
        crop.top += ((crop.height - height) / 2) & ~1;
        crop.height = height;
    }
    return crop;
}

bool CameraDeviceSession::WriteStream(const RawPipeline::Plan& plan, const StreamConfig& stream,
                                      buffer_handle_t handle, uint8_t jpeg_quality,
                                      int32_t jpeg_orientation, float sharpen) {
    if (handle == nullptr) {
        return false;
    }
    auto& mapper = ::android::GraphicBufferMapper::get();
    constexpr uint32_t kLockUsage = GRALLOC_USAGE_SW_WRITE_OFTEN;
    ThreadPool& pool = WorkerPool();
    const int width = stream.width;
    const int height = stream.height;

    switch (stream.format) {
        case PixelFormat::YCBCR_420_888: {
            android_ycbcr ycbcr = {};
            ::android::status_t res = mapper.lockYCbCr(
                    handle, kLockUsage, ::android::Rect(0, 0, width, height), &ycbcr);
            if (res != ::android::OK) {
                ALOGE("camera: stream %d: lockYCbCr failed: %d", stream.id, res);
                return false;
            }
            uint8_t* y = static_cast<uint8_t*>(ycbcr.y);
            const size_t y_stride = static_cast<size_t>(ycbcr.ystride);
            const size_t c_stride = static_cast<size_t>(ycbcr.cstride);
            const int chroma_step = static_cast<int>(ycbcr.chroma_step);
            pool.RunRows(height, [&](int begin, int end) {
                pipeline_->RenderYuv420(plan, begin, end, y, static_cast<uint8_t*>(ycbcr.cb),
                                        static_cast<uint8_t*>(ycbcr.cr), static_cast<int>(y_stride),
                                        static_cast<int>(c_stride), chroma_step);
            });
            if (sharpen > 0.0f) {
                scratch_.resize(y_stride * height);
                pool.RunRows(height, [&](int begin, int end) {
                    std::memcpy(scratch_.data() + begin * y_stride, y + begin * y_stride,
                                (end - begin) * y_stride);
                });
                pool.RunRows(height, [&](int begin, int end) {
                    RawPipeline::SharpenPlane(scratch_.data(), y, y_stride, width, height, begin,
                                             end, sharpen);
                });
            }
            mapper.unlock(handle);
            return true;
        }
        case PixelFormat::RGBA_8888: {
            void* vaddr = nullptr;
            ::android::status_t res = mapper.lock(
                    handle, kLockUsage, ::android::Rect(0, 0, width, height), &vaddr);
            if (res != ::android::OK || vaddr == nullptr) {
                ALOGE("camera: stream %d: lock failed: %d", stream.id, res);
                return false;
            }
            size_t stride = static_cast<size_t>(width) * 4;
            std::vector<::android::ui::PlaneLayout> layouts;
            if (mapper.getPlaneLayouts(handle, &layouts) == ::android::OK && !layouts.empty() &&
                layouts[0].strideInBytes > 0) {
                stride = layouts[0].strideInBytes;
            }
            uint8_t* dst = static_cast<uint8_t*>(vaddr);
            if (sharpen > 0.0f) {
                scratch_.resize(static_cast<size_t>(width) * height * 4);
                uint8_t* unsharpened = scratch_.data();
                pool.RunRows(height, [&](int begin, int end) {
                    pipeline_->RenderRgba(plan, begin, end, unsharpened,
                                          static_cast<size_t>(width) * 4);
                });
                pool.RunRows(height, [&](int begin, int end) {
                    RawPipeline::SharpenRgba(unsharpened, dst, stride, width, height, begin, end,
                                             sharpen);
                });
            } else {
                pool.RunRows(height, [&](int begin, int end) {
                    pipeline_->RenderRgba(plan, begin, end, dst, stride);
                });
            }
            mapper.unlock(handle);
            return true;
        }
        case PixelFormat::BLOB: {
            scratch_.resize(static_cast<size_t>(width) * height * 3);
            uint8_t* rgb = scratch_.data();
            pool.RunRows(height, [&](int begin, int end) {
                pipeline_->RenderRgb(plan, begin, end, rgb);
            });
            std::vector<uint8_t> jpeg;
            if (!RawPipeline::EncodeJpeg(rgb, width, height, jpeg_quality, jpeg_orientation, &pool,
                                         &jpeg)) {
                ALOGE("camera: stream %d: JPEG encode failed", stream.id);
                return false;
            }
            return WriteJpeg(jpeg, stream, handle);
        }
        default:
            ALOGE("camera: stream %d: unsupported output format 0x%x", stream.id,
                  static_cast<uint32_t>(stream.format));
            return false;
    }
}

bool CameraDeviceSession::WriteJpeg(const std::vector<uint8_t>& jpeg,
                                    const StreamConfig& stream, buffer_handle_t handle) {
    const size_t total = static_cast<size_t>(stream.buffer_size);
    if (total < sizeof(CameraBlob) || jpeg.size() + sizeof(CameraBlob) > total) {
        ALOGE("camera: stream %d: JPEG %zu bytes does not fit in %zu bytes", stream.id, jpeg.size(),
              total);
        return false;
    }
    auto& mapper = ::android::GraphicBufferMapper::get();
    constexpr uint32_t kLockUsage = GRALLOC_USAGE_SW_WRITE_OFTEN;
    void* vaddr = nullptr;
    uint64_t buffer_width = 0;
    uint64_t buffer_height = 0;
    mapper.getWidth(handle, &buffer_width);
    mapper.getHeight(handle, &buffer_height);
    if (buffer_width == 0) {
        buffer_width = stream.buffer_size;
    }
    if (buffer_height == 0) {
        buffer_height = 1;
    }
    ::android::status_t res = mapper.lock(
            handle, kLockUsage,
            ::android::Rect(0, 0, static_cast<int32_t>(buffer_width),
                            static_cast<int32_t>(buffer_height)),
            &vaddr);
    if (res != ::android::OK || vaddr == nullptr) {
        ALOGE("camera: stream %d: BLOB lock failed: %d", stream.id, res);
        return false;
    }
    memcpy(vaddr, jpeg.data(), jpeg.size());
    CameraBlob blob;
    blob.blobId = CameraBlobId::JPEG;
    blob.blobSizeBytes = static_cast<int32_t>(jpeg.size());
    memcpy(static_cast<uint8_t*>(vaddr) + total - sizeof(CameraBlob), &blob, sizeof(CameraBlob));
    mapper.unlock(handle);
    return true;
}

IspRequest CameraDeviceSession::IspRequestOf(const RequestSettings& settings) const {
    IspRequest request;
    const bool manual_colour =
            settings.color_correction_mode == ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX;
    // Automatic white balance with FAST colour correction and AWB neither
    // off nor locked; else the request's gains (red and blue; green is 1).
    request.wb_auto = !manual_colour && settings.awb_mode != ANDROID_CONTROL_AWB_MODE_OFF &&
                      settings.awb_lock != ANDROID_CONTROL_AWB_LOCK_ON;
    request.wb_r = std::max(0.03f, settings.gains[0]);
    request.wb_b = std::max(0.03f, settings.gains[3]);
    request.has_transform = manual_colour && settings.has_transform;
    for (int i = 0; i < 9; i++) {
        request.transform[i] = settings.transform[i];
    }
    request.manual_exposure = settings.manual_exposure;
    request.exposure_ns = settings.exposure_ns;
    request.sensitivity = settings.sensitivity;
    return request;
}

bool CameraDeviceSession::WriteIspStream(const StreamConfig& stream, const YuvFrame& frame,
                                        const CropRegion& crop, buffer_handle_t handle,
                                        uint8_t jpeg_quality, int32_t jpeg_orientation,
                                        float sharpen) {
    if (handle == nullptr || isp_ == nullptr) {
        return false;
    }
    if (!isp_->PrepareOutput(frame, crop, stream.width, stream.height, 0, sharpen)) {
        ALOGE("camera: stream %d: the ISP frame could not be made %dx%d", stream.id, stream.width,
              stream.height);
        return false;
    }
    auto& mapper = ::android::GraphicBufferMapper::get();
    constexpr uint32_t kLockUsage = GRALLOC_USAGE_SW_WRITE_OFTEN;
    ThreadPool& pool = WorkerPool();
    // The streams are in the sensor's orientation (the framework turns them
    // by android.sensor.orientation); odd sizes lost their last row or
    // column, which stays as it was.
    const int width = isp_->width();
    const int height = isp_->height();

    switch (stream.format) {
        case PixelFormat::YCBCR_420_888: {
            android_ycbcr ycbcr = {};
            ::android::status_t res = mapper.lockYCbCr(
                    handle, kLockUsage, ::android::Rect(0, 0, width, height), &ycbcr);
            if (res != ::android::OK) {
                ALOGE("camera: stream %d: lockYCbCr failed: %d", stream.id, res);
                return false;
            }
            pool.RunRows(height, [&](int begin, int end) {
                isp_->WriteYuv420(begin, end, static_cast<uint8_t*>(ycbcr.y),
                                  static_cast<uint8_t*>(ycbcr.cb), static_cast<uint8_t*>(ycbcr.cr),
                                  static_cast<int>(ycbcr.ystride), static_cast<int>(ycbcr.cstride),
                                  static_cast<int>(ycbcr.chroma_step));
            });
            mapper.unlock(handle);
            return true;
        }
        case PixelFormat::RGBA_8888: {
            void* vaddr = nullptr;
            ::android::status_t res = mapper.lock(
                    handle, kLockUsage, ::android::Rect(0, 0, width, height), &vaddr);
            if (res != ::android::OK || vaddr == nullptr) {
                ALOGE("camera: stream %d: lock failed: %d", stream.id, res);
                return false;
            }
            size_t stride = static_cast<size_t>(stream.width) * 4;
            std::vector<::android::ui::PlaneLayout> layouts;
            if (mapper.getPlaneLayouts(handle, &layouts) == ::android::OK && !layouts.empty() &&
                layouts[0].strideInBytes > 0) {
                stride = layouts[0].strideInBytes;
            }
            pool.RunRows(height, [&](int begin, int end) {
                isp_->WriteRgba(begin, end, static_cast<uint8_t*>(vaddr), stride);
            });
            mapper.unlock(handle);
            return true;
        }
        case PixelFormat::BLOB: {
            scratch_.resize(static_cast<size_t>(width) * height * 3);
            uint8_t* rgb = scratch_.data();
            pool.RunRows(height, [&](int begin, int end) {
                isp_->WriteRgb(begin, end, rgb);
            });
            std::vector<uint8_t> jpeg;
            if (!RawPipeline::EncodeJpeg(rgb, width, height, jpeg_quality, jpeg_orientation, &pool,
                                         &jpeg)) {
                ALOGE("camera: stream %d: JPEG encode failed", stream.id);
                return false;
            }
            return WriteJpeg(jpeg, stream, handle);
        }
        default:
            ALOGE("camera: stream %d: unsupported output format 0x%x", stream.id,
                  static_cast<uint32_t>(stream.format));
            return false;
    }
}

void CameraDeviceSession::FrameViews(const CameraV4l2::Frame& frame, RawFrame* raw,
                                     YuvFrame* yuv) const {
    raw->data = info_.isp ? nullptr : static_cast<const uint16_t*>(frame.data);
    raw->width = v4l2_.width();
    raw->height = v4l2_.height();
    raw->stride = info_.isp ? v4l2_.bytes_per_line() : v4l2_.bytes_per_line() / 2;
    // The ISP's frame: NV12, the chroma behind the luma plane.
    yuv->y = static_cast<const uint8_t*>(frame.data);
    yuv->uv = yuv->y + v4l2_.chroma_offset();
    yuv->width = v4l2_.width();
    yuv->height = v4l2_.height();
    yuv->y_stride = v4l2_.bytes_per_line();
    yuv->uv_stride = yuv->y_stride;
}

const uint16_t* CameraDeviceSession::Run3A(const RawFrame& raw, const YuvFrame& yuv,
                                           const CropRegion& crop, const CameraIq& iq,
                                           const AeRequest& ae, const IspRequest& request,
                                           FrameState* state) {
    FrameState local;
    if (state == nullptr) {
        state = &local;
    }
    const uint16_t* source = nullptr;
    if (info_.isp) {
        isp_->ProcessFrame(yuv, crop, iq, ae, request, sensor_.get(), state);
    } else {
        source = pipeline_->ProcessFrame(raw, crop, iq, ae, sensor_.get(), state).data;
    }
    frame_state_ = *state;
    return source;
}

bool CameraDeviceSession::RestartAndTake(CameraV4l2::Frame* frame) {
    if (stall_restarts_ >= kMaxStallRestarts) {
        return false;
    }
    stall_restarts_++;
    steady_frames_ = 0;
    ALOGW("camera: frame %d: no frame from %s, the node is opened again (%d of %d)",
          frame_number_, info_.video_node.c_str(), stall_restarts_, kMaxStallRestarts);
    // As a new user of the node would, not a stream stop and start: the
    // driver resets the ISP when its power domain comes up, which it does
    // once the node is closed and has had a moment.
    const int width = v4l2_.width();
    const int height = v4l2_.height();
    v4l2_.Stop();
    v4l2_.Close();
    ::usleep(kStallIdleMs * 1000);
    const bool opened = info_.isp ? v4l2_.OpenIsp(info_.video_node, width, height)
                                  : v4l2_.Open(info_.video_node, width, height);
    if (!opened || !v4l2_.Start()) {
        ALOGE("camera: %s did not open again", info_.video_node.c_str());
        return false;
    }
    CameraV4l2::Frame skip;
    for (int i = 0; i < kSkipFrames && v4l2_.Dequeue(&skip, kCaptureTimeoutMs); i++) {
        v4l2_.Queue(skip.index);
    }
    return v4l2_.Dequeue(frame, kCaptureTimeoutMs);
}

bool CameraDeviceSession::FlashRequired() const {
    return frame_state_.sensor_controlled && frame_state_.exposure_gain_s > kFlashExposureS;
}

void CameraDeviceSession::StartFlash() {
    flash_free_log2_ = std::log2(std::max(frame_state_.exposure, 1e-4f));
    flash_->Set(true);
    flash_phase_ = FlashPhase::kMetering;
    flash_frames_ = 0;
    restore_frames_ = 0;
}

void CameraDeviceSession::EndFlash() {
    flash_->Set(false);
    flash_phase_ = FlashPhase::kIdle;
    restore_frames_ = kRestoreFrames;
}

bool CameraDeviceSession::FlashMeterHolds(int frame) {
    // The two frames after a change to the sensor were exposed before it;
    // then a step every other frame, each measured before the next.
    return frame <= kFlashSettleFrames || ((frame - kFlashSettleFrames - 1) & 1) == 1;
}

void CameraDeviceSession::WriteStatus(const FrameState& state, const RawFrame& raw) {
    // What the tuning tools show next to their sliders,
    // <live dir>/rkcam-status-<id>.txt, rewritten twice a second.
    const auto now = std::chrono::steady_clock::now();
    status_frames_++;
    if (status_frames_ > 1 && now - status_time_ < std::chrono::milliseconds(500)) {
        return;
    }
    const double seconds = std::chrono::duration<double>(now - status_time_).count();
    const double fps = status_frames_ > 1 ? (status_frames_ - 1) / seconds : 0.0;
    status_time_ = now;
    status_frames_ = 1;
    if (status_failed_) {
        return;
    }
    char text[512];
    snprintf(text, sizeof(text),
             "frame = %d\nfps = %.2f\nwidth = %d\nheight = %d\nluma = %.5f\nexposureMs = %.3f\n"
             "analogGain = %.4f\ndigitalGain = %.3f\nwbR = %.4f\nwbB = %.4f\naeConverged = %d\n"
             "sensorControlled = %d\n",
             frame_number_, fps, raw.width, raw.height, state.mean_luma, state.exposure_s * 1e3f,
             state.analog_gain, state.digital_gain, state.wb_r, state.wb_b,
             state.ae_converged ? 1 : 0, state.sensor_controlled ? 1 : 0);
    const std::string path =
            IqStore::LiveDir() + "/rkcam-status-" + std::to_string(info_.id) + ".txt";
    if (!::android::base::WriteStringToFile(text, path)) {
        // The directory does not exist (no init rc made it): said once.
        status_failed_ = true;
    }
}

void CameraDeviceSession::ProcessRequest(Request& req) {
    if (closed_ || !callback_) {
        return;
    }
    if (!streaming_) {
        SendErrorResult(req);
        return;
    }

    const bool has_flash = info_.has_flash && flash_ && flash_->Present();
    // A still capture is a request that fills a BLOB (JPEG) buffer.  CameraX
    // keeps its flash/AE options on the repeating preview request as well, so
    // the LED may only light for actual still captures, and for their metering.
    bool still_capture = false;
    for (const OutputBuffer& output : req.outputs) {
        auto it = streams_.find(output.stream_id);
        if (it != streams_.end() && it->second.format == PixelFormat::BLOB) {
            still_capture = true;
            break;
        }
    }
    const bool auto_flash = req.settings.ae_mode == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH ||
                            req.settings.ae_mode == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH_REDEYE;
    const bool always_flash = req.settings.ae_mode == ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH;
    const bool flash_ae_mode = auto_flash || always_flash;
    const bool trigger_start =
            req.settings.ae_precapture_trigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START;
    const bool trigger_cancel =
            req.settings.ae_precapture_trigger == ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_CANCEL;
    if (has_flash) {
        if (req.settings.flash_mode == ANDROID_FLASH_MODE_TORCH) {
            if (!request_torch_on_) {
                flash_->Set(true);
                request_torch_on_ = true;
                ALOGI("camera: frame %d: torch on", req.frame_number);
            }
        } else if (request_torch_on_) {
            flash_->Set(false);
            request_torch_on_ = false;
            ALOGI("camera: frame %d: torch off", req.frame_number);
        }
    }

    const CameraIq iq = iq_->Get(info_.id);
    AeRequest ae;
    ae.ae_auto = req.settings.ae_mode != ANDROID_CONTROL_AE_MODE_OFF &&
                 req.settings.ae_lock != ANDROID_CONTROL_AE_LOCK_ON;
    ae.awb_auto = req.settings.awb_mode != ANDROID_CONTROL_AWB_MODE_OFF &&
                  req.settings.awb_lock != ANDROID_CONTROL_AWB_LOCK_ON;
    ae.ev_comp = static_cast<float>(req.settings.ev_comp);
    ae.min_fps = static_cast<float>(std::max(req.settings.fps_range[0], 1));
    ae.max_fps = static_cast<float>(std::max(req.settings.fps_range[1], req.settings.fps_range[0]));

    // The flash sequence (FlashPhase).  The torch lights the scene for good:
    // then there is nothing to meter.
    bool led_on = request_torch_on_;
    bool fired = request_torch_on_;  // this request's frame was lit
    bool meter_inline = false;
    if (has_flash && !request_torch_on_) {
        if (trigger_cancel) {
            if (flash_phase_ != FlashPhase::kIdle) {
                ALOGI("camera: frame %d: flash off after %d frames", req.frame_number,
                      flash_frames_);
                EndFlash();
            }
        } else if (flash_phase_ == FlashPhase::kIdle) {
            if (trigger_start && flash_ae_mode) {
                // The still capture lights the LED: always, or in the auto mode
                // when the scene is dark enough for the flash to matter.
                flash_fires_ = always_flash || FlashRequired();
                if (flash_fires_) {
                    ALOGI("camera: frame %d: flash metering", req.frame_number);
                    StartFlash();
                }
            } else if (still_capture && (flash_ae_mode ||
                                         req.settings.flash_mode == ANDROID_FLASH_MODE_SINGLE)) {
                // Nothing metered in front of this capture: meter now.
                flash_fires_ = always_flash ||
                               req.settings.flash_mode == ANDROID_FLASH_MODE_SINGLE ||
                               FlashRequired();
                if (flash_fires_) {
                    ALOGI("camera: frame %d: flash metering inline", req.frame_number);
                    StartFlash();
                    meter_inline = true;
                }
            }
        } else if (flash_frames_ > kFlashTimeoutFrames) {
            // No still capture came.
            ALOGI("camera: frame %d: flash off, no capture", req.frame_number);
            EndFlash();
        }
        if (flash_phase_ == FlashPhase::kMetering && flash_frames_ >= kFlashMeterFrames) {
            flash_phase_ = FlashPhase::kReady;
        }
        if (flash_phase_ != FlashPhase::kIdle) {
            if (still_capture) {
                // This frame is lit; a burst may follow.
                flash_frames_ = std::max(flash_frames_,
                                         kFlashTimeoutFrames - kFlashAfterCaptureFrames);
                fired = flash_fires_;
            }
            led_on = flash_fires_;
            ae.ae_hold = flash_phase_ == FlashPhase::kReady || FlashMeterHolds(flash_frames_);
            ae.ae_fast = flash_phase_ == FlashPhase::kMetering;
            if (flash_frames_ == 0) {
                ae.ae_restart = true;
                ae.ae_start_log2 = kFlashStartLog2;
            }
        }
    }
    // The exposure returns to what it was before the flash.
    if (flash_phase_ == FlashPhase::kIdle && restore_frames_ > 0) {
        ae.ae_hold = true;
        if (restore_frames_ == kRestoreFrames) {
            ae.ae_restart = true;
            ae.ae_start_log2 = flash_free_log2_;
        }
        restore_frames_--;
    }

    // The first frames after a stream start are not exposed properly.
    while (skip_frames_ > 0) {
        CameraV4l2::Frame skip;
        if (!v4l2_.Dequeue(&skip, kCaptureTimeoutMs)) {
            break;
        }
        v4l2_.Queue(skip.index);
        skip_frames_--;
    }

    RawFrame raw;
    YuvFrame yuv;
    const CropRegion crop = RawCrop(req.settings.crop);
    CameraV4l2::Frame frame;
    bool got_frame = false;
    if (meter_inline) {
        // The metering's frames are not output: statistics and 3A only.
        DrainStaleFrames();
        const IspRequest request = IspRequestOf(req.settings);
        for (flash_frames_ = 0; flash_frames_ < kFlashMeterFrames; flash_frames_++) {
            CameraV4l2::Frame meter;
            if (!v4l2_.Dequeue(&meter, kCaptureTimeoutMs)) {
                break;
            }
            FrameViews(meter, &raw, &yuv);
            Run3A(raw, yuv, crop, iq, ae, request, nullptr);
            v4l2_.Queue(meter.index);
            ae.ae_restart = false;
            ae.ae_hold = FlashMeterHolds(flash_frames_ + 1);
        }
        flash_phase_ = FlashPhase::kReady;
        ae.ae_hold = true;
        got_frame = v4l2_.Dequeue(&frame, kCaptureTimeoutMs);
        fired = true;
        led_on = true;
    } else if (still_capture) {
        // Skip frames that were already captured before this request started.
        DrainStaleFrames();
        got_frame = v4l2_.Dequeue(&frame, kCaptureTimeoutMs);
    } else {
        got_frame = v4l2_.Dequeue(&frame, kCaptureTimeoutMs);
        // What was queued already is older than this request deserves: keep
        // the newest frame only.
        CameraV4l2::Frame newer;
        while (got_frame && v4l2_.Dequeue(&newer, 0)) {
            v4l2_.Queue(frame.index);
            frame = newer;
        }
    }
    if (meter_inline) {
        // The capture is lit; nothing else needs the LED.
        flash_->Set(false);
        flash_phase_ = FlashPhase::kIdle;
        restore_frames_ = kRestoreFrames;
        led_on = false;
    }
    if (!got_frame && !meter_inline) {
        got_frame = RestartAndTake(&frame);
    }
    if (!got_frame) {
        ALOGE("camera: frame %d: no frame from %s", req.frame_number, info_.video_node.c_str());
        SendErrorResult(req);
        return;
    }
    if (still_capture || req.settings.flash_mode != logged_flash_mode_ ||
        req.settings.ae_mode != logged_ae_mode_) {
        // A still capture, and a change of the flash settings: not every
        // frame, which logged a line per frame as long as the flash was not off.
        ALOGI("camera: frame %d flash_mode=%u ae_mode=%u trigger=%u blob=%d fired=%d",
              req.frame_number, req.settings.flash_mode, req.settings.ae_mode,
              req.settings.ae_precapture_trigger, still_capture ? 1 : 0, fired ? 1 : 0);
        logged_flash_mode_ = req.settings.flash_mode;
        logged_ae_mode_ = req.settings.ae_mode;
    }
    if (req.settings.zoom_ratio != logged_zoom_ratio_ ||
        req.settings.crop != logged_crop_ || req.settings.ev_comp != logged_ev_) {
        ALOGI("camera: frame %d: zoom %.2f, crop %d,%d %dx%d, ev %.2f", req.frame_number,
              req.settings.zoom_ratio, req.settings.crop[0], req.settings.crop[1],
              req.settings.crop[2], req.settings.crop[3], req.settings.ev_comp);
        logged_zoom_ratio_ = req.settings.zoom_ratio;
        logged_crop_ = req.settings.crop;
        logged_ev_ = req.settings.ev_comp;
    }

    const int64_t timestamp_ns = frame.timestamp_ns > 0 ? frame.timestamp_ns : 0;
    FrameViews(frame, &raw, &yuv);

    // The statistics cover the request's crop region, whole.
    FrameState state;
    const uint16_t* source =
            Run3A(raw, yuv, crop, iq, ae, IspRequestOf(req.settings), &state);
    const bool filtered = !info_.isp && source != raw.data;
    if (flash_phase_ != FlashPhase::kIdle) {
        flash_frames_++;
    }
    // A second of frames: the stream is trusted again.
    if (++steady_frames_ >= kSteadyFrames) {
        steady_frames_ = 0;
        stall_restarts_ = 0;
    }
    if (filtered) {
        v4l2_.Queue(frame.index);
    }

    bool any_ok = false;
    for (OutputBuffer& output : req.outputs) {
        auto it = streams_.find(output.stream_id);
        if (it == streams_.end()) {
            output.status = AidlBufferStatus::ERROR;
            continue;
        }
        if (output.acquire_fence.ok()) {
            if (sync_wait(output.acquire_fence.get(), kFenceTimeoutMs) != 0) {
                ALOGE("camera: frame %d stream %d: acquire fence timeout", req.frame_number,
                      output.stream_id);
                output.status = AidlBufferStatus::ERROR;
                continue;
            }
            output.acquire_fence.reset();
        }
        const StreamConfig& stream = it->second;
        const CropRegion crop = StreamCrop(req.settings, stream.width, stream.height);
        const bool written =
                info_.isp
                        ? WriteIspStream(stream, yuv, crop, output.handle,
                                         req.settings.jpeg_quality, req.settings.jpeg_orientation,
                                         iq.tuning.sharpen)
                        : WriteStream(pipeline_->PlanFor(crop, stream.width, stream.height), stream,
                                      output.handle, req.settings.jpeg_quality,
                                      req.settings.jpeg_orientation, iq.tuning.sharpen);
        if (!written) {
            output.status = AidlBufferStatus::ERROR;
        } else {
            output.status = AidlBufferStatus::OK;
            any_ok = true;
        }
    }
    if (!filtered) {
        v4l2_.Queue(frame.index);
    }

    if (!any_ok) {
        SendErrorResult(req);
        return;
    }

    const uint8_t flash_state = (fired || led_on) ? ANDROID_FLASH_STATE_FIRED
                                                  : ANDROID_FLASH_STATE_READY;
    uint8_t ae_state;
    if (req.settings.ae_mode == ANDROID_CONTROL_AE_MODE_OFF) {
        ae_state = ANDROID_CONTROL_AE_STATE_INACTIVE;
    } else if (req.settings.ae_lock == ANDROID_CONTROL_AE_LOCK_ON) {
        ae_state = ANDROID_CONTROL_AE_STATE_LOCKED;
    } else if (flash_phase_ == FlashPhase::kMetering) {
        // Metering under the flash: the trigger's START and what follows,
        // until the exposure is held for the capture.
        ae_state = ANDROID_CONTROL_AE_STATE_PRECAPTURE;
    } else if (flash_phase_ == FlashPhase::kReady) {
        ae_state = flash_fires_ && auto_flash ? ANDROID_CONTROL_AE_STATE_FLASH_REQUIRED
                                              : ANDROID_CONTROL_AE_STATE_CONVERGED;
    } else if (trigger_start && !precapture_pending_) {
        precapture_pending_ = true;
        ae_state = ANDROID_CONTROL_AE_STATE_PRECAPTURE;
    } else if (precapture_pending_) {
        precapture_pending_ = false;
        ae_state = ANDROID_CONTROL_AE_STATE_CONVERGED;
    } else if (auto_flash && FlashRequired()) {
        // The auto mode will fire: what the app waits for before it captures.
        ae_state = ANDROID_CONTROL_AE_STATE_FLASH_REQUIRED;
    } else {
        ae_state = state.ae_converged ? ANDROID_CONTROL_AE_STATE_CONVERGED
                                      : ANDROID_CONTROL_AE_STATE_SEARCHING;
    }
    uint8_t awb_state;
    if (!ae.awb_auto) {
        awb_state = req.settings.awb_mode == ANDROID_CONTROL_AWB_MODE_OFF
                            ? ANDROID_CONTROL_AWB_STATE_INACTIVE
                            : ANDROID_CONTROL_AWB_STATE_LOCKED;
    } else {
        awb_state = ANDROID_CONTROL_AWB_STATE_CONVERGED;
    }

        frame_number_ = static_cast<int>(req.frame_number);
    WriteStatus(state, raw);
    NotifyShutter(req.frame_number, timestamp_ns);


    if (!callback_) {
        return;
    }
    AidlCaptureResult result;
    result.frameNumber = req.frame_number;
    result.fmqResultSize = 0;
    result.result = CameraMetadataBuilder::BuildCaptureResult(
            info_, timestamp_ns,
            static_cast<int64_t>(state.exposure_s * 1e9f),
            static_cast<int32_t>(std::lround(100.0f * state.analog_gain * state.digital_gain)),
            ae_state, awb_state, req.settings.crop_request, flash_state);
    CameraMetadataBuilder::ResultState result_state;
    result_state.zoom_ratio = req.settings.zoom_ratio;
    result_state.ae_mode = req.settings.ae_mode;
    result_state.color_correction_mode = req.settings.color_correction_mode;
    result_state.awb_mode = req.settings.awb_mode;
    result_state.af_mode = req.settings.af_mode;
    result_state.af_trigger = req.settings.af_trigger;
    result_state.ae_lock = req.settings.ae_lock;
    result_state.awb_lock = req.settings.awb_lock;
    result_state.ae_precapture_trigger = req.settings.ae_precapture_trigger;
    result_state.gains[0] = state.wb_r;
    result_state.gains[3] = state.wb_b;
    if (req.settings.color_correction_mode == ANDROID_COLOR_CORRECTION_MODE_TRANSFORM_MATRIX &&
        req.settings.has_transform) {
        for (int i = 0; i < 9; i++) {
            result_state.transform[i] = req.settings.transform[i];
        }
    } else {
        // The matrix the ISP ran with: the nearest light sources'.
        int32_t ccm[9];
        ColourMatrixFor(iq.sensor, state.wb_r, state.wb_b, iq.tuning.saturation, ccm);
        for (int i = 0; i < 9; i++) {
            result_state.transform[i] = ccm[i] / 1024.0f;
        }
    }
    CameraMetadataBuilder::AddRequestState(&result.result, result_state);
    result.partialResult = 1;
    result.inputBuffer.streamId = -1;
    result.inputBuffer.bufferId = 0;
    result.inputBuffer.status = AidlBufferStatus::OK;
    result.outputBuffers.reserve(req.outputs.size());
    for (OutputBuffer& output : req.outputs) {
        AidlStreamBuffer sb;
        sb.streamId = output.stream_id;
        sb.bufferId = output.buffer_id;
        sb.status = output.status;
        if (output.status == AidlBufferStatus::ERROR && output.acquire_fence.ok()) {
            sb.releaseFence = MakeFenceHandle(output.acquire_fence.release());
        }
        result.outputBuffers.push_back(std::move(sb));
    }
    std::vector<AidlCaptureResult> results;
    results.push_back(std::move(result));
    callback_->processCaptureResult(results);
}

}  // namespace aidl::android::hardware::camera::rockchip
