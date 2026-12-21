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
#include "ThreadPool.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

constexpr int kPlanes = 4;                       // B, Gb, Gr, R
constexpr int kOffsetX[kPlanes] = {0, 1, 0, 1};  // of the plane's lattice in the Bayer pattern
constexpr int kOffsetY[kPlanes] = {0, 0, 1, 1};
constexpr bool kIsLuma[kPlanes] = {false, true, true, false};
constexpr int kLinearMax = 4095;  // the linear tables are 12 bit
constexpr int kGreenPlanes[2] = {1, 2};  // Gb, Gr

// 65536 / n: the two green planes are averaged with weights that depend on
// the output pixel, so the divisor is not a power of two.
uint32_t Reciprocal(int n) {
    static uint32_t table[513];
    static bool ready = false;
    if (!ready) {
        for (int i = 1; i <= 512; i++) {
            table[i] = static_cast<uint32_t>(std::lround(65536.0 / i));
        }
        ready = true;
    }
    return table[std::clamp(n, 1, 512)];
}

// The box of output index |x| along a plane row, normalised.
inline uint32_t Horizontal(const uint32_t* vb, const BoxAxis& a, int x, int32_t norm) {
    const int start = a.start[x];
    const int count = a.count[x];
    uint32_t sum = 0;
    for (int i = start; i < start + count; i++) {
        sum += vb[i];
    }
    uint64_t total = static_cast<uint64_t>(sum) << 8;
    if (a.wl[x] != 0) {
        total += static_cast<uint64_t>(a.wl[x]) * vb[a.left[x]];
    }
    if (a.wr[x] != 0) {
        total += static_cast<uint64_t>(a.wr[x]) * vb[a.right[x]];
    }
    return static_cast<uint32_t>((total * static_cast<uint64_t>(norm)) >> 32);
}

// The output sinks of the row loop: BeginRow(y), Put(x, r, g, b) for every
// column, EndRow().

class RgbaSink {
  public:
    RgbaSink(uint8_t* dst, size_t stride) : dst_(dst), stride_(stride) {}
    void BeginRow(int y) { row_ = dst_ + static_cast<size_t>(y) * stride_; }
    void Put(int x, uint8_t r, uint8_t g, uint8_t b) {
        uint8_t* p = row_ + static_cast<size_t>(x) * 4;
        p[0] = r;
        p[1] = g;
        p[2] = b;
        p[3] = 255;
    }
    void EndRow() {}

  private:
    uint8_t* dst_;
    size_t stride_;
    uint8_t* row_ = nullptr;
};

class RgbSink {
  public:
    RgbSink(uint8_t* dst, int width) : dst_(dst), width_(width) {}
    void BeginRow(int y) { row_ = dst_ + static_cast<size_t>(y) * width_ * 3; }
    void Put(int x, uint8_t r, uint8_t g, uint8_t b) {
        uint8_t* p = row_ + static_cast<size_t>(x) * 3;
        p[0] = r;
        p[1] = g;
        p[2] = b;
    }
    void EndRow() {}

  private:
    uint8_t* dst_;
    int width_;
    uint8_t* row_ = nullptr;
};

// BT.601 full range.  The chroma of 2x2 output pixels is averaged; rows come
// in pairs from an even one, except for a last lone row.
class YuvSink {
  public:
    YuvSink(uint8_t* y, uint8_t* cb, uint8_t* cr, int y_stride, int c_stride, int chroma_step,
            int width, int height)
        : y_(y),
          cb_(cb),
          cr_(cr),
          y_stride_(y_stride),
          c_stride_(c_stride),
          chroma_step_(chroma_step),
          width_(width),
          height_(height),
          first_cb_(width),
          first_cr_(width) {}

    void BeginRow(int y) {
        y_row_ = y_ + static_cast<size_t>(y) * y_stride_;
        row_ = y;
        lone_ = (y == height_ - 1);
    }

    void Put(int x, uint8_t r, uint8_t g, uint8_t b) {
        const int luma = (77 * r + 150 * g + 29 * b) >> 8;
        const int cb = ((-43 * r - 85 * g + 128 * b) >> 8) + 128;
        const int cr = ((128 * r - 107 * g - 21 * b) >> 8) + 128;
        y_row_[x] = static_cast<uint8_t>(luma);
        if ((row_ & 1) == 0) {
            first_cb_[x] = static_cast<uint8_t>(cb);
            first_cr_[x] = static_cast<uint8_t>(cr);
        } else {
            cur_cb_[x] = static_cast<uint8_t>(cb);
            cur_cr_[x] = static_cast<uint8_t>(cr);
        }
    }

