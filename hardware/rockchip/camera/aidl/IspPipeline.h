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

#include <cstddef>
#include <cstdint>
#include <vector>

#include "CameraIq.h"
#include "ImageProcessor.h"
#include "V4l2Controls.h"

namespace aidl::android::hardware::camera::rockchip {

class ThreadPool;

// One frame of the ISP: NV12, BT.601 in the full range, in the sensor's
// orientation.  The chroma starts the luma plane's size behind it.
struct YuvFrame {
    const uint8_t* y = nullptr;
    const uint8_t* uv = nullptr;
    int width = 0;
    int height = 0;
    size_t y_stride = 0;
    size_t uv_stride = 0;
};

// What a request fixes by hand; the rest is automatic.
struct IspRequest {
    bool wb_auto = true;         // false: |wb_r| and |wb_b| (the request's gains)
    float wb_r = 1.0f;
    float wb_b = 1.0f;
    bool has_transform = false;  // the request's colour matrix: rows R, G, B, 1 is unity
    float transform[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    bool manual_exposure = false;  // AE off: |exposure_ns| and |sensitivity| (ISO, 100 is 1x)
    int64_t exposure_ns = 0;
    int32_t sensitivity = 100;
};

// The SoC's ISP (the rkisp3 driver) with the 3A around it.
//
// Per frame: statistics of a 16 x 12 grid over the crop region of the ISP's
// output; AE (exposure time, then the sensor's analog gain, then its digital
// gain) on the luma linearised through the ISP's gamma curve; AWB on the
// chroma of the near-grey zones.  The white balance gains and the colour
// matrix of the nearest light sources go to the ISP as its parameters, and
// the exposure to the sensor through the node's controls.  Per output
// stream: the frame is scaled and turned with libyuv (the ISP's output is in
// the sensor's orientation) and written as YCbCr, RGBA or RGB.
class IspPipeline {
  public:
    IspPipeline(V4l2Controls* controls, ThreadPool* pool);
    ~IspPipeline();

    // A stream starts: the 3A starts over and the sensor's black level goes
    // to the ISP.  The luma is measured through the ISP's stock gamma curve
    // (kLinearOfLevel).
    void Start(const SensorProfile& profile, const CameraTuning& tuning);

    // The 3A of one frame.  |state| receives the values this frame's
    // statistics led to.
    void ProcessFrame(const YuvFrame& frame, const CropRegion& crop, const CameraIq& iq,
                      const AeRequest& ae, const IspRequest& request, SensorExposure* sensor,
                      FrameState* state);

    // Makes the output of one stream from |frame|: its |crop| scaled to
    // |out_width| x |out_height|, turned by |rotation| degrees clockwise (0,
    // 90, 180, 270; the streams are in the display's orientation), with the
    // unsharp mask |sharpen| on luma.  The sizes are cut to even numbers.
    // The Write... functions work on it until the next call.
    bool PrepareOutput(const YuvFrame& frame, const CropRegion& crop, int out_width,
                       int out_height, int rotation, float sharpen);

    int width() const { return out_width_; }
    int height() const { return out_height_; }

    // Rows [row_begin, row_end) of the output.  The bands must start at an
    // even row and have an even length, except for a last band of one row.
    // YCbCr planes with their own strides; |chroma_step| is the distance of
    // two samples in bytes (1: planar, 2: Cb and Cr interleaved).
    void WriteYuv420(int row_begin, int row_end, uint8_t* y, uint8_t* cb, uint8_t* cr,
                     int y_stride, int c_stride, int chroma_step);
    // RGBA_8888, a row of |stride| bytes.
    void WriteRgba(int row_begin, int row_end, uint8_t* dst, size_t stride);
    // RGB888, a row of width() * 3 bytes.
    void WriteRgb(int row_begin, int row_end, uint8_t* dst);

  private:

    V4l2Controls* controls_;
    ThreadPool* pool_;

    // The IQ of the running stream.
    SensorProfile profile_;
    CameraTuning tuning_;


    // What went to the ISP last, to write only what changed.
    float applied_wb_r_ = 0.0f;
    float applied_wb_b_ = 0.0f;
    int32_t applied_ccm_[9] = {};

    // 3A state.
    bool first_frame_ = true;
    int frame_count_ = 0;
    float log_exposure_ = 0.0f;  // log2 of time * analog * digital, in units of the longest exposure at 1x
    float time_unit_ = 0.0f;     // the exposure of 1.0 in the unit above, seconds
    float exposure_s_ = 0.0f;    // sensor exposure time
    float analog_ = 1.0f;        // sensor analog gain, x
    float digital_ = 1.0f;       // sensor digital gain, x
    float log_wb_r_ = 0.0f;
    float log_wb_b_ = 0.0f;
    bool ae_converged_ = false;

    // The output in the making: the crop scaled (NV12), as planes, and
    // turned; luma_copy_ serves the unsharp mask.
    std::vector<uint8_t> scaled_;
    std::vector<uint8_t> planes_;
    std::vector<uint8_t> turned_;
    std::vector<uint8_t> luma_copy_;
    const uint8_t* out_y_ = nullptr;
    const uint8_t* out_u_ = nullptr;
    const uint8_t* out_v_ = nullptr;
    int out_width_ = 0;
    int out_height_ = 0;
    int out_y_stride_ = 0;
    int out_c_stride_ = 0;
};

}  // namespace aidl::android::hardware::camera::rockchip
