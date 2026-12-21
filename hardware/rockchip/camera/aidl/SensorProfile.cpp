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

#include "SensorProfile.h"

#include <cmath>

namespace aidl::android::hardware::camera::rockchip {

namespace {

// Stock IQ file ov8858_HS5885-BNSM1018-V01_default.json: AWB gains and the
// colour matrices of saturation 100.
std::vector<LightSource> Ov8858Lights() {
    return {
        {"A", 1.06328f, 2.1964f,
         {2.07959f, -0.951904f, -0.127682f, -0.537988f, 2.06545f, -0.527462f, -0.124733f,
          -1.64004f, 2.76477f}},
        {"CWF", 1.38913f, 1.94956f,
         {2.67881f, -1.64718f, -0.031628f, -0.58051f, 1.94978f, -0.369272f, -0.0266605f,
          -1.00694f, 2.0336f}},
        {"D50", 1.50879f, 1.54091f,
         {2.28148f, -1.21038f, -0.0710947f, -0.280434f, 1.78014f, -0.499704f, -0.0250681f,
          -0.605327f, 1.63039f}},
        {"D65", 1.70488f, 1.36122f,
         {2.28148f, -1.21038f, -0.0710947f, -0.280434f, 1.78014f, -0.499704f, -0.0250681f,
          -0.605327f, 1.63039f}},
        {"D75", 1.8034f, 1.24907f,
         {2.28148f, -1.21038f, -0.0710947f, -0.280434f, 1.78014f, -0.499704f, -0.0250681f,
          -0.605327f, 1.63039f}},
        {"HZ", 0.895434f, 2.49565f,
         {2.05088f, -0.788575f, -0.2623f, -0.625866f, 2.06144f, -0.435573f, -0.605838f, -1.2759f,
          2.88173f}},
        {"TL84", 1.26943f, 1.89484f,
         {1.97862f, -0.896025f, -0.0825976f, -0.453483f, 1.76909f, -0.315605f, -0.108199f,
          -0.707821f, 1.81602f}},
    };
}

// Stock IQ file gc5035_XHG-RKX11F-V5_HR232H65.json.
std::vector<LightSource> Gc5035Lights() {
    return {
        {"A", 1.08515f, 2.49123f,
         {1.9963f, -0.871819f, -0.124477f, -0.512028f, 1.96659f, -0.454563f, -0.241923f,
          -1.08403f, 2.32595f}},
        {"CWF", 1.46428f, 2.1831f,
         {2.32275f, -1.28267f, -0.0400771f, -0.488126f, 1.73515f, -0.247021f, -0.10166f,
          -0.69271f, 1.79437f}},
        {"D50", 1.57066f, 1.64257f,
         {2.06915f, -0.918967f, -0.150186f, -0.422237f, 1.84964f, -0.427406f, -0.11792f,
          -0.563586f, 1.68151f}},
        {"D65", 1.80851f, 1.44391f,
         {2.05837f, -0.926443f, -0.131925f, -0.361155f, 1.80202f, -0.440866f, -0.0976144f,
          -0.479921f, 1.57754f}},
        {"D75", 1.89604f, 1.30677f,
         {2.15394f, -0.985381f, -0.168561f, -0.374889f, 1.81479f, -0.439899f, -0.110636f,
          -0.417409f, 1.52804f}},
        {"HZ", 0.926816f, 2.86308f,
         {2.05088f, -0.788575f, -0.2623f, -0.625866f, 2.06144f, -0.435573f, -0.605838f, -1.2759f,
          2.88173f}},
        {"TL84", 1.35711f, 2.15495f,
         {1.97862f, -0.896025f, -0.0825976f, -0.453483f, 1.76909f, -0.315605f, -0.108199f,
          -0.707821f, 1.81602f}},
    };
}

}  // namespace

SensorProfile DefaultSensorProfile(int camera_id) {
    SensorProfile profile;
    if (camera_id == 1) {
        profile.name = "gc5035";
        profile.digital_units_per_x = 256.0f;  // the digital gain control is in 1/256
        profile.black_level = 64;
        profile.white_level = 959.0f;
        profile.analog_max = 998.0f / 64;
        profile.analog_units_per_x = 0.0f;  // 17 codes, the control value is gain * 64
        // The analog gain codes of the GC5035 (register 0xb6) and the gain
        // each one gives, from the sensor's register description.
        for (float code : {64.0f, 76.0f, 90.0f, 106.0f, 126.0f, 150.0f, 179.0f, 211.0f, 250.0f,
                           301.0f, 358.0f, 427.0f, 499.0f, 589.0f, 704.0f, 830.0f, 998.0f}) {
            profile.analog_steps.push_back(code / 64.0f);
        }
        profile.read_noise = 5.0f;
        profile.shot_noise = 0.075f;
        profile.fixed_exposure_lines = 1984;
        profile.line_time_us = 2920.0f / 175.2f;  // 2920 pixels a line at 175.2 MHz (33.33 ms a frame of 2000 lines, measured)
        profile.fixed_analog_gain = 499.0f / 64;  // AGC code 16
        profile.light_sources = Gc5035Lights();
    } else {
        profile.name = "ov8858";
        profile.digital_units_per_x = 512.0f;  // the digital gain control is in 1/512, at most 0x3ff (2x)
        // The black level was measured with no exposure; it does not move
        // with the gain.  The gain register (0x3508/0x3509) holds the gain
        // times 128, 0x80 being 1x and 0x7ff the most the sensor allows.
        profile.black_level = 16;
        profile.white_level = 1007.0f;
        profile.analog_max = 2047.0f / 128;
        profile.analog_units_per_x = 128.0f;
        profile.read_noise = 3.5f;
        profile.shot_noise = 0.044f;
        profile.fixed_exposure_lines = 2464;  // the mainline driver's default: the whole frame
        profile.line_time_us = 3880.0f / 144.0f;  // 3880 pixels a line at 144 MHz
        profile.fixed_analog_gain = 1.0f;
        profile.light_sources = Ov8858Lights();
    }
    return profile;
}

bool ColourMatrixFor(const SensorProfile& profile, float r_gain, float b_gain, float saturation,
                     int32_t ccm[9]) {
    const LightSource* nearest[2] = {nullptr, nullptr};
    float distance[2] = {1e9f, 1e9f};
    const float log_r = std::log(std::max(r_gain, 1e-3f));
    const float log_b = std::log(std::max(b_gain, 1e-3f));
    for (const LightSource& source : profile.light_sources) {
        const float d = std::hypot(std::log(source.r_gain) - log_r, std::log(source.b_gain) - log_b);
        if (d < distance[0]) {
            distance[1] = distance[0];
            nearest[1] = nearest[0];
            distance[0] = d;
            nearest[0] = &source;
        } else if (d < distance[1]) {
            distance[1] = d;
            nearest[1] = &source;
        }
    }
    for (int i = 0; i < 9; i++) {
        const float identity = (i == 0 || i == 4 || i == 8) ? 1.0f : 0.0f;
        float stock = identity;
        if (nearest[0] != nullptr) {
            // The nearest source weighs in proportion to the other one's distance.
            const float sum = distance[0] + distance[1];
            const float w1 = (sum > 0.0f && nearest[1] != nullptr) ? distance[0] / sum : 0.0f;
            stock = (1.0f - w1) * nearest[0]->ccm[i] +
                    (nearest[1] != nullptr ? w1 * nearest[1]->ccm[i] : 0.0f);
        }
        ccm[i] = static_cast<int32_t>(std::lround(1024.0f * (saturation * stock +
                                                             (1.0f - saturation) * identity)));
    }
    return nearest[0] != nullptr;
}

}  // namespace aidl::android::hardware::camera::rockchip
