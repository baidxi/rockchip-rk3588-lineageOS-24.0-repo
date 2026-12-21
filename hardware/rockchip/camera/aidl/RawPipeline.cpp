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

#include "ImageProcessor.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <log/log.h>

#include "PipelineInternal.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

constexpr int kPlanes = 4;  // B, Gb, Gr, R
constexpr int kLinearMax = 4095;

float Srgb(float x) {
    if (x <= 0.0031308f) {
        return 12.92f * x;
    }
    return 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

}  // namespace

void RawPipeline::Reset() {
    first_frame_ = true;
    frame_count_ = 0;
    history_valid_ = false;
    log_exposure_ = 0.0f;
    log_wb_r_ = 0.0f;
    log_wb_b_ = 0.0f;
    ae_converged_ = false;
}

const RawFrame RawPipeline::ProcessFrame(const RawFrame& raw, const CropRegion& crop_in,
                                         const CameraIq& iq, const AeRequest& ae,
                                         SensorExposure* sensor, FrameState* state) {
    const SensorProfile& profile = iq.sensor;
    const CameraTuning& tuning = iq.tuning;
    const bool controlled = sensor != nullptr && sensor->Available();
    const CropRegion crop = ClampCrop(crop_in, raw);
    const int black =
            tuning.black_level >= 0.0f ? static_cast<int>(std::lround(tuning.black_level))
                                       : profile.black_level;
    const float white = std::max(1.0f, profile.white_level);
    const float line_time = controlled ? sensor->LineTime() : profile.line_time_us * 1e-6f;

    // The V4L2 mapping of the frame is not cacheable on this SoC (reading it
    // costs nine times a heap buffer), so the frame is brought into one first:
    // through the temporal noise filter, or copied when that is off.  The
    // filter's threshold comes from the noise of the previous frame.
    const size_t count = static_cast<size_t>(raw.width) * raw.height;
    if (filtered_.size() != count) {
        filtered_.assign(count, 0);
        history_valid_ = false;
    }
    float strength = history_valid_ ? tuning.tnr_strength : 0.0f;
    if (tuning.tnr_full_gain > 2.0f) {
        strength *= std::clamp((log_exposure_ - 1.0f) / (std::log2f(tuning.tnr_full_gain) - 1.0f),
                               0.0f, 1.0f);
    }
    const uint32_t strength_q8 = static_cast<uint32_t>(std::lround(255.0f * strength));
    if (strength_q8 > 0) {
        const float read = profile.read_noise * analog_ / profile.analog_max;
        const float sigma = std::sqrt(read * read + profile.shot_noise * analog_ *
                                                                 static_cast<float>(mean_green_));
        const int threshold = std::max(2, static_cast<int>(std::lround(tuning.tnr_sigma * sigma)));
        const uint32_t reciprocal = static_cast<uint32_t>(std::lround(65536.0 / threshold));
        const auto filter = [&](int begin, int end) {
            TemporalFilter(raw.data + static_cast<size_t>(begin) * raw.stride,
                           filtered_.data() + static_cast<size_t>(begin) * raw.width,
                           static_cast<size_t>(end - begin) * raw.width, strength_q8, threshold,
                           reciprocal);
        };
        if (pool_ != nullptr) {
            pool_->RunRows(raw.height, filter);
        } else {
            filter(0, raw.height);
        }
    } else {
        const auto copy = [&](int begin, int end) {
            std::memcpy(filtered_.data() + static_cast<size_t>(begin) * raw.width,
                        raw.data + static_cast<size_t>(begin) * raw.stride,
                        static_cast<size_t>(end - begin) * raw.width * sizeof(uint16_t));
        };
        if (pool_ != nullptr) {
            pool_->RunRows(raw.height, copy);
        } else {
            copy(0, raw.height);
        }
    }
    history_valid_ = true;
    const RawFrame frame(filtered_.data(), raw.width, raw.height,
                         static_cast<size_t>(raw.width));
    source_ = frame;

    if (first_frame_) {
        analog_ = controlled ? profile.analog_min : profile.fixed_analog_gain;
        exposure_s_ = profile.fixed_exposure_lines * line_time;
        digital_ = 1.0f;
    }

    // Statistics over the crop: the mean of every Bayer plane above black.
    // About 24,000 quads, taken evenly.
    double mean[kPlanes] = {0.0, 0.0, 0.0, 0.0};
    {
        const int half_width = crop.width / 2;
        const int half_height = crop.height / 2;
        const int row_step = std::max(1, half_height / 96);
        const int column_step = std::max(1, half_width / 256);
        uint64_t sum[kPlanes] = {0, 0, 0, 0};
        uint64_t samples = 0;
        for (int qy = 0; qy < half_height; qy += row_step) {
            const uint16_t* row0 = frame.data + static_cast<size_t>(crop.top + 2 * qy) * frame.stride +
                                   crop.left;
            const uint16_t* row1 = row0 + frame.stride;
            for (int qx = 0; qx < half_width; qx += column_step) {
                sum[0] += row0[2 * qx] & 0x3ff;
                sum[1] += row0[2 * qx + 1] & 0x3ff;
                sum[2] += row1[2 * qx] & 0x3ff;
                sum[3] += row1[2 * qx + 1] & 0x3ff;
                samples++;
            }
        }
        for (int plane = 0; plane < kPlanes; plane++) {
            mean[plane] = samples > 0
                                  ? std::max(0.0, static_cast<double>(sum[plane]) /
                                                          static_cast<double>(samples) -
                                                          black)
                                  : 0.0;
        }
    }
    const double mean_green = 0.5 * (mean[1] + mean[2]);
    mean_green_ = mean_green;

    // Auto white balance: grey world in the log domain.
    const bool awb_auto = tuning.awb_auto > 0.5f && ae.awb_auto;
    if (awb_auto) {
        const float want_r = std::clamp(static_cast<float>(mean_green / std::max(mean[3], 0.25)),
                                        tuning.awb_min_r, tuning.awb_max_r);
        const float want_b = std::clamp(static_cast<float>(mean_green / std::max(mean[0], 0.25)),
                                        tuning.awb_min_b, tuning.awb_max_b);
        if (first_frame_) {
            log_wb_r_ = std::log2(want_r);
            log_wb_b_ = std::log2(want_b);
        } else {
            const float error_r = std::log2(want_r) - log_wb_r_;
            const float error_b = std::log2(want_b) - log_wb_b_;
            if (std::fabs(error_r) > 0.02f) {
                log_wb_r_ += tuning.awb_speed * error_r;
            }
            if (std::fabs(error_b) > 0.02f) {
                log_wb_b_ += tuning.awb_speed * error_b;
            }
        }
    } else {
        // The manual gains of the tuning.
        log_wb_r_ = std::log2(std::max(tuning.awb_r, 0.03f));
        log_wb_b_ = std::log2(std::max(tuning.awb_b, 0.03f));
    }
    const float wb_r = std::exp2f(log_wb_r_);
    const float wb_b = std::exp2f(log_wb_b_);

    // Auto exposure.  The unit of the exposure is the longest exposure at
    // 1x (time_unit); the luma measured per unit tells how much the scene
    // needs.
    time_unit_ = std::min(tuning.ae_max_exposure_ms, 1000.0f / std::max(ae.min_fps, 1.0f)) * 1e-3f;
    const float luma = std::max(0.0f, static_cast<float>((mean[3] * wb_r + 2.0 * mean_green +
                                                          mean[0] * wb_b) /
                                                         4.0) /
                                            white);
    const float sensor_units =
            std::max(exposure_s_ / time_unit_ * analog_, 1e-6f);
    const float scene = luma / sensor_units;
    // The most the exposure may be: the analog gain and the digital gain at
    // their limits, over the sensor's exposure time (its own when it cannot
    // be programmed).
    const float most = (exposure_s_ / time_unit_) * (controlled ? profile.analog_max : analog_) *
                       tuning.ae_max_digital_gain;
    float want = std::clamp(tuning.ae_target * std::exp2f(ae.ev_comp + tuning.ae_ev_comp) /
                                    std::max(scene, 1e-9f),
                            1e-4f, most);
    if (!ae.ae_auto || first_frame_) {
        if (first_frame_) {
            log_exposure_ = std::log2(std::max(exposure_s_ / time_unit_ * analog_, 1e-4f));
        }
        if (!ae.ae_auto) {
            want = std::exp2f(log_exposure_);
        }
    }
    const float log_want = std::log2(want);
    if (ae.ae_restart) {
        log_exposure_ = ae.ae_start_log2;
    } else if (first_frame_ && ae.ae_auto) {
        log_exposure_ = log_want;
    } else if (ae.ae_auto && !ae.ae_hold) {
        log_exposure_ = AeStep(log_exposure_, log_want, luma, tuning.ae_speed, ae.ae_fast);
    }
    ae_converged_ = !first_frame_ && std::fabs(log_want - log_exposure_) < 0.1f;
    const float exposure = std::exp2f(log_exposure_);

    // Route the exposure: time, then analog gain, then digital gain.  Without
    // the sensor controls the time and the analog gain are the driver's.
    float time_rel = exposure_s_ / time_unit_;
    if (controlled) {
        float seconds = std::min(exposure, 1.0f) * time_unit_;
        if (tuning.ae_flicker_hz > 1.0f) {
            seconds = FlickerStep(seconds, tuning.ae_flicker_hz);
        }
        seconds = std::max(seconds, tuning.ae_min_exposure_ms * 1e-3f);
        time_rel = seconds / time_unit_;
    }
    float analog = analog_;
    if (controlled) {
        analog = SnapAnalogGain(profile, std::clamp(exposure / time_rel, profile.analog_min,
                                                    profile.analog_max));
    }
    digital_ = std::clamp(exposure / (time_rel * analog), 1.0f, tuning.ae_max_digital_gain);

    if (controlled &&
        (std::fabs(time_rel * time_unit_ - exposure_s_) > 0.5f * line_time ||
         std::fabs(analog - analog_) > 1e-4f)) {
        float seconds = time_rel * time_unit_;
        float gain = analog;
        const float frame_time = std::max(seconds * 1.05f + 2.0f * line_time,
                                          1.0f / std::max(ae.max_fps, 1.0f));
        if (sensor->Apply(&seconds, &gain, frame_time)) {
            exposure_s_ = seconds;
            analog_ = gain;
        } else {
            ALOGW("camera: %s: the sensor refused exposure %.3f ms gain %.2f",
                  profile.name.c_str(), seconds * 1e3f, gain);
        }
    }

    // The tables of this frame.
    const float scale = digital_ * kLinearMax / white;
    for (int value = 0; value < 1024; value++) {
        const float x = static_cast<float>(std::max(0, value - black)) * scale;
        luts_[0][value] = static_cast<uint16_t>(std::clamp(x * wb_b, 0.0f, kLinearMax * 1.0f));
        luts_[1][value] = static_cast<uint16_t>(std::clamp(x, 0.0f, kLinearMax * 1.0f));
        luts_[2][value] = luts_[1][value];
        luts_[3][value] = static_cast<uint16_t>(std::clamp(x * wb_r, 0.0f, kLinearMax * 1.0f));
    }
    const bool srgb = tuning.gamma <= 0.0f;
    const float toe = std::max(0.0f, tuning.toe);
    for (int i = 0; i <= kLinearMax; i++) {
        float x = static_cast<float>(i) / kLinearMax;
        if (toe > 0.0f) {
            x = std::max(0.0f, x - toe) / (1.0f - toe);
        }
        const float y = srgb ? Srgb(x) : std::pow(x, tuning.gamma);
        gamma_[i] = static_cast<uint8_t>(std::lround(255.0f * std::clamp(y, 0.0f, 1.0f)));
    }
    ColourMatrixFor(profile, wb_r, wb_b, tuning.saturation, ccm_);
    // Chroma is low-passed more as it gets darker: the noise of red and
    // blue is what shows most.  The radius is the tuning's at the exposure
    // the temporal filter is at full strength, and 1 (no averaging beyond
    // the pixel) in bright light.
    const float ramp = tuning.tnr_full_gain > 2.0f
                               ? std::clamp((log_exposure_ - 1.0f) /
                                            (std::log2f(tuning.tnr_full_gain) - 1.0f), 0.0f, 1.0f)
                               : 1.0f;
    chroma_radius_ = 1.0f + (std::clamp(tuning.chroma_radius, 1.0f, 4.0f) - 1.0f) * ramp;

    if (tuning.debug_log > 0.5f) {
        ALOGI("camera: %s: frame %d luma %.4f exposure %.2f ms x%.2f x%.2f (E %.2f) wb %.3f/%.3f"
              " tnr %u/255 chroma %.2f%s",
              profile.name.c_str(), frame_count_, luma, exposure_s_ * 1e3f, analog_, digital_,
              exposure, wb_r, wb_b, strength_q8, chroma_radius_,
              ae_converged_ ? "" : " searching");
    }

    if (state != nullptr) {
        state->exposure_s = exposure_s_;
        state->analog_gain = analog_;
        state->digital_gain = digital_;
        state->exposure = exposure_s_ / time_unit_ * analog_ * digital_;
        state->exposure_gain_s = exposure_s_ * analog_ * digital_;
        state->wb_r = wb_r;
        state->wb_b = wb_b;
        state->mean_luma = luma;
        state->ae_converged = ae_converged_;
        state->sensor_controlled = controlled;
    }
    first_frame_ = false;
    frame_count_++;
    return source_;
}

}  // namespace aidl::android::hardware::camera::rockchip