    void EndRow() {
        if ((row_ & 1) == 0 && !lone_) {
            return;
        }
        uint8_t* cb_row = cb_ + static_cast<size_t>(row_ / 2) * c_stride_;
        uint8_t* cr_row = cr_ + static_cast<size_t>(row_ / 2) * c_stride_;
        const bool pair = (row_ & 1) != 0;
        for (int x = 0; x < (width_ + 1) / 2; x++) {
            const int a = 2 * x;
            int cb_sum, cr_sum, n;
            if (pair) {
                cb_sum = first_cb_[a] + cur_cb_[a];
                cr_sum = first_cr_[a] + cur_cr_[a];
                n = 2;
                if (a + 1 < width_) {
                    cb_sum += first_cb_[a + 1] + cur_cb_[a + 1];
                    cr_sum += first_cr_[a + 1] + cur_cr_[a + 1];
                    n = 4;
                }
            } else {
                cb_sum = first_cb_[a];
                cr_sum = first_cr_[a];
                n = 1;
                if (a + 1 < width_) {
                    cb_sum += first_cb_[a + 1];
                    cr_sum += first_cr_[a + 1];
                    n = 2;
                }
            }
            cb_row[static_cast<size_t>(x) * chroma_step_] = static_cast<uint8_t>((cb_sum + n / 2) / n);
            cr_row[static_cast<size_t>(x) * chroma_step_] = static_cast<uint8_t>((cr_sum + n / 2) / n);
        }
    }

  private:
    uint8_t* y_;
    uint8_t* cb_;
    uint8_t* cr_;
    size_t y_stride_;
    size_t c_stride_;
    int chroma_step_;
    int width_;
    int height_;
    std::vector<uint8_t> first_cb_, first_cr_, cur_cb_, cur_cr_;
    uint8_t* y_row_ = nullptr;
    int row_ = 0;
    bool lone_ = false;
};

}  // namespace

RawPipeline::RawPipeline(ThreadPool* pool) : pool_(pool) {}

RawPipeline::~RawPipeline() = default;

// A box of |width| samples around the centre of every output index.  The
// centres are centre0 + i * step in samples; the samples are counted from the
// first one of the crop, |in_last| being the last valid index.
void RawPipeline::BuildBoxAxis(float centre0, float step, float width, int length, int in_last,
                               BoxAxis* axis) {
    axis->start.assign(length, 0);
    axis->count.assign(length, 0);
    axis->left.assign(length, -1);
    axis->right.assign(length, -1);
    axis->wl.assign(length, 0);
    axis->wr.assign(length, 0);
    axis->total = static_cast<uint32_t>(width * 256.0f + 0.5f);
    for (int i = 0; i < length; i++) {
        const float centre = centre0 + i * step;
        const float lo = centre - width * 0.5f;
        const float hi = centre + width * 0.5f;
        const int first = static_cast<int>(std::ceil(lo + 0.5f - 1e-4f));
        const int last = static_cast<int>(std::floor(hi - 0.5f + 1e-4f));  // inclusive
        int32_t start = 0, count = 0;
        float overlap_left = 0.0f, overlap_right = 0.0f;
        int32_t sample_left = -1, sample_right = -1;
        if (last >= first) {
            start = std::clamp(first, 0, in_last);
            count = std::clamp(last, 0, in_last) - start + 1;
            overlap_left = (first - 0.5f) - lo;
            if (overlap_left > 1e-4f) {
                sample_left = std::max(first - 1, 0);
            }
            overlap_right = hi - (last + 0.5f);
            if (overlap_right > 1e-4f) {
                sample_right = std::min(last + 1, in_last);
            }
        } else {
            // Narrower than a sample, or straddling two of them.
            const int j = static_cast<int>(std::floor(lo + 0.5f));
            start = std::clamp(j, 0, in_last);
            sample_left = start;
            overlap_left = std::min(hi, j + 0.5f) - lo;
            if (hi > j + 0.5f + 1e-4f) {
                sample_right = std::min(j + 1, in_last);
                overlap_right = hi - (j + 0.5f);
            }
        }
        axis->start[i] = start;
        axis->count[i] = count;
        if (sample_left >= 0) {
            axis->left[i] = sample_left;
            axis->wl[i] = static_cast<uint32_t>(overlap_left * 256.0f + 0.5f);
        }
        if (sample_right >= 0) {
            axis->right[i] = sample_right;
            axis->wr[i] = static_cast<uint32_t>(overlap_right * 256.0f + 0.5f);
        }
    }
}

