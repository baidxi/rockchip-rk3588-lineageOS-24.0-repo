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

// Helpers shared by the pipeline's translation units.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "ImageProcessor.h"
#include "ThreadPool.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

CropRegion ClampCrop(const CropRegion& crop, const RawFrame& raw) {
    CropRegion c = crop;
    if (c.width <= 0 || c.height <= 0 || c.width > raw.width || c.height > raw.height) {
        c = {0, 0, raw.width, raw.height};
    }
    c.left = std::clamp(c.left, 0, raw.width - c.width) & ~1;
    c.top = std::clamp(c.top, 0, raw.height - c.height) & ~1;
    c.width &= ~1;
    c.height &= ~1;
    return c;
}

// The largest of the sensor's discrete analog gains that is not more than
// |gain|.
inline float SnapAnalogGain(const SensorProfile& profile, float gain) {
    if (!profile.analog_steps.empty()) {
        float snapped = profile.analog_steps.front();
        for (float step : profile.analog_steps) {
            if (step <= gain + 1e-4f) {
                snapped = step;
            }
        }
        return snapped;
    }
    if (profile.analog_units_per_x > 0.0f) {
        return std::floor(gain * profile.analog_units_per_x) / profile.analog_units_per_x;
    }
    return gain;
}

// The exposure time closest to |seconds| that integrates whole half-periods
// of the mains flicker (so lamps do not band).
inline float FlickerStep(float seconds, float hz) {
    const float half_period = 0.5f / hz;
    if (seconds >= half_period) {
        return std::max(1.0f, std::floor(seconds / half_period + 1e-4f)) * half_period;
    }
    return half_period / std::ceil(half_period / seconds - 1e-4f);
}

// The AE's step in the log domain.  A frame at the sensor's white cannot tell
// how much too bright it is, so its exposure comes down by at least
// kAeClipStep whatever the measured error says.  Metering under the flash
// (|fast|) takes half the remaining way each frame; the preview takes the
// tuning's share.
constexpr float kAeClipStep = 2.0f;  // stops

inline float AeStep(float log_exposure, float log_want, float luma, float speed, bool fast) {
    float error = log_want - log_exposure;
    if (luma >= 0.97f) {
        error = std::min(error, -kAeClipStep);
    }
    if (std::fabs(error) > 0.03f) {
        log_exposure += (fast ? 0.5f : speed) * error;
    }
    return log_exposure;
}

// The temporal noise filter over raw samples: a recursive average that lets
// a sample through as soon as it differs from the history by more than the
// noise (motion), in counts.  |strength_q8| is 255 times the blend factor
// and |threshold_reciprocal| is 65536 / threshold.
inline void TemporalFilter(const uint16_t* cur, uint16_t* history, size_t count, uint32_t strength_q8,
                           int threshold, uint32_t threshold_reciprocal) {
    size_t i = 0;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    // Eight samples at a time: the frame comes from a mapping that is not
    // cacheable, where every access costs the same whatever its width.
    const int16x8_t vthreshold = vdupq_n_s16(static_cast<int16_t>(threshold));
    const int16x8_t vstrength = vdupq_n_s16(static_cast<int16_t>(strength_q8));
    for (; i + 8 <= count; i += 8) {
        const int16x8_t sample = vreinterpretq_s16_u16(vld1q_u16(cur + i));
        const int16x8_t history8 = vreinterpretq_s16_u16(vld1q_u16(history + i));
        const int16x8_t difference = vsubq_s16(sample, history8);
        const int16x8_t absolute = vabsq_s16(difference);
        const uint16x8_t below = vcltq_s16(absolute, vthreshold);
        // weight = strength * (threshold - |difference|) / threshold, Q8.
        const int16x8_t margin = vqsubq_s16(vthreshold, absolute);
        const int32x4_t weight_low = vshrq_n_s32(
                vmulq_s32(vmull_s16(vget_low_s16(margin), vget_low_s16(vstrength)),
                          vdupq_n_s32(static_cast<int32_t>(threshold_reciprocal))),
                16);
        const int32x4_t weight_high = vshrq_n_s32(
                vmulq_s32(vmull_high_s16(margin, vstrength),
                          vdupq_n_s32(static_cast<int32_t>(threshold_reciprocal))),
                16);
        const int32x4_t filtered_low =
                vaddw_s16(vshrq_n_s32(vmulq_s32(vmovl_s16(vget_low_s16(difference)), weight_low), 8),
                          vget_low_s16(history8));
        const int32x4_t filtered_high =
                vaddw_high_s16(vshrq_n_s32(vmulq_s32(vmovl_high_s16(difference), weight_high), 8),
                               history8);
        const int16x8_t filtered = vcombine_s16(vmovn_s32(filtered_low), vmovn_s32(filtered_high));
        vst1q_u16(history + i, vreinterpretq_u16_s16(vbslq_s16(below, filtered, sample)));
    }
#endif
    for (; i < count; i++) {
        const int c = cur[i] & 0x3ff;
        const int d = c - history[i];
        const int diff = d < 0 ? -d : d;
        if (diff >= threshold) {
            history[i] = static_cast<uint16_t>(c);
            continue;
        }
        const uint32_t weight =
                (strength_q8 * static_cast<uint32_t>(threshold - diff) * threshold_reciprocal) >>
                16;
        history[i] = static_cast<uint16_t>(history[i] + ((d * static_cast<int>(weight)) >> 8));
    }
}

}  // namespace

}  // namespace aidl::android::hardware::camera::rockchip
