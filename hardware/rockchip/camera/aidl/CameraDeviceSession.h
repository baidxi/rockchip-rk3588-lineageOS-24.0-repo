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

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <android-base/unique_fd.h>
#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>
#include <aidl/android/hardware/graphics/common/Dataspace.h>
#include <aidl/android/hardware/graphics/common/PixelFormat.h>

#include "BufferCache.h"
#include "CameraIq.h"
#include "CameraMetadataBuilder.h"
#include "CameraV4l2.h"
#include "IspCapture.h"
#include "IspPipeline.h"
#include "ImageProcessor.h"
#include "SensorExposureV4l2.h"

namespace aidl::android::hardware::camera::rockchip {

using AidlBufferCache = ::aidl::android::hardware::camera::device::BufferCache;
using AidlBufferStatus = ::aidl::android::hardware::camera::device::BufferStatus;
using AidlCameraMetadata = ::aidl::android::hardware::camera::device::CameraMetadata;
using AidlCameraOfflineSessionInfo = ::aidl::android::hardware::camera::device::CameraOfflineSessionInfo;
using AidlCaptureRequest = ::aidl::android::hardware::camera::device::CaptureRequest;
using AidlCaptureResult = ::aidl::android::hardware::camera::device::CaptureResult;
using AidlConfigureStreamsRet = ::aidl::android::hardware::camera::device::ConfigureStreamsRet;
using AidlHalStream = ::aidl::android::hardware::camera::device::HalStream;
using AidlICameraDeviceCallback = ::aidl::android::hardware::camera::device::ICameraDeviceCallback;
using AidlICameraOfflineSession = ::aidl::android::hardware::camera::device::ICameraOfflineSession;
using AidlRequestTemplate = ::aidl::android::hardware::camera::device::RequestTemplate;
using AidlStream = ::aidl::android::hardware::camera::device::Stream;
using AidlStreamBuffer = ::aidl::android::hardware::camera::device::StreamBuffer;
using AidlStreamConfiguration = ::aidl::android::hardware::camera::device::StreamConfiguration;
using AidlStreamConfigurationMode = ::aidl::android::hardware::camera::device::StreamConfigurationMode;
using AidlMQDescriptor =
        ::aidl::android::hardware::common::fmq::MQDescriptor<int8_t,
                                                              ::aidl::android::hardware::common::fmq::SynchronizedReadWrite>;
using AidlNativeHandle = ::aidl::android::hardware::common::NativeHandle;
using AidlDataspace = ::aidl::android::hardware::graphics::common::Dataspace;
using AidlPixelFormat = ::aidl::android::hardware::graphics::common::PixelFormat;

class FlashController;
class ThreadPool;

// ICameraDeviceSession for one raw V4L2 camera node.
//
// Capture requests are converted on a worker thread: the newest frame of
// rk-vicap goes through the software ISP (RawPipeline: AE, AWB, temporal
// noise reduction, demosaic and scaling with the camera's IQ), into every
// requested output stream, the bands of an output on a thread pool.  The
// result metadata echoes the crop region so the framework can report the
// zoom ratio.  Flash and torch are driven through the GPIO LED of the back
// camera.
class CameraDeviceSession : public ::aidl::android::hardware::camera::device::BnCameraDeviceSession {
  public:
    CameraDeviceSession(const CameraInfo& info,
                        const std::shared_ptr<AidlICameraDeviceCallback>& callback,
                        const std::shared_ptr<FlashController>& flash,
                        const std::shared_ptr<IqStore>& iq, std::function<void()> on_closed);
    ~CameraDeviceSession() override;

    // ICameraDeviceSession
    ::ndk::ScopedAStatus close() override;
    ::ndk::ScopedAStatus configureStreams(const AidlStreamConfiguration& requestedConfiguration,
                                          std::vector<AidlHalStream>* _aidl_return) override;
    ::ndk::ScopedAStatus configureStreamsV2(const AidlStreamConfiguration& requestedConfiguration,
                                            AidlConfigureStreamsRet* _aidl_return) override;
    ::ndk::ScopedAStatus constructDefaultRequestSettings(
            AidlRequestTemplate type, AidlCameraMetadata* _aidl_return) override;
    ::ndk::ScopedAStatus flush() override;
    ::ndk::ScopedAStatus getCaptureRequestMetadataQueue(
            AidlMQDescriptor* _aidl_return) override;
    ::ndk::ScopedAStatus getCaptureResultMetadataQueue(
            AidlMQDescriptor* _aidl_return) override;
    ::ndk::ScopedAStatus isReconfigurationRequired(
            const AidlCameraMetadata& oldSessionParams,
            const AidlCameraMetadata& newSessionParams, bool* _aidl_return) override;
    ::ndk::ScopedAStatus processCaptureRequest(
            const std::vector<AidlCaptureRequest>& requests,
            const std::vector<AidlBufferCache>& cachesToRemove,
            int32_t* _aidl_return) override;
    ::ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t>& streamIds,
                                           int32_t streamConfigCounter) override;
    ::ndk::ScopedAStatus switchToOffline(
            const std::vector<int32_t>& streamsToKeep,
            AidlCameraOfflineSessionInfo* offlineSessionInfo,
            std::shared_ptr<AidlICameraOfflineSession>* _aidl_return) override;
    ::ndk::ScopedAStatus repeatingRequestEnd(int32_t frameNumber,
                                             const std::vector<int32_t>& streamIds) override;

