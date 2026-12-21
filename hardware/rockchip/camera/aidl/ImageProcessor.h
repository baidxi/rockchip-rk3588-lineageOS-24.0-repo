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

namespace aidl::android::hardware::camera::rockchip {

class ThreadPool;

// Uncompacted RAW10 Bayer frame as rk-vicap delivers it: one little-endian
// 16-bit sample per pixel (the low 10 bits carry the RAW10 value), BGGR
// order: (0,0)=B, (0,1)=Gb, (1,0)=Gr, (1,1)=R.
struct RawFrame {
    const uint16_t* data = nullptr;
    int width = 0;
    int height = 0;
    size_t stride = 0;  // samples per row
};

// The part of the raw frame (raw coordinates, even) that the outputs show.
struct CropRegion {
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
};

// Programming of the sensor; the session implements it with the V4L2
// controls of the capture node.  When the driver has none (Available() is
// false) the pipeline works with digital gain only.
class SensorExposure {
  public:
    virtual ~SensorExposure() = default;
    virtual bool Available() const = 0;
    // exposure time, analog gain (x) and frame duration; on return the first
    // two are what the driver programmed (rounded to its lines and gain
    // steps).  Returns false when the driver refused.
    virtual bool Apply(float* exposure_s, float* analog_gain, float frame_s) = 0;
    // Geometry of the current mode: the time of one line and the limits.
    virtual float LineTime() const = 0;
    virtual int MinExposureLines() const = 0;
    virtual int MaxFrameLines() const = 0;
    // The sensor's digital gain (x), when it has one: on return what the
    // driver programmed.  False when the driver has none or refused.
    virtual bool SetDigitalGain(float* gain) {
        (void)gain;
        return false;
    }
    // The most digital gain the sensor has (x); 1 when it has none.
    virtual float DigitalGainMax() const {
        return 1.0f;
    }
};

// The 3A state of the latest processed frame.
struct FrameState {
    float exposure_s = 0.0f;   // sensor exposure time
    float analog_gain = 1.0f;  // x
    float digital_gain = 1.0f; // x
    float exposure = 1.0f;     // time * analog * digital, in units of the longest exposure at 1x
    float exposure_gain_s = 0.0f;  // exposure time * analog * digital gain, seconds
    float wb_r = 1.0f;
    float wb_b = 1.0f;
    float mean_luma = 0.0f;    // linear mean of the crop before the digital gain (0..1)
    bool ae_converged = true;
    bool sensor_controlled = false;
};

// What a request asks of the 3A.
struct AeRequest {
    bool ae_auto = true;
    bool awb_auto = true;
    float ev_comp = 0.0f;
    float min_fps = 15.0f;
    float max_fps = 30.0f;
    // Metering under the flash: the AE takes large steps (|ae_fast|), makes
    // no step on a frame that was not yet exposed with the last change
    // (|ae_hold|), and starts over from |ae_start_log2| (log2 of time x gain
    // in units of the longest exposure at 1x) when |ae_restart| is set.
    bool ae_fast = false;
    bool ae_hold = false;
    bool ae_restart = false;
    float ae_start_log2 = 0.0f;
};

// A normalised box filter along one axis of a Bayer plane: for an output
// index, the samples [start, start + count) weigh 1 (Q8: 256), the sample
// before them |left| weighs wl and the one after them |right| weighs wr
// (-1: none).  The weights of an output index sum to |total|.
struct BoxAxis {
    std::vector<int32_t> start;
    std::vector<int32_t> count;
    std::vector<int32_t> left;
    std::vector<int32_t> right;
    std::vector<uint32_t> wl;
    std::vector<uint32_t> wr;
    uint32_t total = 256;
};

// The software ISP between the raw frames and the output streams.
//
// Per frame: statistics over the crop region, AE (exposure time, then analog
// gain, then digital gain), AWB (grey world), the temporal noise filter; the
// digital gain and the white balance are folded into per-channel lookup
// tables.  Per output stream: a box filter over the four Bayer planes (area
// averaging when scaling down, bilinear demosaic otherwise) with a wider box
// for red and blue than for green, the stock colour matrix of the nearest
// light sources, and a gamma curve.
class RawPipeline {
  public:
    // Everything a conversion of one output stream needs.
    struct Plan {
        RawFrame raw;
        CropRegion crop;
        int out_width = 0;
        int out_height = 0;
        int columns = 0;                // Bayer samples of one plane in a row of the crop
        const uint16_t* luts[4] = {};   // B, Gb, Gr, R: RAW10 value -> 12-bit linear
        const uint8_t* gamma = nullptr; // 12-bit linear -> 8 bit
        const int32_t* ccm = nullptr;   // 9 coefficients, Q10
        int32_t norm[4] = {};         // per plane: (vertical * horizontal) normalisation
        // Box filters of the output rows/columns, by the offset (0 or 1) of
        // the plane's lattice in the Bayer pattern.
        BoxAxis v_luma[2], v_chroma[2], h_luma[2], h_chroma[2];
        std::vector<uint16_t> tri_x[2];  // Gb, Gr: closeness of an output column to the lattice
        std::vector<uint16_t> tri_y[2];  // Gb, Gr: the same for the rows
        bool confidence = false;         // weigh the two green planes by tri_x/tri_y
    };

