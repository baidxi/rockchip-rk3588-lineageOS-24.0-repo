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

#include "CameraMetadataBuilder.h"

#include <algorithm>
#include <array>
#include <vector>

#include <CameraMetadata.h>
#include <log/log.h>
#include <system/camera_metadata.h>

namespace aidl::android::hardware::camera::rockchip {

namespace {

using ::aidl::android::hardware::camera::device::CameraMetadata;
using ::aidl::android::hardware::camera::device::HalStream;
using ::aidl::android::hardware::camera::device::RequestTemplate;
using ::aidl::android::hardware::camera::device::Stream;
using ::aidl::android::hardware::camera::device::StreamRotation;
using ::aidl::android::hardware::camera::device::StreamType;
using ::aidl::android::hardware::graphics::common::BufferUsage;
using ::aidl::android::hardware::graphics::common::Dataspace;
using ::aidl::android::hardware::graphics::common::PixelFormat;
using ::android::OK;
using HelperMetadata = ::android::hardware::camera::common::helper::CameraMetadata;

constexpr int64_t kFrameDurationNs = 33333333;   // 30 fps
// The exposure compensation: 1/6 stop steps over three stops either way.
constexpr int32_t kEvCompStepDenominator = CameraMetadataBuilder::kEvCompStepDenominator;
constexpr int32_t kEvCompRange = 3 * kEvCompStepDenominator;
constexpr int32_t kJpegMaxSize = 8 * 1024 * 1024;
constexpr int32_t kMinJpegBufferSize = 512 * 1024;
constexpr float kMaxDigitalZoom = 4.0f;

CameraMetadata Serialize(HelperMetadata* md) {
    CameraMetadata result;
    const camera_metadata_t* raw = md->getAndLock();
    if (raw == nullptr) {
        return result;
    }
    const size_t size = get_camera_metadata_size(raw);
    const auto* bytes = reinterpret_cast<const uint8_t*>(raw);
    result.metadata.assign(bytes, bytes + size);
    md->unlock(raw);
    return result;
}

void PutU8(HelperMetadata* md, uint32_t tag, uint8_t value) {
    if (md->update(tag, &value, 1) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

void PutI32(HelperMetadata* md, uint32_t tag, int32_t value) {
    if (md->update(tag, &value, 1) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

void PutI64(HelperMetadata* md, uint32_t tag, int64_t value) {
    if (md->update(tag, &value, 1) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

void PutF32(HelperMetadata* md, uint32_t tag, float value) {
    if (md->update(tag, &value, 1) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

template <typename T, size_t N>
void PutArray(HelperMetadata* md, uint32_t tag, const T (&values)[N]) {
    if (md->update(tag, values, N) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

void PutU8List(HelperMetadata* md, uint32_t tag, std::initializer_list<uint8_t> values) {
    const std::vector<uint8_t> data(values);
    if (md->update(tag, data.data(), data.size()) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

void PutI32List(HelperMetadata* md, uint32_t tag, std::initializer_list<int32_t> values) {
    const std::vector<int32_t> data(values);
    if (md->update(tag, data.data(), data.size()) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

void PutI64List(HelperMetadata* md, uint32_t tag, const std::vector<int64_t>& data) {
    if (md->update(tag, data.data(), data.size()) != OK) {
        ALOGE("camera: failed to set metadata tag 0x%x", tag);
    }
}

const std::vector<uint32_t>& RequestKeyTags() {
    static const std::vector<uint32_t> kKeys = {
            ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
            ANDROID_COLOR_CORRECTION_GAINS,
            ANDROID_COLOR_CORRECTION_MODE,
            ANDROID_COLOR_CORRECTION_TRANSFORM,
            ANDROID_CONTROL_AE_ANTIBANDING_MODE,
            ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
            ANDROID_CONTROL_AE_LOCK,
            ANDROID_CONTROL_AE_MODE,
            ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
            ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
            ANDROID_CONTROL_AF_MODE,
            ANDROID_CONTROL_AF_TRIGGER,
            ANDROID_CONTROL_AWB_LOCK,
            ANDROID_CONTROL_AWB_MODE,
            ANDROID_CONTROL_CAPTURE_INTENT,
            ANDROID_CONTROL_EFFECT_MODE,
            ANDROID_CONTROL_MODE,
            ANDROID_CONTROL_SCENE_MODE,
            ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
            ANDROID_CONTROL_ZOOM_RATIO,
            ANDROID_EDGE_MODE,
            ANDROID_FLASH_MODE,
            ANDROID_HOT_PIXEL_MODE,
            ANDROID_JPEG_ORIENTATION,
            ANDROID_JPEG_QUALITY,
            ANDROID_JPEG_THUMBNAIL_QUALITY,
            ANDROID_JPEG_THUMBNAIL_SIZE,
            ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
            ANDROID_NOISE_REDUCTION_MODE,
            ANDROID_SCALER_CROP_REGION,
            ANDROID_SENSOR_EXPOSURE_TIME,
            ANDROID_SENSOR_SENSITIVITY,
            ANDROID_SHADING_MODE,
            ANDROID_STATISTICS_FACE_DETECT_MODE,
            ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
            ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
            ANDROID_TONEMAP_MODE,
    };
    return kKeys;
}

const std::vector<uint32_t>& ResultKeyTags() {
    static const std::vector<uint32_t> kKeys = {
            ANDROID_COLOR_CORRECTION_GAINS,
            ANDROID_COLOR_CORRECTION_MODE,
            ANDROID_COLOR_CORRECTION_TRANSFORM,
            ANDROID_CONTROL_AE_LOCK,
            ANDROID_CONTROL_AE_MODE,
            ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
            ANDROID_CONTROL_AE_STATE,
            ANDROID_CONTROL_AF_MODE,
            ANDROID_CONTROL_AF_STATE,
            ANDROID_CONTROL_AF_TRIGGER,
            ANDROID_CONTROL_AWB_LOCK,
            ANDROID_CONTROL_AWB_MODE,
            ANDROID_CONTROL_AWB_STATE,
            ANDROID_CONTROL_ZOOM_RATIO,
            ANDROID_FLASH_STATE,
            ANDROID_LENS_STATE,
            ANDROID_SCALER_CROP_REGION,
            ANDROID_SENSOR_EXPOSURE_TIME,
            ANDROID_SENSOR_SENSITIVITY,
            ANDROID_SENSOR_TIMESTAMP,
            ANDROID_STATISTICS_FACE_DETECT_MODE,
            ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
            ANDROID_STATISTICS_SCENE_FLICKER,
    };
    return kKeys;
}

bool HasUsage(uint64_t usage, BufferUsage flag) {
    return (usage & static_cast<uint64_t>(flag)) != 0;
}

}  // namespace

CameraMetadata CameraMetadataBuilder::BuildCharacteristics(const CameraInfo& info) {
    HelperMetadata md(160, 4096);
    std::vector<uint32_t> tags;

    auto u8 = [&](uint32_t tag, uint8_t value) {
        PutU8(&md, tag, value);
        tags.push_back(tag);
    };
    auto i32 = [&](uint32_t tag, int32_t value) {
        PutI32(&md, tag, value);
        tags.push_back(tag);
    };
    auto i64 = [&](uint32_t tag, int64_t value) {
        PutI64(&md, tag, value);
        tags.push_back(tag);
    };
    auto f32 = [&](uint32_t tag, float value) {
        PutF32(&md, tag, value);
        tags.push_back(tag);
    };
    auto u8_list = [&](uint32_t tag, std::initializer_list<uint8_t> values) {
        PutU8List(&md, tag, values);
        tags.push_back(tag);
    };
    auto i32_list = [&](uint32_t tag, std::initializer_list<int32_t> values) {
        PutI32List(&md, tag, values);
        tags.push_back(tag);
    };

    // Color correction / edge / noise reduction / tonemap / shading.
    u8_list(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
            {ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF});
    u8_list(ANDROID_EDGE_AVAILABLE_EDGE_MODES, {ANDROID_EDGE_MODE_OFF});
    u8_list(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
            {ANDROID_NOISE_REDUCTION_MODE_OFF});
    u8_list(ANDROID_HOT_PIXEL_AVAILABLE_HOT_PIXEL_MODES, {ANDROID_HOT_PIXEL_MODE_OFF});
    u8_list(ANDROID_SHADING_AVAILABLE_MODES, {ANDROID_SHADING_MODE_OFF});
    u8_list(ANDROID_TONEMAP_AVAILABLE_TONE_MAP_MODES, {ANDROID_TONEMAP_MODE_FAST});

    // 3A controls (software only; AE/AWB are applied while converting frames).
    u8_list(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
            {ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF, ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO});
    // With a flash unit the two flash AE modes: an app (CameraX) sends them
    // only to a camera that lists them, and otherwise captures without flash.
    if (info.has_flash) {
        u8_list(ANDROID_CONTROL_AE_AVAILABLE_MODES,
                {ANDROID_CONTROL_AE_MODE_ON, ANDROID_CONTROL_AE_MODE_OFF,
                 ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH, ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH});
    } else {
        u8_list(ANDROID_CONTROL_AE_AVAILABLE_MODES,
                {ANDROID_CONTROL_AE_MODE_ON, ANDROID_CONTROL_AE_MODE_OFF});
    }
    i32_list(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, {30, 30, 15, 30});
    // In steps of 1/6 stop, three stops either way: the app's slider maps its
    // whole length onto this range, and more stops made its smallest move a
    // visible jump.
    i32_list(ANDROID_CONTROL_AE_COMPENSATION_RANGE, {-kEvCompRange, kEvCompRange});
    {
        const camera_metadata_rational_t step = {1, kEvCompStepDenominator};
        md.update(ANDROID_CONTROL_AE_COMPENSATION_STEP, &step, 1);
        tags.push_back(ANDROID_CONTROL_AE_COMPENSATION_STEP);
    }
    u8(ANDROID_CONTROL_AE_LOCK_AVAILABLE, ANDROID_CONTROL_AE_LOCK_AVAILABLE_TRUE);
    u8_list(ANDROID_CONTROL_AF_AVAILABLE_MODES, {ANDROID_CONTROL_AF_MODE_OFF});
    u8_list(ANDROID_CONTROL_AWB_AVAILABLE_MODES,
            {ANDROID_CONTROL_AWB_MODE_AUTO, ANDROID_CONTROL_AWB_MODE_OFF});
    u8(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE);
    u8_list(ANDROID_CONTROL_AVAILABLE_EFFECTS, {ANDROID_CONTROL_EFFECT_MODE_OFF});
    u8_list(ANDROID_CONTROL_AVAILABLE_MODES, {ANDROID_CONTROL_MODE_AUTO});
    u8_list(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, {ANDROID_CONTROL_SCENE_MODE_DISABLED});
    u8_list(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
            {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF});
    i32_list(ANDROID_CONTROL_MAX_REGIONS, {0, 0, 0});

    // Flash (GPIO LED on the back camera; binary on/off so strength is 1).
    if (info.has_flash) {
        u8(ANDROID_FLASH_INFO_AVAILABLE, ANDROID_FLASH_INFO_AVAILABLE_TRUE);
        i32(ANDROID_FLASH_INFO_STRENGTH_MAXIMUM_LEVEL, 1);
        i32(ANDROID_FLASH_INFO_STRENGTH_DEFAULT_LEVEL, 1);
        i32(ANDROID_FLASH_SINGLE_STRENGTH_MAX_LEVEL, 1);
        i32(ANDROID_FLASH_SINGLE_STRENGTH_DEFAULT_LEVEL, 1);
        i32(ANDROID_FLASH_TORCH_STRENGTH_MAX_LEVEL, 1);
        i32(ANDROID_FLASH_TORCH_STRENGTH_DEFAULT_LEVEL, 1);
    } else {
        u8(ANDROID_FLASH_INFO_AVAILABLE, ANDROID_FLASH_INFO_AVAILABLE_FALSE);
    }

    // Hardware level and capabilities.
    u8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED);
    u8(ANDROID_INFO_DEVICE_TYPE, ANDROID_INFO_DEVICE_TYPE_BUILT_IN);
    u8_list(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
            {ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE});

    // JPEG still capture.
    i32_list(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, {0, 0});
    i32(ANDROID_JPEG_MAX_SIZE, kJpegMaxSize);

    // Lens (fixed focus).
    u8(ANDROID_LENS_FACING,
       info.front ? ANDROID_LENS_FACING_FRONT : ANDROID_LENS_FACING_BACK);
    f32(ANDROID_LENS_INFO_AVAILABLE_APERTURES, 2.0f);
    f32(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, 3.5f);
    u8_list(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
            {ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF});
    u8(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
       ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_APPROXIMATE);
    f32(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, 0.0f);
    f32(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, 0.0f);
    i32_list(ANDROID_LENS_INFO_SHADING_MAP_SIZE, {17, 13});

    // Request bookkeeping.
    i32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, 0);
    i32_list(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, {0, 2, 1});
    i32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, 1);
    u8(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, 4);

    // Scaler stream configurations and frame durations.
    {
        std::vector<int32_t> stream_configs;
        std::vector<int64_t> min_durations;
        std::vector<int64_t> stall_durations;

        const int32_t formats[] = {
                // The framework requires at least one IMPLEMENTATION_DEFINED
                // entry in the stream configuration map (it is what Preview
                // and VideoCapture surfaces request).  It is overridden to
                // YCBCR_420_888 or RGBA_8888 in HalStream.
                static_cast<int32_t>(PixelFormat::IMPLEMENTATION_DEFINED),
                static_cast<int32_t>(PixelFormat::YCBCR_420_888),
                static_cast<int32_t>(PixelFormat::RGBA_8888),
                static_cast<int32_t>(PixelFormat::BLOB),
        };
        std::vector<std::pair<int32_t, int32_t>> resolutions = {
                {info.sensor_width, info.sensor_height},
        };
        const std::pair<int32_t, int32_t> previews[] = {
                {1920, 1080}, {1280, 720}, {640, 480}, {320, 240},
        };
        for (const auto& res : previews) {
            if (res.first <= info.sensor_width && res.second <= info.sensor_height &&
                res != resolutions.front()) {
                resolutions.push_back(res);
            }
        }

        for (const auto& res : resolutions) {
            for (const int32_t format : formats) {
                stream_configs.insert(stream_configs.end(),
                                      {format, res.first, res.second,
                                       ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT});
                min_durations.insert(min_durations.end(),
                                     {format, res.first, res.second, kFrameDurationNs});
                stall_durations.insert(stall_durations.end(),
                                       {format, res.first, res.second,
                                        format == static_cast<int32_t>(PixelFormat::BLOB)
                                                ? kFrameDurationNs
                                                : 0});
            }
        }

        if (md.update(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, stream_configs.data(),
                      stream_configs.size()) != OK) {
            ALOGE("camera: failed to set stream configurations");
        }
        tags.push_back(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS);
        if (md.update(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, min_durations.data(),
                      min_durations.size()) != OK) {
            ALOGE("camera: failed to set min frame durations");
        }
        tags.push_back(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
        PutI64List(&md, ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stall_durations);
        tags.push_back(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS);
    }
    // Digital zoom only: the framework converts a zoom ratio into a
    // SCALER_CROP_REGION request (there is no optical zoom range here) and
    // expects the HAL to crop+scale from that region.
    f32(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, kMaxDigitalZoom);
    u8(ANDROID_SCALER_CROPPING_TYPE, ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY);

    // Sensor characteristics.
    i32(ANDROID_SENSOR_ORIENTATION, info.orientation);
    i32_list(ANDROID_SENSOR_BLACK_LEVEL_PATTERN, {64, 64, 64, 64});
    u8(ANDROID_SENSOR_REFERENCE_ILLUMINANT1, ANDROID_SENSOR_REFERENCE_ILLUMINANT1_D50);
    i32_list(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
             {0, 0, info.sensor_width, info.sensor_height});
    i32_list(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, {info.sensor_width, info.sensor_height});
    i32_list(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE,
             {0, 0, info.sensor_width, info.sensor_height});
    {
        const float physical[2] = {static_cast<float>(info.sensor_width) * 0.0014f,
                                   static_cast<float>(info.sensor_height) * 0.0014f};
        PutArray(&md, ANDROID_SENSOR_INFO_PHYSICAL_SIZE, physical);
        tags.push_back(ANDROID_SENSOR_INFO_PHYSICAL_SIZE);
    }
    u8(ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT,
       ANDROID_SENSOR_INFO_COLOR_FILTER_ARRANGEMENT_BGGR);
    {
        const int64_t exposure[2] = {100000, 100000000};
        PutArray(&md, ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, exposure);
        tags.push_back(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE);
    }
    i64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, 100000000);
    // ISO 100 at 1x analog gain; the front sensor's analog gain ends at 8x.
    i32_list(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE,
             {100, info.front ? 12800 : 25600});
    i32(ANDROID_SENSOR_INFO_WHITE_LEVEL, 1023);
    // rk-vicap timestamps are CLOCK_BOOTTIME, the camera API REALTIME base.
    u8(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME);
    i32(ANDROID_SENSOR_MAX_ANALOG_SENSITIVITY, info.front ? 800 : 1600);
    i32_list(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES,
             {ANDROID_SENSOR_TEST_PATTERN_MODE_OFF});

    // Statistics.
    u8_list(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
            {ANDROID_STATISTICS_FACE_DETECT_MODE_OFF});
    u8_list(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
            {ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF});
    u8_list(ANDROID_STATISTICS_INFO_AVAILABLE_LENS_SHADING_MAP_MODES,
            {ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF});
    i32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, 0);

    // Synchronization.
    i32(ANDROID_SYNC_MAX_LATENCY, ANDROID_SYNC_MAX_LATENCY_PER_FRAME_CONTROL);

    // Available key lists (the framework uses these for the Java API surface).
    {
        std::vector<int32_t> request_keys;
        for (uint32_t tag : RequestKeyTags()) {
            request_keys.push_back(static_cast<int32_t>(tag));
        }
        std::sort(request_keys.begin(), request_keys.end());
        if (md.update(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, request_keys.data(),
                      request_keys.size()) != OK) {
            ALOGE("camera: failed to set available request keys");
        }
        tags.push_back(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS);

        std::vector<int32_t> result_keys;
        for (uint32_t tag : ResultKeyTags()) {
            result_keys.push_back(static_cast<int32_t>(tag));
        }
        std::sort(result_keys.begin(), result_keys.end());
        if (md.update(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, result_keys.data(),
                      result_keys.size()) != OK) {
            ALOGE("camera: failed to set available result keys");
        }
        tags.push_back(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS);

        tags.push_back(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS);
        std::vector<int32_t> characteristic_keys;
        characteristic_keys.reserve(tags.size());
        for (uint32_t tag : tags) {
            characteristic_keys.push_back(static_cast<int32_t>(tag));
        }
        std::sort(characteristic_keys.begin(), characteristic_keys.end());
        characteristic_keys.erase(
                std::unique(characteristic_keys.begin(), characteristic_keys.end()),
                characteristic_keys.end());
        if (md.update(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, characteristic_keys.data(),
                      characteristic_keys.size()) != OK) {
            ALOGE("camera: failed to set available characteristics keys");
        }
    }

    return Serialize(&md);
}

CameraMetadata CameraMetadataBuilder::BuildDefaultRequest(const CameraInfo& info,
                                                          RequestTemplate type) {
    HelperMetadata md(64, 512);
    int32_t capture_intent;
    switch (type) {
        case RequestTemplate::PREVIEW:
            capture_intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
            break;
        case RequestTemplate::STILL_CAPTURE:
            capture_intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
            break;
        case RequestTemplate::VIDEO_RECORD:
            capture_intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
            break;
        case RequestTemplate::VIDEO_SNAPSHOT:
            capture_intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT;
            break;
        default:
            ALOGE("camera: unsupported request template %d", static_cast<int>(type));
            return CameraMetadata();
    }

    PutU8(&md, ANDROID_CONTROL_CAPTURE_INTENT, static_cast<uint8_t>(capture_intent));
    PutU8(&md, ANDROID_CONTROL_MODE, ANDROID_CONTROL_MODE_AUTO);
    PutU8(&md, ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    PutU8(&md, ANDROID_CONTROL_AE_ANTIBANDING_MODE,
          ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO);
    PutI32(&md, ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, 0);
    PutU8(&md, ANDROID_CONTROL_AE_LOCK, ANDROID_CONTROL_AE_LOCK_OFF);
    PutU8(&md, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER,
          ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE);
    {
        const int32_t fps_range[2] = {30, 30};
        PutArray(&md, ANDROID_CONTROL_AE_TARGET_FPS_RANGE, fps_range);
    }
    PutU8(&md, ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
    PutU8(&md, ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    PutU8(&md, ANDROID_CONTROL_AWB_MODE, ANDROID_CONTROL_AWB_MODE_AUTO);
    PutU8(&md, ANDROID_CONTROL_AWB_LOCK, ANDROID_CONTROL_AWB_LOCK_OFF);
    {
        PutU8(&md, ANDROID_COLOR_CORRECTION_MODE, ANDROID_COLOR_CORRECTION_MODE_FAST);
        const float gains[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        PutArray(&md, ANDROID_COLOR_CORRECTION_GAINS, gains);
        const camera_metadata_rational_t transform[9] = {{1, 1}, {0, 1}, {0, 1}, {0, 1}, {1, 1},
                                                          {0, 1}, {0, 1}, {0, 1}, {1, 1}};
        PutArray(&md, ANDROID_COLOR_CORRECTION_TRANSFORM, transform);
        PutF32(&md, ANDROID_CONTROL_ZOOM_RATIO, 1.0f);
        PutI64(&md, ANDROID_SENSOR_EXPOSURE_TIME, kFrameDurationNs);
        PutI32(&md, ANDROID_SENSOR_SENSITIVITY, 100);
    }
    PutU8(&md, ANDROID_CONTROL_EFFECT_MODE, ANDROID_CONTROL_EFFECT_MODE_OFF);
    PutU8(&md, ANDROID_CONTROL_SCENE_MODE, ANDROID_CONTROL_SCENE_MODE_DISABLED);
    PutU8(&md, ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
          ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF);
    PutU8(&md, ANDROID_FLASH_MODE, ANDROID_FLASH_MODE_OFF);
    PutI32(&md, ANDROID_JPEG_ORIENTATION, 0);
    PutU8(&md, ANDROID_JPEG_QUALITY, 90);
    PutU8(&md, ANDROID_JPEG_THUMBNAIL_QUALITY, 90);
    {
        const int32_t thumbnail[2] = {0, 0};
        PutArray(&md, ANDROID_JPEG_THUMBNAIL_SIZE, thumbnail);
    }
    PutU8(&md, ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
          ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF);
    PutU8(&md, ANDROID_NOISE_REDUCTION_MODE, ANDROID_NOISE_REDUCTION_MODE_OFF);
    {
        const int32_t crop[4] = {0, 0, info.sensor_width, info.sensor_height};
        PutArray(&md, ANDROID_SCALER_CROP_REGION, crop);
    }
    PutU8(&md, ANDROID_STATISTICS_FACE_DETECT_MODE,
          ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    PutU8(&md, ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE,
          ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF);
    PutU8(&md, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
          ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF);
    PutU8(&md, ANDROID_COLOR_CORRECTION_ABERRATION_MODE,
          ANDROID_COLOR_CORRECTION_ABERRATION_MODE_OFF);
    PutU8(&md, ANDROID_EDGE_MODE, ANDROID_EDGE_MODE_OFF);
    PutU8(&md, ANDROID_HOT_PIXEL_MODE, ANDROID_HOT_PIXEL_MODE_OFF);
    PutU8(&md, ANDROID_SHADING_MODE, ANDROID_SHADING_MODE_OFF);
    PutU8(&md, ANDROID_TONEMAP_MODE, ANDROID_TONEMAP_MODE_FAST);

    return Serialize(&md);
}

CameraMetadata CameraMetadataBuilder::BuildSessionCharacteristics(const CameraInfo& info) {
    (void)info;
    HelperMetadata md(8, 32);
    const float zoom_range[2] = {1.0f, kMaxDigitalZoom};
    PutArray(&md, ANDROID_CONTROL_ZOOM_RATIO_RANGE, zoom_range);
    PutF32(&md, ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, kMaxDigitalZoom);
    return Serialize(&md);
}

CameraMetadata CameraMetadataBuilder::BuildCaptureResult(
        const CameraInfo& info, int64_t timestamp_ns, int64_t exposure_ns,
        int32_t sensitivity, uint8_t ae_state, uint8_t awb_state,
        const std::array<int32_t, 4>& crop_region, uint8_t flash_state) {
    HelperMetadata md(32, 256);
    PutI64(&md, ANDROID_SENSOR_TIMESTAMP, timestamp_ns);
    PutI64(&md, ANDROID_SENSOR_EXPOSURE_TIME, exposure_ns);
    PutI32(&md, ANDROID_SENSOR_SENSITIVITY, sensitivity);
    PutU8(&md, ANDROID_CONTROL_AE_STATE, ae_state);
    PutU8(&md, ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AF_STATE_INACTIVE);
    PutU8(&md, ANDROID_CONTROL_AWB_STATE, awb_state);
    PutU8(&md, ANDROID_LENS_STATE, ANDROID_LENS_STATE_STATIONARY);
    PutU8(&md, ANDROID_FLASH_STATE,
          info.has_flash ? flash_state : ANDROID_FLASH_STATE_UNAVAILABLE);
    PutU8(&md, ANDROID_STATISTICS_SCENE_FLICKER, ANDROID_STATISTICS_SCENE_FLICKER_NONE);
    PutU8(&md, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
          ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF);
    PutU8(&md, ANDROID_STATISTICS_FACE_DETECT_MODE,
          ANDROID_STATISTICS_FACE_DETECT_MODE_OFF);
    // Echo the region actually applied so the framework can report the zoom
    // ratio associated with this frame.
    const int32_t crop[4] = {crop_region[0], crop_region[1], crop_region[2], crop_region[3]};
    PutArray(&md, ANDROID_SCALER_CROP_REGION, crop);
    return Serialize(&md);
}

void CameraMetadataBuilder::AddRequestState(CameraMetadata* md, const ResultState& state) {
    if (md == nullptr) {
        return;
    }
    // Into the result as it is: the entries join its own.
    HelperMetadata out;
    const camera_metadata_t* raw =
            reinterpret_cast<const camera_metadata_t*>(md->metadata.data());
    if (raw == nullptr || out.append(raw) != OK) {
        return;
    }
    PutF32(&out, ANDROID_CONTROL_ZOOM_RATIO, state.zoom_ratio);
    PutU8(&out, ANDROID_CONTROL_AE_MODE, state.ae_mode);
    PutU8(&out, ANDROID_COLOR_CORRECTION_MODE, state.color_correction_mode);
    PutU8(&out, ANDROID_CONTROL_AWB_MODE, state.awb_mode);
    PutU8(&out, ANDROID_CONTROL_AF_MODE, state.af_mode);
    PutU8(&out, ANDROID_CONTROL_AF_TRIGGER, state.af_trigger);
    PutU8(&out, ANDROID_CONTROL_AE_LOCK, state.ae_lock);
    PutU8(&out, ANDROID_CONTROL_AWB_LOCK, state.awb_lock);
    PutU8(&out, ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, state.ae_precapture_trigger);
    PutArray(&out, ANDROID_COLOR_CORRECTION_GAINS, state.gains);
    camera_metadata_rational_t transform[9];
    for (int i = 0; i < 9; i++) {
        const float value = std::clamp(state.transform[i], -16.0f, 16.0f);
        transform[i].numerator = static_cast<int32_t>(std::lround(value * 1024.0f));
        transform[i].denominator = 1024;
    }
    if (out.update(ANDROID_COLOR_CORRECTION_TRANSFORM, transform, 9) != OK) {
        ALOGE("camera: failed to set the colour transform");
    }
    *md = Serialize(&out);
}

bool CameraMetadataBuilder::OverrideStream(const CameraInfo& info, const Stream& stream,
                                           HalStream* hal) {
    if (hal == nullptr) {
        return false;
    }
    if (stream.streamType != StreamType::OUTPUT) {
        return false;
    }
    if (stream.rotation != StreamRotation::ROTATION_0) {
        return false;
    }
    if (stream.width <= 0 || stream.height <= 0 || stream.width > info.sensor_width ||
        stream.height > info.sensor_height) {
        return false;
    }

    const uint64_t usage = static_cast<uint64_t>(stream.usage);
    constexpr uint64_t kCpuWriteUsage = static_cast<uint64_t>(BufferUsage::CPU_WRITE_OFTEN);

    PixelFormat override_format = stream.format;
    Dataspace override_dataspace = stream.dataSpace;
    int max_buffers = 4;

    switch (stream.format) {
        case PixelFormat::IMPLEMENTATION_DEFINED:
            if (HasUsage(usage, BufferUsage::VIDEO_ENCODER)) {
                // Hardware video encoders consume NV12 only.
                override_format = PixelFormat::YCBCR_420_888;
                override_dataspace = Dataspace::JFIF;
                max_buffers = 8;
            } else {
                // Preview surfaces (SurfaceView/TextureView, BLAST consumer)
                // must get RGBA: RenderEngine cannot map an NV12
                // (HAL_PIXEL_FORMAT_YCBCR_420_888) buffer to a GPU texture on
                // this platform, while minigbm rejects CAMERA_WRITE for
                // ABGR8888. The HAL writes every buffer through the CPU, so
                // the producer usage must not contain CAMERA_OUTPUT.
                override_format = PixelFormat::RGBA_8888;
                override_dataspace = Dataspace::UNKNOWN;
                max_buffers = 4;
            }
            break;
        case PixelFormat::YCBCR_420_888:
            max_buffers = HasUsage(usage, BufferUsage::VIDEO_ENCODER) ? 8 : 4;
            if (info.isp) {
                // The ISP puts BT.601 out in the full range; the HAL copies
                // it as it is.
                override_dataspace = Dataspace::JFIF;
            }
            break;
        case PixelFormat::RGBA_8888:
            max_buffers = 4;
            break;
        case PixelFormat::BLOB:
            if (stream.bufferSize < kMinJpegBufferSize) {
                ALOGE("camera: BLOB stream %d has too small buffer size %d", stream.id,
                      stream.bufferSize);
                return false;
            }
            max_buffers = 4;
            break;
        default:
            ALOGE("camera: unsupported stream format 0x%x",
                  static_cast<uint32_t>(stream.format));
            return false;
    }

    // The HAL fills the buffers with mmap/CPU writes, so only request
    // CPU_WRITE_OFTEN from gralloc. In particular do not set CAMERA_OUTPUT:
    // minigbm's rockchip driver does not accept BO_USE_CAMERA_WRITE for the
    // ABGR8888 combinations used by preview surfaces.
    uint64_t producer_usage = usage | kCpuWriteUsage;

    *hal = HalStream();
    hal->id = stream.id;
    hal->overrideFormat = override_format;
    hal->overrideDataSpace = override_dataspace;
    hal->producerUsage = static_cast<BufferUsage>(producer_usage);
    hal->consumerUsage = static_cast<BufferUsage>(0);
    hal->maxBuffers = max_buffers;
    hal->physicalCameraId = stream.physicalCameraId;
    hal->supportOffline = false;
    hal->enableHalBufferManager = false;
    return true;
}

}  // namespace aidl::android::hardware::camera::rockchip
