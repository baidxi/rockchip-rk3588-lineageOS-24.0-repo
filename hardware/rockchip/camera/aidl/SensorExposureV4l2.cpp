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

#define LOG_TAG "camera-rockchip"

#include "SensorExposureV4l2.h"

#include <algorithm>
#include <cmath>

#include <linux/v4l2-controls.h>
#include <log/log.h>

namespace aidl::android::hardware::camera::rockchip {

SensorExposureV4l2::SensorExposureV4l2(V4l2Controls* controls, int mode_width, int mode_height,
                                         float analog_units_per_x, float digital_units_per_x)
    : controls_(controls),
      mode_width_(mode_width),
      mode_height_(mode_height),
      analog_units_per_x_(analog_units_per_x),
      digital_units_per_x_(digital_units_per_x) {}

void SensorExposureV4l2::Probe() {
    available_ = false;
    int64_t pixel_rate = 0, hblank = 0, vblank = 0, vblank_min = 0, vblank_max = 0;
    int64_t exposure = 0, exposure_min = 0, exposure_max = 0, gain = 0;
    digital_max_ = 0;
    int64_t digital = 0;
    if (digital_units_per_x_ > 0.0f &&
        controls_->QueryControl(V4L2_CID_DIGITAL_GAIN, &digital, &digital_min_, &digital_max_)) {
        applied_digital_ = digital;
    }
    if (!controls_->QueryControl(V4L2_CID_EXPOSURE, &exposure, &exposure_min, &exposure_max) ||
        !controls_->QueryControl(V4L2_CID_ANALOGUE_GAIN, &gain, &gain_min_, &gain_max_) ||
        !controls_->QueryControl(V4L2_CID_PIXEL_RATE, &pixel_rate) ||
        !controls_->QueryControl(V4L2_CID_HBLANK, &hblank) ||
        !controls_->QueryControl(V4L2_CID_VBLANK, &vblank, &vblank_min, &vblank_max)) {
        ALOGI("camera: the capture node has no sensor controls: digital gain only");
        return;
    }
    const int32_t height = mode_height_;
    const int32_t frame_lines = height + static_cast<int32_t>(vblank);
    if (pixel_rate <= 0 || height <= 0 || exposure_max < exposure_min) {
        return;
    }
    line_time_ = static_cast<float>(mode_width_ + hblank) / static_cast<float>(pixel_rate);
    min_lines_ = std::max<int32_t>(1, static_cast<int32_t>(exposure_min));
    min_vblank_ = static_cast<int32_t>(vblank_min);
    max_frame_lines_ = height + static_cast<int32_t>(vblank_max);
    // What the sensor leaves between the end of the exposure and the end of
    // the frame at the current blanking.
    margin_lines_ = std::max(0, frame_lines - static_cast<int32_t>(exposure_max));
    applied_lines_ = static_cast<int32_t>(exposure);
    applied_frame_lines_ = frame_lines;
    applied_gain_ = gain;
    available_ = true;
    ALOGI("camera: sensor controls: line %.3f us, exposure %d..%d lines, frame %d..%d lines, "
          "gain %lld..%lld, margin %d",
          line_time_ * 1e6, min_lines_, frame_lines - margin_lines_, height + min_vblank_,
          max_frame_lines_, static_cast<long long>(gain_min_), static_cast<long long>(gain_max_),
          margin_lines_);
}

void SensorExposureV4l2::Forget() {
    applied_lines_ = applied_frame_lines_ = -1;
    applied_gain_ = -1;
    applied_digital_ = -1;
}

bool SensorExposureV4l2::SetDigitalGain(float* gain) {
    if (gain == nullptr || digital_max_ <= digital_min_ || digital_units_per_x_ <= 0.0f) {
        return false;
    }
    const int64_t digital = std::clamp<int64_t>(
            static_cast<int64_t>(std::lround(*gain * digital_units_per_x_)), digital_min_,
            digital_max_);
    if (digital != applied_digital_) {
        if (!controls_->SetControl(V4L2_CID_DIGITAL_GAIN, digital)) {
            return false;
        }
        applied_digital_ = digital;
    }
    *gain = static_cast<float>(digital) / digital_units_per_x_;
    return true;
}

bool SensorExposureV4l2::Apply(float* exposure_s, float* analog_gain, float frame_s) {
    if (!available_ || exposure_s == nullptr || analog_gain == nullptr || line_time_ <= 0.0f) {
        return false;
    }
    const int32_t height = mode_height_;
    const int32_t frame_lines = std::clamp(
            static_cast<int32_t>(std::lround(frame_s / line_time_)), height + min_vblank_,
            max_frame_lines_);
    const int32_t lines = std::clamp(static_cast<int32_t>(std::lround(*exposure_s / line_time_)),
                                     min_lines_, frame_lines - margin_lines_);
    // The blanking first: it widens what the exposure may be.
    if (frame_lines != applied_frame_lines_) {
        if (!controls_->SetControl(V4L2_CID_VBLANK, frame_lines - height)) {
            return false;
        }
        applied_frame_lines_ = frame_lines;
    }
    if (lines != applied_lines_) {
        if (!controls_->SetControl(V4L2_CID_EXPOSURE, lines)) {
            return false;
        }
        applied_lines_ = lines;
    }
    const int64_t gain = std::clamp<int64_t>(
            static_cast<int64_t>(std::lround(*analog_gain * analog_units_per_x_)), gain_min_,
            gain_max_);
    if (gain != applied_gain_) {
        if (!controls_->SetControl(V4L2_CID_ANALOGUE_GAIN, gain)) {
            return false;
        }
        applied_gain_ = gain;
    }
    *exposure_s = lines * line_time_;
    *analog_gain = analog_units_per_x_ > 0.0f ? static_cast<float>(gain) / analog_units_per_x_
                                              : *analog_gain;
    return true;
}

}  // namespace aidl::android::hardware::camera::rockchip