    explicit RawPipeline(ThreadPool* pool);
    ~RawPipeline();

    // Forgets the temporal filter history and the 3A state (stream start).
    void Reset();

    // Processes one raw frame with the IQ (sensor calibration and tuning)
    // |iq|.  |state| receives the 3A values the outputs of this frame are
    // converted with.  Returns the frame to convert from: the raw frame
    // itself, or the temporally filtered copy the pipeline keeps (valid until
    // the next ProcessFrame).
    const RawFrame ProcessFrame(const RawFrame& raw, const CropRegion& crop, const CameraIq& iq,
                                const AeRequest& ae, SensorExposure* sensor, FrameState* state);

    // The plan of one output stream for the frame ProcessFrame() returned
    // last (its tables are valid until the next ProcessFrame).  |crop| is in
    // raw coordinates.
    Plan PlanFor(const CropRegion& crop, int out_width, int out_height) const;

    // Conversions of output rows [row_begin, row_end).  Bands of rows are
    // independent, so a thread pool may split them.  For the YCbCr
    // conversions |row_begin| and the band length must be even (chroma is
    // averaged over 2x2 output pixels), except for a last band of one row.
    void RenderRgba(const Plan& plan, int row_begin, int row_end, uint8_t* dst, size_t stride);
    void RenderYuv420(const Plan& plan, int row_begin, int row_end, uint8_t* y, uint8_t* cb,
                      uint8_t* cr, int y_stride, int c_stride, int chroma_step);
    // RGB888, a row of out_width * 3 bytes (for the JPEG encoder).
    void RenderRgb(const Plan& plan, int row_begin, int row_end, uint8_t* dst);

    // Unsharp mask on luma of an output RenderRgba() wrote.
    // Unsharp mask on luma: rows [row_begin, row_end) of |src| go to |dst|
    // (|src| is only read, so bands may run on different threads).
    static void SharpenRgba(const uint8_t* src, uint8_t* dst, size_t stride, int width,
                            int height, int row_begin, int row_end, float amount);
    // The same for an 8-bit plane.
    static void SharpenPlane(const uint8_t* src, uint8_t* dst, size_t stride, int width,
                             int height, int row_begin, int row_end, float amount);

    // Encodes an RGB888 image (width * 3 bytes a row), rotated clockwise by
    // rotation_degrees (0/90/180/270) so that it matches
    // android.jpeg.orientation.  The bands of the rotation run on |pool|.
    static bool EncodeJpeg(const uint8_t* rgb, int width, int height, int quality,
                           int rotation_degrees, ThreadPool* pool, std::vector<uint8_t>* jpeg);

  private:
    static void BuildBoxAxis(float centre0, float step, float width, int length, int in_last,
                             BoxAxis* axis);
    template <typename Sink>
    static void RenderRows(const Plan& plan, int row_begin, int row_end, Sink* sink);

    ThreadPool* pool_;

    // Per frame: the frame the outputs are converted from and its tables.
    RawFrame source_;
    float chroma_radius_ = 2.0f;
    alignas(64) uint16_t luts_[4][1024];
    alignas(64) uint8_t gamma_[4096];
    int32_t ccm_[9];

    // 3A state.
    bool first_frame_ = true;
    int frame_count_ = 0;
    float log_exposure_ = 0.0f;   // log2 of time * analog * digital
    float time_unit_ = 0.0f;      // the exposure of 1.0 in the unit above, seconds
    float exposure_s_ = 0.0f;     // sensor exposure time
    float analog_ = 1.0f;         // sensor analog gain, x
    float digital_ = 1.0f;        // digital gain, x
    float log_wb_r_ = 0.0f;
    float log_wb_b_ = 0.0f;
    bool ae_converged_ = false;
    bool history_valid_ = false;  // filtered_ holds the previous frame
    double mean_green_ = 0.0;      // of the previous frame, for the noise threshold

    // The temporally filtered frame.
    std::vector<uint16_t> filtered_;
};

}  // namespace aidl::android::hardware::camera::rockchip
