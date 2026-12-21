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
#include <cstdint>
#include <string>
#include <vector>

#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <aidl/android/hardware/camera/device/HalStream.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/Stream.h>

namespace aidl::android::hardware::camera::rockchip {

struct CameraInfo {
    int id = 0;
    std::string video_node;
    int sensor_width = 0;
    int sensor_height = 0;
    bool front = false;
    int orientation = 0;
    bool has_flash = false;
    // The frames come from the ISP (the rkisp3 driver's mainpath node, NV12)
    // and not from a raw capture node; |sensor_width| x |sensor_height| is
    // then the mode the HAL uses.
    bool isp = false;
};

class CameraMetadataBuilder {
  public:
    // Static camera characteristics reported for the given raw camera.
    static ::aidl::android::hardware::camera::device::CameraMetadata BuildCharacteristics(
            const CameraInfo& info);

    // Default capture request settings for one of the standard templates.
    static ::aidl::android::hardware::camera::device::CameraMetadata BuildDefaultRequest(
            const CameraInfo& info, ::aidl::android::hardware::camera::device::RequestTemplate type);

    // Minimal capture result metadata for a produced frame: the exposure
    // and the sensitivity it was taken with, ANDROID_CONTROL_AE_STATE_* and
    // ANDROID_CONTROL_AWB_STATE_* (ae_state, awb_state) and
    // ANDROID_FLASH_STATE_*.  The crop region is echoed back so the
    // framework can derive the current zoom ratio.
    static ::aidl::android::hardware::camera::device::CameraMetadata BuildCaptureResult(
            const CameraInfo& info, int64_t timestamp_ns, int64_t exposure_ns,
            int32_t sensitivity, uint8_t ae_state, uint8_t awb_state,
            const std::array<int32_t, 4>& crop_region, uint8_t flash_state);

    // What a frame was taken with, beyond the exposure: added to a result.
    // An app's capture sequence reads the 3A modes and the triggers back
    // (CameraX waits for AF and AWB modes before it captures), so they are in
    // every result.
    struct ResultState {
        float zoom_ratio = 1.0f;
        uint8_t ae_mode = 1;   // ANDROID_CONTROL_AE_MODE_*
        uint8_t color_correction_mode = 1;  // ANDROID_COLOR_CORRECTION_MODE_*
        float gains[4] = {1.0f, 1.0f, 1.0f, 1.0f};  // R, Ge, Gb, B
        // The colour matrix that was applied, rows R, G, B, 1 is unity.
        float transform[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        uint8_t awb_mode = 1;      // ANDROID_CONTROL_AWB_MODE_*
        uint8_t af_mode = 0;       // ANDROID_CONTROL_AF_MODE_OFF
        uint8_t af_trigger = 0;    // ANDROID_CONTROL_AF_TRIGGER_*
        uint8_t ae_lock = 0;       // ANDROID_CONTROL_AE_LOCK_*
        uint8_t awb_lock = 0;      // ANDROID_CONTROL_AWB_LOCK_*
        uint8_t ae_precapture_trigger = 0;  // ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_*
    };
    // The zoom ratio, the 3A modes and the colour correction of the frame.
    static void AddRequestState(::aidl::android::hardware::camera::device::CameraMetadata* md,
                               const ResultState& state);
    // The exposure compensation step's denominator (1/6 stop).
    static constexpr int32_t kEvCompStepDenominator = 6;
    // Session characteristics for a stream configuration: only the digital
    // zoom keys (and no other public tags).
    static ::aidl::android::hardware::camera::device::CameraMetadata BuildSessionCharacteristics(
            const CameraInfo& info);

    // Validates/overrides one requested output stream.
    static bool OverrideStream(const CameraInfo& info,
                               const ::aidl::android::hardware::camera::device::Stream& stream,
                               ::aidl::android::hardware::camera::device::HalStream* hal);
};

}  // namespace aidl::android::hardware::camera::rockchip