RawPipeline::Plan RawPipeline::PlanFor(const CropRegion& crop_in, int out_width,
                                       int out_height) const {
    Plan plan;
    plan.raw = source_;
    plan.crop = crop_in;
    plan.out_width = out_width;
    plan.out_height = out_height;
    plan.columns = crop_in.width / 2;
    for (int plane = 0; plane < kPlanes; plane++) {
        plan.luts[plane] = luts_[plane];
    }
    plan.gamma = gamma_;
    plan.ccm = ccm_;

    const float ratio_x = static_cast<float>(crop_in.width) / out_width;
    const float ratio_y = static_cast<float>(crop_in.height) / out_height;
    const float chroma = chroma_radius_;
    const float widths[2] = {ratio_x * 0.5f, ratio_x * chroma * 0.5f};
    for (int lattices = 0; lattices < 2; lattices++) {
        const float ox = static_cast<float>(lattices);
        const float oy = ox;
        BuildBoxAxis((0.5f * ratio_x - ox) * 0.5f - 0.25f, ratio_x * 0.5f, widths[0],
                     out_width, plan.columns - 1, &plan.h_luma[lattices]);
        BuildBoxAxis((0.5f * ratio_x - ox) * 0.5f - 0.25f, ratio_x * 0.5f, widths[1],
                     out_width, plan.columns - 1, &plan.h_chroma[lattices]);
        BuildBoxAxis((0.5f * ratio_y - oy) * 0.5f - 0.25f, ratio_y * 0.5f, ratio_y * 0.5f,
                     out_height, crop_in.height / 2 - 1, &plan.v_luma[lattices]);
        BuildBoxAxis((0.5f * ratio_y - oy) * 0.5f - 0.25f, ratio_y * 0.5f, ratio_y * chroma * 0.5f,
                     out_height, crop_in.height / 2 - 1, &plan.v_chroma[lattices]);
    }
    // The vertical and the horizontal weights are normalised together.
    for (int plane = 0; plane < kPlanes; plane++) {
        const BoxAxis& v = kIsLuma[plane] ? plan.v_luma[kOffsetY[plane]] : plan.v_chroma[kOffsetY[plane]];
        const BoxAxis& h = kIsLuma[plane] ? plan.h_luma[kOffsetX[plane]] : plan.h_chroma[kOffsetX[plane]];
        plan.norm[plane] = static_cast<int32_t>(std::lround(
                4294967296.0 / (static_cast<double>(v.total) * h.total)));
    }
    plan.confidence = ratio_x * 0.5f < 0.75f && ratio_y * 0.5f < 0.75f;
    for (int g = 0; g < 2; g++) {
        const int plane = kGreenPlanes[g];
        plan.tri_x[g].resize(out_width);
        plan.tri_y[g].resize(out_height);
        for (int x = 0; x < out_width; x++) {
            const float u = (0.5f * ratio_x - kOffsetX[plane]) * 0.5f - 0.25f + x * ratio_x * 0.5f;
            const float distance = std::fabs(u - std::round(u));
            plan.tri_x[g][x] = static_cast<uint16_t>(std::lround(256.0f * std::max(0.0f, 1.0f - 2.0f * distance)));
        }
        for (int y = 0; y < out_height; y++) {
            const float v = (0.5f * ratio_y - kOffsetY[plane]) * 0.5f - 0.25f + y * ratio_y * 0.5f;
            const float distance = std::fabs(v - std::round(v));
            plan.tri_y[g][y] = static_cast<uint16_t>(std::lround(256.0f * std::max(0.0f, 1.0f - 2.0f * distance)));
        }
    }
    return plan;
}