  private:
    struct StreamConfig {
        int32_t id = 0;
        int32_t width = 0;
        int32_t height = 0;
        AidlPixelFormat format = AidlPixelFormat::IMPLEMENTATION_DEFINED;
        AidlDataspace data_space = AidlDataspace::UNKNOWN;
        int32_t buffer_size = 0;
        int32_t max_buffers = 4;
    };

    struct OutputBuffer {
        int32_t stream_id = 0;
        int64_t buffer_id = 0;
        buffer_handle_t handle = nullptr;
        ::android::base::unique_fd acquire_fence;
        AidlBufferStatus status = AidlBufferStatus::OK;
    };

    struct RequestSettings {
        std::array<int32_t, 4> crop = {0, 0, 0, 0};
        int32_t jpeg_orientation = 0;
        uint8_t jpeg_quality = 90;
        uint8_t flash_mode = 0;
        uint8_t ae_mode = 0;
        uint8_t ae_precapture_trigger = 0;
        uint8_t awb_mode = 0;
        uint8_t ae_lock = 0;
        uint8_t awb_lock = 0;
        uint8_t af_mode = 0;        // ANDROID_CONTROL_AF_MODE_OFF
        uint8_t af_trigger = 0;     // ANDROID_CONTROL_AF_TRIGGER_IDLE
        float ev_comp = 0.0f;       // stops
        std::array<int32_t, 2> fps_range = {15, 30};
        // What the request asked for in its own coordinates: the crop region
        // and the zoom ratio it is in (|crop| is the same region in the
        // sensor's coordinates, with the zoom applied).
        std::array<int32_t, 4> crop_request = {0, 0, 0, 0};
        float zoom_ratio = 1.0f;
        // Colour: FAST is automatic; TRANSFORM_MATRIX takes the gains and
        // the transform below.
        uint8_t color_correction_mode = 0;
        bool has_gains = false;
        float gains[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        bool has_transform = false;
        float transform[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        // AE off: the exposure time and the sensitivity asked for.
        bool manual_exposure = false;
        int64_t exposure_ns = 33333333;
        int32_t sensitivity = 100;
    };

    struct Request {
        int32_t frame_number = 0;
        RequestSettings settings;
        std::vector<OutputBuffer> outputs;
    };

    bool Configure(const AidlStreamConfiguration& config, std::vector<AidlHalStream>* hal_streams);
    void StopStreaming();
    void StartWorker();
    void StopWorker();
    void WorkerLoop();
    void FinishRequest();

    bool PrepareRequest(const AidlCaptureRequest& aidl, Request* out);
    bool ParseSettings(const AidlCameraMetadata& md, RequestSettings* out) const;
    void NormalizeCrop(RequestSettings* settings) const;

    void ProcessRequest(Request& req);
    // The statistics and the 3A of one frame, whatever becomes of it.  The
    // raw pipeline's filtered copy of the frame (null for the ISP).
    const uint16_t* Run3A(const RawFrame& raw, const YuvFrame& yuv, const CropRegion& crop,
                          const CameraIq& iq, const AeRequest& ae, const IspRequest& request,
                          FrameState* state);
    // The raw and the ISP views of a captured frame.
    void FrameViews(const CameraV4l2::Frame& frame, RawFrame* raw, YuvFrame* yuv) const;
    // Whether the scene is dark enough for the flash to matter: the exposure
    // the AE needs without it.
    bool FlashRequired() const;
    // Metering under the flash begins: the LED on, the AE from |kFlashStartLog2|.
    // |EndFlash| puts the LED out; the exposure returns to what it was
    // (|restore_frames_| frames).
    void StartFlash();
    void EndFlash();
    // The frames of the metering on which the AE makes no step.
    static bool FlashMeterHolds(int frame);
    // Writes the 3A state of the camera for the tuning tools (twice a second).
    void WriteStatus(const FrameState& state, const RawFrame& raw);
    // Fills one output buffer from the plan.  A sharpen amount above zero
    // renders through scratch first.
    bool WriteStream(const RawPipeline::Plan& plan, const StreamConfig& stream,
                     buffer_handle_t handle, uint8_t jpeg_quality, int32_t jpeg_orientation,
                     float sharpen);
    // The same from a frame of the ISP.
    bool WriteIspStream(const StreamConfig& stream, const YuvFrame& frame, const CropRegion& crop,
                       buffer_handle_t handle, uint8_t jpeg_quality, int32_t jpeg_orientation,
                       float sharpen);
    // A JPEG into a BLOB buffer, with its header at the buffer's end.
    bool WriteJpeg(const std::vector<uint8_t>& jpeg, const StreamConfig& stream,
                   buffer_handle_t handle);
    // The request's colour and exposure settings for the ISP pipeline.
    IspRequest IspRequestOf(const RequestSettings& settings) const;
    // Opens the ISP's mainpath for the configured streams (the ISP cameras).
    bool ConfigureIsp();
    // The request's crop region in raw coordinates.
    CropRegion RawCrop(const std::array<int32_t, 4>& region) const;
    // The crop of a stream: that region cut to the stream's aspect ratio.
    CropRegion StreamCrop(const RequestSettings& settings, int out_width, int out_height) const;
    void DrainStaleFrames();
    // The stream stopped delivering frames: started again and the next frame
    // taken.  False when it may not be started again.
    bool RestartAndTake(CameraV4l2::Frame* frame);

    void NotifyShutter(int32_t frame_number, int64_t timestamp_ns);
    void NotifyError(int32_t frame_number, int32_t stream_id,
                     ::aidl::android::hardware::camera::device::ErrorCode code);
    void SendErrorResult(Request& req);

    static ::ndk::ScopedAStatus ErrorStatus(
            ::aidl::android::hardware::camera::common::Status status);

    const CameraInfo info_;
    std::shared_ptr<AidlICameraDeviceCallback> callback_;
    std::shared_ptr<FlashController> flash_;
    std::shared_ptr<IqStore> iq_;
    std::function<void()> on_closed_;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Request> queue_;
    size_t inflight_ = 0;
    bool flushing_ = false;
    bool stopping_ = false;
    bool closed_ = false;
    std::thread worker_;

    std::map<int32_t, StreamConfig> streams_;
    std::unique_ptr<BufferCache> buffers_;
    CameraV4l2 v4l2_;
    std::unique_ptr<SensorExposureV4l2> sensor_;
    std::unique_ptr<RawPipeline> pipeline_;
    std::unique_ptr<IspPipeline> isp_;
    bool streaming_ = false;
    bool request_torch_on_ = false;
    bool precapture_pending_ = false;
    // The flash, as the Camera2 AE precapture runs it: with the trigger's
    // start the LED lights the scene and the AE measures it (kMetering); the
    // exposure is then held for the still capture (kReady), and the trigger's
    // cancel puts the LED out.  A still capture that asks for the flash
    // without a metering in front meters inline.
    enum class FlashPhase : uint8_t { kIdle, kMetering, kReady };
    FlashPhase flash_phase_ = FlashPhase::kIdle;
    int flash_frames_ = 0;        // frames since the metering began
    bool flash_fires_ = false;    // the still capture lights the LED
    float flash_free_log2_ = 0.0f;  // the exposure before the flash (AE units)
    int restore_frames_ = 0;        // frames still to hold after the exposure returned to it
    int stall_restarts_ = 0;        // without a quiet second in between
    int steady_frames_ = 0;         // frames since the last start of the stream
    int32_t stream_config_counter_ = 0;
    int skip_frames_ = 0;
    int frame_number_ = 0;
    // The flash settings of the last frame, to log a change and not every frame.
    uint8_t logged_flash_mode_ = 0xff;
    uint8_t logged_ae_mode_ = 0xff;
    float logged_zoom_ratio_ = 0.0f;
    std::array<int32_t, 4> logged_crop_ = {0, 0, 0, 0};
    float logged_ev_ = 0.0f;

    // The AE of the latest frame, for the result metadata and the flash.
    FrameState frame_state_;
    uint8_t frame_ae_mode_ = 0;
    uint8_t frame_ae_lock_ = 0;
    uint8_t frame_awb_lock_ = 0;
    std::vector<uint8_t> scratch_;
    std::chrono::steady_clock::time_point status_time_;
    int status_frames_ = 0;
    bool status_failed_ = false;


    RequestSettings last_settings_;
    bool have_last_settings_ = false;
};

}  // namespace aidl::android::hardware::camera::rockchip
