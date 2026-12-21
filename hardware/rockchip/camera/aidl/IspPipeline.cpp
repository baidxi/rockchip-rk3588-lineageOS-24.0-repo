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
#include "IspPipeline.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <libyuv/convert.h>
#include <libyuv/convert_argb.h>
#include <libyuv/rotate.h>
#include <libyuv/scale.h>
#include <log/log.h>

#include "IspCapture.h"
#include "PipelineInternal.h"
#include "ThreadPool.h"

namespace aidl::android::hardware::camera::rockchip {

// libyuv is built as C++ here.
using namespace libyuv;

namespace {

// The statistics grid over the crop region.
constexpr int kZonesX = 16;
constexpr int kZonesY = 12;
constexpr int kSamples = 8;

// The ISP counts the RAW10 input in 12 bits: four times a RAW10 count.
constexpr int kIspCountsPerRaw10 = 4;

// How much a zone's chroma moves the white balance: a neutral scene ten
// per cent too red reads about 5/128 too much Cr at mid grey.
constexpr float kChromaToLog2 = 2.5f;

// The luma before the ISP's gamma curve, as a fraction of the linear
// output's full scale, that comes out as each of the 256 output levels: the
// stock gamma curve (the OV8858 IQ file's Gamma_curve, the driver's
// default) inverted.  Measured on the board on 2026-12-20: one frame with
// the curve and one without, the same exposure, the levels paired by their
// rank (the desk scene reached 127; above that the curve's points go on at
// four per doubling of the input, to its end at 255).
constexpr float kLinearOfLevel[256] = {
    0.0f, 0.0f, 0.1f, 0.3f, 0.5f, 0.7f, 0.9f, 1.1f, 1.4f, 1.8f, 2.0f, 2.2f, 2.4f, 2.6f, 2.8f, 3.0f,
    3.1f, 3.3f, 3.5f, 3.7f, 3.9f, 4.1f, 4.3f, 4.6f, 4.8f, 5.1f, 5.4f, 5.6f, 5.9f, 6.2f, 6.5f, 6.8f,
    7.1f, 7.3f, 7.6f, 7.8f, 8.1f, 8.4f, 8.7f, 8.9f, 8.9f, 9.3f, 9.7f, 10.0f, 10.5f, 11.0f, 11.3f, 11.6f,
    12.0f, 12.2f, 12.4f, 12.6f, 12.8f, 13.0f, 13.2f, 13.4f, 13.7f, 13.9f, 14.2f, 14.6f, 14.9f, 15.3f, 15.8f, 16.2f,
    16.6f, 17.1f, 17.5f, 17.9f, 18.4f, 18.8f, 19.2f, 19.6f, 20.0f, 20.5f, 20.9f, 21.3f, 21.8f, 22.2f, 22.7f, 23.1f,
    23.5f, 23.9f, 24.3f, 24.8f, 25.2f, 25.7f, 26.1f, 26.6f, 27.0f, 27.5f, 27.9f, 28.4f, 28.9f, 29.3f, 29.8f, 30.3f,
    30.8f, 31.4f, 32.0f, 32.6f, 33.2f, 33.9f, 34.5f, 35.0f, 35.6f, 36.2f, 36.8f, 37.4f, 38.0f, 38.6f, 39.2f, 39.9f,
    40.6f, 41.3f, 42.0f, 42.8f, 43.6f, 44.3f, 45.1f, 46.0f, 46.8f, 47.6f, 48.4f, 49.3f, 50.2f, 51.3f, 52.8f, 55.9f,
    56.9f, 57.8f, 58.8f, 59.8f, 60.7f, 61.8f, 62.8f, 63.8f, 64.9f, 66.1f, 67.4f, 68.6f, 69.9f, 71.2f, 72.5f, 73.8f,
    75.2f, 76.4f, 77.3f, 78.1f, 78.9f, 79.7f, 80.6f, 81.4f, 82.3f, 83.2f, 84.1f, 84.9f, 85.8f, 86.8f, 87.7f, 88.6f,
    89.5f, 90.5f, 91.6f, 92.7f, 93.9f, 95.1f, 96.3f, 97.5f, 98.7f, 100.0f, 101.2f, 102.5f, 103.8f, 105.1f, 106.4f, 107.7f,
    109.2f, 110.8f, 112.3f, 113.9f, 115.5f, 117.2f, 118.8f, 120.5f, 122.2f, 124.0f, 125.7f, 127.5f, 129.4f, 131.4f, 133.4f, 135.5f,
    137.6f, 139.7f, 141.9f, 144.1f, 146.3f, 148.6f, 150.9f, 153.3f, 155.9f, 158.6f, 161.3f, 164.1f, 166.9f, 169.7f, 172.6f, 175.6f,
    178.6f, 181.7f, 185.2f, 188.8f, 192.5f, 196.3f, 200.1f, 204.0f, 208.0f, 212.1f, 216.3f, 221.1f, 226.1f, 231.2f, 236.4f, 241.7f,
    247.2f, 252.7f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f,
    255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f, 255.0f,
};

}  // namespace

IspPipeline::IspPipeline(V4l2Controls* controls, ThreadPool* pool)
    : controls_(controls), pool_(pool) {}

IspPipeline::~IspPipeline() = default;

void IspPipeline::Start(const SensorProfile& profile, const CameraTuning& tuning) {
    profile_ = profile;
    tuning_ = tuning;
    first_frame_ = true;
    frame_count_ = 0;
    log_exposure_ = 0.0f;
    log_wb_r_ = 0.0f;
    log_wb_b_ = 0.0f;
    ae_converged_ = false;
    applied_wb_r_ = 0.0f;
    applied_wb_b_ = 0.0f;
    std::fill(applied_ccm_, applied_ccm_ + 9, 0);

    // The sensor's black level (the tuning's when it has one), the same for
    // the four bayer cells.
    const float black10 = tuning.black_level >= 0.0f ? tuning.black_level : profile.black_level;
    const int64_t black = static_cast<int64_t>(std::lround(black10 * kIspCountsPerRaw10));
    const int64_t levels[4] = {black, black, black, black};
    if (!controls_->SetControlArray(kIspBlackLevel, levels, 4)) {
        ALOGE("camera: %s: the ISP's black level control refused %d", profile.name.c_str(),
              static_cast<int>(black));
    }

    ALOGI("camera: %s: ISP stream: black level %d", profile.name.c_str(),
          static_cast<int>(black));
}

void IspPipeline::ProcessFrame(const YuvFrame& frame, const CropRegion& crop_in, const CameraIq& iq,
                               const AeRequest& ae, const IspRequest& request,
                               SensorExposure* sensor, FrameState* state) {
    const SensorProfile& profile = iq.sensor;
    const CameraTuning& tuning = iq.tuning;
    const bool controlled = sensor != nullptr && sensor->Available();
    const RawFrame bounds = {nullptr, frame.width, frame.height, 0};
    const CropRegion crop = ClampCrop(crop_in, bounds);
    const float line_time = controlled ? sensor->LineTime() : profile.line_time_us * 1e-6f;

    if (first_frame_) {
        analog_ = controlled ? profile.analog_min : profile.fixed_analog_gain;
        exposure_s_ = profile.fixed_exposure_lines * line_time;
        digital_ = 1.0f;
    }

    // The statistics: the means of luma and chroma over a 16 x 12 grid of
    // the crop, kSamples x kSamples samples a zone.
    double zone_y[kZonesY][kZonesX] = {};
    double zone_cb[kZonesY][kZonesX] = {};
    double zone_cr[kZonesY][kZonesX] = {};
    double sum_linear = 0.0;
    double sum_y = 0.0, sum_cb = 0.0, sum_cr = 0.0;
    size_t samples = 0;
    {
        const int step_x = std::max(2, (crop.width / kZonesX) / kSamples) & ~1;
        const int step_y = std::max(2, (crop.height / kZonesY) / kSamples) & ~1;
        for (int zy = 0; zy < kZonesY; zy++) {
            const int top = crop.top + (zy * crop.height) / kZonesY;
            const int bottom = crop.top + ((zy + 1) * crop.height) / kZonesY;
            for (int zx = 0; zx < kZonesX; zx++) {
                const int left = crop.left + (zx * crop.width) / kZonesX;
                const int right = crop.left + ((zx + 1) * crop.width) / kZonesX;
                double sy = 0.0, scb = 0.0, scr = 0.0;
                size_t n = 0;
                for (int y = top; y < bottom; y += step_y) {
                    const uint8_t* row = frame.y + static_cast<size_t>(y) * frame.y_stride;
                    const uint8_t* uv = frame.uv + static_cast<size_t>(y / 2) * frame.uv_stride;
                    for (int x = left; x < right; x += step_x) {
                        const int luma = row[x];
                        sy += luma;
                        scb += uv[x & ~1];
                        scr += uv[(x & ~1) + 1];
                        sum_linear += kLinearOfLevel[luma] / 255.0f;
                        sum_y += luma;
                        sum_cb += uv[x & ~1];
                        sum_cr += uv[(x & ~1) + 1];
                        n++;
                    }
                }
                if (n > 0) {
                    zone_y[zy][zx] = sy / n;
                    zone_cb[zy][zx] = scb / n;
                    zone_cr[zy][zx] = scr / n;
                    samples += n;
                }
            }
        }
    }
    // The luma as the AE of the software pipeline knows it: the mean linear
    // luma as a fraction of the sensor's white level.
    const float luma =
            samples > 0
                    ? std::max(0.0f, static_cast<float>(sum_linear / samples) * 1023.0f /
                                            std::max(profile.white_level, 1.0f))
                    : 0.0f;

    // Auto white balance: the chroma of the near-grey zones, grey world in
    // the log domain.  A zone weighs less the further it is from grey.
    if (tuning.awb_auto > 0.5f && request.wb_auto) {
        double weight = 0.0, cb = 0.0, cr = 0.0;
        for (int zy = 0; zy < kZonesY; zy++) {
            for (int zx = 0; zx < kZonesX; zx++) {
                const double dcb = zone_cb[zy][zx] - 128.0, dcr = zone_cr[zy][zx] - 128.0;
                const double saturation = std::fabs(dcb) + std::fabs(dcr);
                const double luma = zone_y[zy][zx];
                if (luma < 16.0 || luma > 240.0) {
                    continue;
                }
                const double w = 1.0 / (1.0 + saturation * saturation / 400.0);
                weight += w;
                cb += w * dcb;
                cr += w * dcr;
            }
        }
        float want_r = std::exp2f(log_wb_r_), want_b = std::exp2f(log_wb_b_);
        if (weight > 0.0) {
            // Too much Cr is too much red: less of its gain; too much Cb is
            // too much blue, but the blue gain is the one that was too high,
            // so less of it too.
            cb /= weight;
            cr /= weight;
            if (std::fabs(cr) > 1.5) {
                want_r *= std::exp2f(-kChromaToLog2 * static_cast<float>(cr) / 128.0f);
            }
            if (std::fabs(cb) > 1.5) {
                want_b *= std::exp2f(-kChromaToLog2 * static_cast<float>(cb) / 128.0f);
            }
        }
        want_r = std::clamp(want_r, tuning.awb_min_r, tuning.awb_max_r);
        want_b = std::clamp(want_b, tuning.awb_min_b, tuning.awb_max_b);
        log_wb_r_ = std::log2(want_r);
        log_wb_b_ = std::log2(want_b);
    } else {
        // The request's gains.
        log_wb_r_ = std::log2(std::max(request.wb_r, 0.03f));
        log_wb_b_ = std::log2(std::max(request.wb_b, 0.03f));
    }
    const float wb_r = std::exp2f(log_wb_r_);
    const float wb_b = std::exp2f(log_wb_b_);

    // The exposure.  Its unit is the longest exposure at 1x (time_unit);
    // the luma measured per unit tells how much the scene needs.  The most
    // digital gain there is: the tuning's and the sensor's.
    time_unit_ = std::min(tuning.ae_max_exposure_ms, 1000.0f / std::max(ae.min_fps, 1.0f)) * 1e-3f;
    const float digital_max =
            std::min(tuning.ae_max_digital_gain, controlled ? sensor->DigitalGainMax() : 1.0f);
    float want_digital = 1.0f;
    if (request.manual_exposure) {
        // What the request asks for: its exposure time, and its sensitivity
        // (ISO 100 is 1x) as gain, the analog gain first.
        const float gain = std::max(1.0f, request.sensitivity / 100.0f);
        if (controlled) {
            float seconds = std::max(static_cast<float>(request.exposure_ns) * 1e-9f,
                                     tuning.ae_min_exposure_ms * 1e-3f);
            float analog = SnapAnalogGain(
                    profile, std::clamp(gain, profile.analog_min, profile.analog_max));
            const float frame_time = std::max(seconds * 1.05f + 2.0f * line_time,
                                              1.0f / std::max(ae.max_fps, 1.0f));
            if (sensor->Apply(&seconds, &analog, frame_time)) {
                exposure_s_ = seconds;
                analog_ = analog;
            } else {
                ALOGW("camera: %s: the sensor refused exposure %.3f ms gain %.2f",
                      profile.name.c_str(), seconds * 1e3f, analog);
            }
            want_digital = std::clamp(gain / std::max(analog_, 1e-3f), 1.0f, digital_max);
        }
        log_exposure_ = std::log2(std::max(exposure_s_ / time_unit_ * analog_, 1e-4f));
        ae_converged_ = true;
    } else {
        const float sensor_units = std::max(exposure_s_ / time_unit_ * analog_, 1e-6f);
        const float scene = luma / sensor_units;
        const float most = (exposure_s_ / time_unit_) *
                           (controlled ? profile.analog_max : analog_) * digital_max;
        const float want = std::clamp(
                tuning.ae_target * std::exp2f(ae.ev_comp + tuning.ae_ev_comp) /
                        std::max(scene, 1e-9f),
                1e-4f, most);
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

        // Route it: time, then analog gain, then digital gain.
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
        want_digital = std::clamp(exposure / (time_rel * analog), 1.0f, digital_max);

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
    }
    // The sensor's digital gain, what the routing asks for.
    if (controlled) {
        float digital = want_digital;
        digital_ = sensor->SetDigitalGain(&digital) ? digital : 1.0f;
    } else {
        digital_ = 1.0f;
    }

    if (tuning.debug_log > 0.5f) {
        ALOGI("camera: %s: frame %d luma %.4f exposure %.2f ms x%.2f x%.2f (E %.2f) wb %.3f/%.3f%s",
              profile.name.c_str(), frame_count_, luma, exposure_s_ * 1e3f, analog_, digital_,
              std::exp2f(log_exposure_), wb_r, wb_b, ae_converged_ ? "" : " searching");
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

    // The parameters this frame's statistics led to.  The sensor applies
    // the exposure two frames later.
    // White balance: R, Gr, Gb, B in 8.8.
    if (std::fabs(wb_r - applied_wb_r_) * 256.0f >= 1.0f ||
        std::fabs(wb_b - applied_wb_b_) * 256.0f >= 1.0f) {
        const int64_t gains[4] = {
                static_cast<int64_t>(std::lround(std::clamp(wb_r * 256.0f, 1.0f, 1023.0f))), 256,
                256, static_cast<int64_t>(std::lround(std::clamp(wb_b * 256.0f, 1.0f, 1023.0f)))};
        if (controls_->SetControlArray(kIspWbGain, gains, 4)) {
            applied_wb_r_ = gains[0] / 256.0f;
            applied_wb_b_ = gains[3] / 256.0f;
        }
    }
    // The colour matrix of the nearest light sources, or the request's, in
    // 7.0; a diagonal coefficient goes in without its one, which the
    // hardware adds.
    int32_t ccm[9] = {1024, 0, 0, 0, 1024, 0, 0, 0, 1024};
    if (request.has_transform) {
        for (int i = 0; i < 9; i++) {
            ccm[i] = static_cast<int32_t>(std::lround(1024.0f * request.transform[i]));
        }
    } else {
        ColourMatrixFor(profile, wb_r, wb_b, tuning.saturation, ccm);
    }
    int64_t values[9];
    bool changed = false;
    for (int i = 0; i < 9; i++) {
        values[i] = static_cast<int64_t>(std::lround(ccm[i] / 8.0)) - (i % 4 == 0 ? 128 : 0);
        changed = changed || values[i] != applied_ccm_[i];
    }
    if (changed && controls_->SetControlArray(kIspCcm, values, 9)) {
        std::copy(values, values + 9, applied_ccm_);
    }
}

bool IspPipeline::PrepareOutput(const YuvFrame& frame, const CropRegion& crop_in, int out_width,
                                int out_height, int rotation, float sharpen) {
    const RawFrame bounds = {nullptr, frame.width, frame.height, 0};
    const CropRegion crop = ClampCrop(crop_in, bounds);
    const bool turned = rotation == 90 || rotation == 270;
    // The scaled image has the output's size in the sensor's orientation;
    // odd sizes lose their last row or column.
    const int scale_width = (turned ? out_height : out_width) & ~1;
    const int scale_height = (turned ? out_width : out_height) & ~1;
    if (scale_width < 2 || scale_height < 2 || frame.y == nullptr || frame.uv == nullptr ||
        crop.width < 2 || crop.height < 2) {
        return false;
    }
    // The planes take the longer of the two sides as their stride: a turn
    // swaps them.
    const int y_stride = (std::max(scale_width, scale_height) + 63) & ~63;
    const int c_stride = y_stride / 2;
    const size_t luma_size = static_cast<size_t>(y_stride) * std::max(scale_width, scale_height);
    const size_t chroma_size = luma_size / 4;

    // The crop, scaled.
    scaled_.assign(luma_size * 3 / 2, 0);
    uint8_t* scaled_y = scaled_.data();
    uint8_t* scaled_uv = scaled_y + static_cast<size_t>(y_stride) * scale_height;
    if (NV12Scale(frame.y + static_cast<size_t>(crop.top) * frame.y_stride + crop.left,
                  static_cast<int>(frame.y_stride),
                  frame.uv + static_cast<size_t>(crop.top / 2) * frame.uv_stride + crop.left,
                  static_cast<int>(frame.uv_stride), crop.width, crop.height, scaled_y, y_stride,
                  scaled_uv, y_stride, scale_width, scale_height, kFilterBilinear) != 0) {
        ALOGE("camera: ISP output: the scaling of %dx%d to %dx%d failed", crop.width, crop.height,
              scale_width, scale_height);
        return false;
    }

    // As planes, for the turn and the conversions.
    planes_.assign(luma_size + 2 * chroma_size, 0);
    uint8_t* y = planes_.data();
    uint8_t* u = y + luma_size;
    uint8_t* v = u + chroma_size;
    NV12ToI420(scaled_y, y_stride, scaled_uv, y_stride, y, y_stride, u, c_stride, v, c_stride,
               scale_width, scale_height);

    out_width_ = turned ? scale_height : scale_width;
    out_height_ = turned ? scale_width : scale_height;
    out_y_stride_ = y_stride;
    out_c_stride_ = c_stride;
    if (rotation == 0) {
        out_y_ = y;
        out_u_ = u;
        out_v_ = v;
    } else {
        turned_.assign(planes_.size(), 0);
        out_y_ = turned_.data();
        out_u_ = out_y_ + luma_size;
        out_v_ = out_u_ + chroma_size;
        const RotationMode mode =
                rotation == 90 ? kRotate90 : rotation == 180 ? kRotate180 : kRotate270;
        if (I420Rotate(y, y_stride, u, c_stride, v, c_stride, turned_.data(), y_stride,
                       turned_.data() + luma_size, c_stride, turned_.data() + luma_size + chroma_size,
                       c_stride, scale_width, scale_height, mode) != 0) {
            ALOGE("camera: ISP output: the turn by %d failed", rotation);
            return false;
        }
    }

    // The unsharp mask on luma, from a copy.
    if (sharpen > 0.0f) {
        uint8_t* luma = const_cast<uint8_t*>(out_y_);
        luma_copy_.assign(luma_size, 0);
        const auto copy = [&](int begin, int end) {
            std::memcpy(luma_copy_.data() + static_cast<size_t>(begin) * out_y_stride_,
                        luma + static_cast<size_t>(begin) * out_y_stride_,
                        static_cast<size_t>(end - begin) * out_y_stride_);
        };
        const auto sharpen_rows = [&](int begin, int end) {
            RawPipeline::SharpenPlane(luma_copy_.data(), luma, out_y_stride_, out_width_,
                                      out_height_, begin, end, sharpen);
        };
        if (pool_ != nullptr) {
            pool_->RunRows(out_height_, copy);
            pool_->RunRows(out_height_, sharpen_rows);
        } else {
            copy(0, out_height_);
            sharpen_rows(0, out_height_);
        }
    }
    return true;
}

void IspPipeline::WriteYuv420(int row_begin, int row_end, uint8_t* y, uint8_t* cb, uint8_t* cr,
                              int y_stride, int c_stride, int chroma_step) {
    for (int row = row_begin; row < row_end; row++) {
        std::memcpy(y + static_cast<size_t>(row) * y_stride,
                    out_y_ + static_cast<size_t>(row) * out_y_stride_, out_width_);
    }
    const int half_width = out_width_ / 2;
    for (int row = row_begin / 2; row < (row_end + 1) / 2; row++) {
        const uint8_t* u = out_u_ + static_cast<size_t>(row) * out_c_stride_;
        const uint8_t* v = out_v_ + static_cast<size_t>(row) * out_c_stride_;
        uint8_t* cb_row = cb + static_cast<size_t>(row) * c_stride;
        uint8_t* cr_row = cr + static_cast<size_t>(row) * c_stride;
        if (chroma_step == 1) {
            std::memcpy(cb_row, u, half_width);
            std::memcpy(cr_row, v, half_width);
        } else {
            for (int x = 0; x < half_width; x++) {
                cb_row[static_cast<size_t>(x) * chroma_step] = u[x];
                cr_row[static_cast<size_t>(x) * chroma_step] = v[x];
            }
        }
    }
}

void IspPipeline::WriteRgba(int row_begin, int row_end, uint8_t* dst, size_t stride) {
    I420ToARGBMatrix(out_y_ + static_cast<size_t>(row_begin) * out_y_stride_, out_y_stride_,
                     out_u_ + static_cast<size_t>(row_begin / 2) * out_c_stride_, out_c_stride_,
                     out_v_ + static_cast<size_t>(row_begin / 2) * out_c_stride_, out_c_stride_,
                     dst + static_cast<size_t>(row_begin) * stride, static_cast<int>(stride),
                     &kYuvJPEGConstants, out_width_, row_end - row_begin);
}

void IspPipeline::WriteRgb(int row_begin, int row_end, uint8_t* dst) {
    const int stride = out_width_ * 3;
    I420ToRGB24Matrix(out_y_ + static_cast<size_t>(row_begin) * out_y_stride_, out_y_stride_,
                      out_u_ + static_cast<size_t>(row_begin / 2) * out_c_stride_, out_c_stride_,
                      out_v_ + static_cast<size_t>(row_begin / 2) * out_c_stride_, out_c_stride_,
                      dst + static_cast<size_t>(row_begin) * stride, stride, &kYuvJPEGConstants,
                      out_width_, row_end - row_begin);
}

}  // namespace aidl::android::hardware::camera::rockchip