template <typename Sink>
void RawPipeline::RenderRows(const Plan& p, int row_begin, int row_end, Sink* sink) {
    const int columns = p.columns;
    std::vector<uint32_t> rows(kPlanes * columns);
    uint32_t* vb[kPlanes];
    for (int plane = 0; plane < kPlanes; plane++) {
        vb[plane] = rows.data() + plane * columns;
    }
    const RawFrame& raw = p.raw;
    const int top = p.crop.top;
    const int left = p.crop.left;
    for (int y = row_begin; y < row_end; y++) {
        // Vertical pass: the weighted sums of the plane rows of this output row.
        for (int plane = 0; plane < kPlanes; plane++) {
            const int oy = kOffsetY[plane];
            const int ox = kOffsetX[plane];
            const BoxAxis& axis = kIsLuma[plane] ? p.v_luma[oy] : p.v_chroma[oy];
            uint32_t* out = vb[plane];
            std::memset(out, 0, columns * sizeof(uint32_t));
            const uint16_t* lut = p.luts[plane];
            const int start = axis.start[y];
            const int count = axis.count[y];
            for (int j = start; j < start + count; j++) {
                const uint16_t* row =
                        raw.data + static_cast<size_t>(top + 2 * j + oy) * raw.stride + left + ox;
                for (int i = 0; i < columns; i++) {
                    out[i] += static_cast<uint32_t>(lut[row[2 * i] & 0x3ff]) << 8;
                }
            }
            if (axis.left[y] >= 0 && axis.wl[y] != 0) {
                const uint16_t* row = raw.data +
                                      static_cast<size_t>(top + 2 * axis.left[y] + oy) * raw.stride +
                                      left + ox;
                for (int i = 0; i < columns; i++) {
                    out[i] += static_cast<uint32_t>(lut[row[2 * i] & 0x3ff]) * axis.wl[y];
                }
            }
            if (axis.right[y] >= 0 && axis.wr[y] != 0) {
                const uint16_t* row = raw.data +
                                      static_cast<size_t>(top + 2 * axis.right[y] + oy) * raw.stride +
                                      left + ox;
                for (int i = 0; i < columns; i++) {
                    out[i] += static_cast<uint32_t>(lut[row[2 * i] & 0x3ff]) * axis.wr[y];
                }
            }
        }
        // Horizontal pass: the four planes at every output pixel.
        sink->BeginRow(y);
        const bool confidence = p.confidence;
        const uint32_t ty_gb = confidence ? p.tri_y[0][y] : 256;
        const uint32_t ty_gr = confidence ? p.tri_y[1][y] : 256;
        for (int x = 0; x < p.out_width; x++) {
            const uint32_t gb = Horizontal(vb[1], p.h_luma[1], x, p.norm[1]);
            const uint32_t gr = Horizontal(vb[2], p.h_luma[0], x, p.norm[2]);
            const uint32_t r = Horizontal(vb[3], p.h_chroma[1], x, p.norm[3]);
            const uint32_t b = Horizontal(vb[0], p.h_chroma[0], x, p.norm[0]);
            uint32_t g;
            if (confidence) {
                const uint32_t w_gb = (p.tri_x[0][x] * ty_gb) >> 8;
                const uint32_t w_gr = (p.tri_x[1][x] * ty_gr) >> 8;
                const uint32_t sum = w_gb + w_gr;
                g = static_cast<uint32_t>(((static_cast<uint64_t>(w_gb) * gb +
                                           static_cast<uint64_t>(w_gr) * gr) *
                                          Reciprocal(static_cast<int>(sum))) >>
                                         16);
            } else {
                g = (gb + gr) >> 1;
            }
            const int32_t* m = p.ccm;
            int rr = (m[0] * static_cast<int32_t>(r) + m[1] * static_cast<int32_t>(g) +
                      m[2] * static_cast<int32_t>(b) + 512) >>
                     10;
            int gg = (m[3] * static_cast<int32_t>(r) + m[4] * static_cast<int32_t>(g) +
                      m[5] * static_cast<int32_t>(b) + 512) >>
                     10;
            int bb = (m[6] * static_cast<int32_t>(r) + m[7] * static_cast<int32_t>(g) +
                      m[8] * static_cast<int32_t>(b) + 512) >>
                     10;
            rr = std::clamp(rr, 0, kLinearMax);
            gg = std::clamp(gg, 0, kLinearMax);
            bb = std::clamp(bb, 0, kLinearMax);
            sink->Put(x, p.gamma[rr], p.gamma[gg], p.gamma[bb]);
        }
        sink->EndRow();
    }
}

void RawPipeline::RenderRgba(const Plan& plan, int row_begin, int row_end, uint8_t* dst,
                             size_t stride) {
    RgbaSink sink(dst, stride);
    RenderRows(plan, row_begin, row_end, &sink);
}

void RawPipeline::RenderRgb(const Plan& plan, int row_begin, int row_end, uint8_t* dst) {
    RgbSink sink(dst, plan.out_width);
    RenderRows(plan, row_begin, row_end, &sink);
}

void RawPipeline::RenderYuv420(const Plan& plan, int row_begin, int row_end, uint8_t* y,
                               uint8_t* cb, uint8_t* cr, int y_stride, int c_stride,
                               int chroma_step) {
    YuvSink sink(y, cb, cr, y_stride, c_stride, chroma_step, plan.out_width, plan.out_height);
    RenderRows(plan, row_begin, row_end, &sink);
}

}  // namespace aidl::android::hardware::camera::rockchip
