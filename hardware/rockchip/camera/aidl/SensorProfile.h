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

#include <cstdint>
#include <string>
#include <vector>

namespace aidl::android::hardware::camera::rockchip {

// A light source as a sensor module was calibrated for it.
struct LightSource {
    std::string name;
    float r_gain = 1.0f;  // white balance gains that make it neutral (green is 1)
    float b_gain = 1.0f;
    float ccm[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // colour matrix at saturation 100, rows R, G, B
};

// What the pipeline needs to know about a sensor beyond its tuning: the
// [sensor] and [light.*] sections of its IQ file.
struct SensorProfile {
    std::string name;
    int black_level = 64;    // RAW10 counts
    float white_level = 959; // RAW10 counts above black that make white
    float analog_min = 1.0f; // analog gain range, x
    float analog_max = 1.0f;
    // V4L2_CID_ANALOGUE_GAIN units per 1x, or 0 when the sensor has discrete
    // gains (then the control value is gain * 64).
    float analog_units_per_x = 128.0f;
    // V4L2_CID_DIGITAL_GAIN units per 1x; 0 when the sensor has no such control.
    float digital_units_per_x = 0.0f;
    std::vector<float> analog_steps;  // the analog gains the sensor can do, ascending
    // Noise in RAW10 counts at analog gain a:
    // sigma^2 = (read_noise * a / analog_max)^2 + shot_noise * a * signal.
    float read_noise = 1.0f;
    float shot_noise = 0.05f;
    // What the driver programmes without the pipeline asking (no V4L2
    // controls): the exposure in lines and the analog gain.
    float fixed_exposure_lines = 0.0f;
    float fixed_analog_gain = 1.0f;
    float line_time_us = 0.0f;      // of the full resolution mode
    std::vector<LightSource> light_sources;
};

// The values a build ships with: camera 0 is the OV8858 (back), camera 1 the
// GC5035 (front).  The calibration is the stock firmware's (its rkisp2 IQ
// files of these modules); the black level and the noise were measured on
// this board with the mainline drivers, which programme the sensors
// differently.
SensorProfile DefaultSensorProfile(int camera_id);

// The colour matrix for white balance gains |r_gain|, |b_gain|: a blend of
// the two nearest light sources, in Q10.  Returns false when the profile has
// no light source (then the identity matrix is written).
bool ColourMatrixFor(const SensorProfile& profile, float r_gain, float b_gain, float saturation,
                     int32_t ccm[9]);

}  // namespace aidl::android::hardware::camera::rockchip
