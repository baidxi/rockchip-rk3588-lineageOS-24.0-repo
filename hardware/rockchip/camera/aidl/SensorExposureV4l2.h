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

#include "V4l2Controls.h"
#include "ImageProcessor.h"

namespace aidl::android::hardware::camera::rockchip {

// SensorExposure through the V4L2 controls of a capture node (which the
// rk-vicap and rkisp3 drivers take from the sensor): exposure and gain in
// lines and register units, the frame duration through the vertical
// blanking.
class SensorExposureV4l2 final : public SensorExposure {
  public:
    // |mode_width| x |mode_height| is the sensor's frame (the blanking is
    // counted in its lines); |analog_units_per_x| is the sensor's gain
    // control units per 1x, |digital_units_per_x| the same for its digital
    // gain control, when it has one.
    SensorExposureV4l2(V4l2Controls* controls, int mode_width, int mode_height,
                       float analog_units_per_x, float digital_units_per_x);
    // Reads the controls; call once the node is open in the wanted mode.
    void Probe();
    // Forgets what was programmed (after a stream restart the driver
    // programmes its defaults again).
    void Forget();

    bool Available() const override { return available_; }
    bool Apply(float* exposure_s, float* analog_gain, float frame_s) override;
    bool SetDigitalGain(float* gain) override;
    float DigitalGainMax() const override {
        return digital_units_per_x_ > 0.0f && digital_max_ > digital_min_
                       ? static_cast<float>(digital_max_) / digital_units_per_x_
                       : 1.0f;
    }
    float LineTime() const override { return line_time_; }
    int MinExposureLines() const override { return min_lines_; }
    int MaxFrameLines() const override { return max_frame_lines_; }

  private:
    V4l2Controls* controls_;
    int mode_width_;
    int mode_height_;
    float analog_units_per_x_;
    float digital_units_per_x_;
    int64_t digital_min_ = 0;
    int64_t digital_max_ = 0;
    int64_t applied_digital_ = -1;
    bool available_ = false;
    float line_time_ = 0.0f;
    int32_t min_lines_ = 1;
    int32_t max_frame_lines_ = 0;
    int32_t min_vblank_ = 0;
    int32_t margin_lines_ = 4;
    int64_t gain_min_ = 0;
    int64_t gain_max_ = 0;
    int32_t applied_lines_ = -1;
    int32_t applied_frame_lines_ = -1;
    int64_t applied_gain_ = -1;
};

}  // namespace aidl::android::hardware::camera::rockchip
