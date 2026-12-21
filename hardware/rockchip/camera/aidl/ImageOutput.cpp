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

// The output passes of the pipeline: the unsharp mask and the JPEG encoder.

#include <algorithm>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <jpeglib.h>
#include <log/log.h>

#include "ImageProcessor.h"
#include "ThreadPool.h"

namespace aidl::android::hardware::camera::rockchip {

namespace {

inline uint8_t ClampByte(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// [1 2 1] / 4 along a row, the edges replicated.
void BlurRow(const uint8_t* in, uint8_t* out, int width) {
    for (int x = 0; x < width; x++) {
        out[x] = static_cast<uint8_t>((in[std::max(x - 1, 0)] + 2 * in[x] +
                                       in[std::min(x + 1, width - 1)] + 2) >>
                                      2);
    }
}

// The luma (BT.601) of an RGBA row.
void RgbaLuma(const uint8_t* in, uint8_t* out, int width) {
    for (int x = 0; x < width; x++) {
        out[x] = static_cast<uint8_t>((77 * in[4 * x] + 150 * in[4 * x + 1] + 29 * in[4 * x + 2]) >>
                                      8);
    }
}

void IdentityLuma(const uint8_t* in, uint8_t* out, int width) {
    std::memcpy(out, in, width);
}

// Rows [begin, end): the detail of a pixel, its luma minus the [1 2 1] x
// [1 2 1] blur of the luma, is added back with |amount| (Q8).  |luma| turns
// a row into its luma; emit() writes an output row from the luma row and
// the blurred luma of the rows before, of and after it.
template <typename Luma, typename Emit>
void UnsharpBand(const uint8_t* src, size_t stride, int width, int height, int begin, int end,
                 int amount, Luma luma, Emit emit) {
    std::vector<uint8_t> h0(width), h1(width), h2(width), row(width);
    const auto blurred = [&](int y, std::vector<uint8_t>& out) {
        luma(src + static_cast<size_t>(std::clamp(y, 0, height - 1)) * stride, row.data(), width);
        BlurRow(row.data(), out.data(), width);
    };
    blurred(begin - 1, h0);
    blurred(begin, h1);
    blurred(begin + 1, h2);
    for (int y = begin; y < end; y++) {
        luma(src + static_cast<size_t>(y) * stride, row.data(), width);
        emit(src + static_cast<size_t>(y) * stride, row.data(), h0.data(), h1.data(), h2.data());
        if (y + 1 < end) {
            h0.swap(h1);
            h1.swap(h2);
            blurred(y + 2, h2);
        }
    }
}

struct JpegErrorManager {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
};

void JpegErrorExit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegErrorManager*>(cinfo->err);
    longjmp(err->jump, 1);
}

}  // namespace

void RawPipeline::SharpenPlane(const uint8_t* src, uint8_t* dst, size_t stride, int width,
                               int height, int row_begin, int row_end, float amount) {
    if (amount <= 0.0f) {
        for (int y = row_begin; y < row_end; y++) {
            std::memcpy(dst + static_cast<size_t>(y) * stride, src + static_cast<size_t>(y) * stride,
                        width);
        }
        return;
    }
    const int q8 = static_cast<int>(std::lround(amount * 255.0f));
    UnsharpBand(src, stride, width, height, row_begin, row_end, q8, IdentityLuma,
                [&](const uint8_t* in, const uint8_t* luma, const uint8_t* h0, const uint8_t* h1,
                    const uint8_t* h2) {
                    uint8_t* out = dst + static_cast<size_t>(in - src);
                    for (int x = 0; x < width; x++) {
                        const int blur = (h0[x] + 2 * h1[x] + h2[x] + 2) >> 2;
                        out[x] = ClampByte(in[x] + (((luma[x] - blur) * q8) >> 8));
                    }
                });
}

void RawPipeline::SharpenRgba(const uint8_t* src, uint8_t* dst, size_t stride, int width,
                              int height, int row_begin, int row_end, float amount) {
    if (amount <= 0.0f) {
        for (int y = row_begin; y < row_end; y++) {
            std::memcpy(dst + static_cast<size_t>(y) * stride, src + static_cast<size_t>(y) * stride,
                        static_cast<size_t>(width) * 4);
        }
        return;
    }
    const int q8 = static_cast<int>(std::lround(amount * 255.0f));
    UnsharpBand(src, stride, width, height, row_begin, row_end, q8, RgbaLuma,
                [&](const uint8_t* in, const uint8_t* luma, const uint8_t* h0, const uint8_t* h1,
                    const uint8_t* h2) {
                    uint8_t* out = dst + static_cast<size_t>(in - src);
                    for (int x = 0; x < width; x++) {
                        const int blur = (h0[x] + 2 * h1[x] + h2[x] + 2) >> 2;
                        const int detail = ((luma[x] - blur) * q8) >> 8;
                        out[4 * x] = ClampByte(in[4 * x] + detail);
                        out[4 * x + 1] = ClampByte(in[4 * x + 1] + detail);
                        out[4 * x + 2] = ClampByte(in[4 * x + 2] + detail);
                        out[4 * x + 3] = 255;
                    }
                });
}

bool RawPipeline::EncodeJpeg(const uint8_t* rgb, int width, int height, int quality,
                             int rotation_degrees, ThreadPool* pool, std::vector<uint8_t>* jpeg) {
    if (rgb == nullptr || jpeg == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    jpeg->clear();
    int rotation = ((rotation_degrees % 360) + 360) % 360;
    rotation = (rotation / 90) * 90;
    const bool swapped = rotation == 90 || rotation == 270;
    const int enc_width = swapped ? height : width;
    const int enc_height = swapped ? width : height;

    // The image is rotated clockwise; a row of the result is a column of the
    // source for 90 and 270, so the rotation goes through a second buffer.
    std::vector<uint8_t> rotated;
    const uint8_t* image = rgb;
    if (rotation != 0) {
        rotated.resize(static_cast<size_t>(width) * height * 3);
        const int lanes = std::max(1, std::min(enc_height / 16, pool != nullptr ? pool->lanes() : 1));
        auto rotate = [&](int begin, int end) {
            for (int y = begin; y < end; y++) {
                uint8_t* out = rotated.data() + static_cast<size_t>(y) * enc_width * 3;
                for (int x = 0; x < enc_width; x++) {
                    int sx, sy;
                    switch (rotation) {
                        case 90:
                            sx = y;
                            sy = height - 1 - x;
                            break;
                        case 180:
                            sx = width - 1 - x;
                            sy = height - 1 - y;
                            break;
                        default:  // 270
                            sx = width - 1 - y;
                            sy = x;
                            break;
                    }
                    std::memcpy(out + static_cast<size_t>(x) * 3,
                                rgb + (static_cast<size_t>(sy) * width + sx) * 3, 3);
                }
            }
        };
        if (lanes <= 1 || pool == nullptr) {
            rotate(0, enc_height);
        } else {
            pool->Run(lanes, [enc_height, lanes, rotate](int lane) {
                const int per = (enc_height + lanes - 1) / lanes;
                rotate(std::min(enc_height, lane * per), std::min(enc_height, (lane + 1) * per));
            });
        }
        image = rotated.data();
    }

    jpeg_compress_struct cinfo = {};
    JpegErrorManager jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = JpegErrorExit;
    unsigned char* mem = nullptr;
    unsigned long mem_size = 0;
    std::vector<JSAMPROW> rows(static_cast<size_t>(enc_height));

    if (setjmp(jerr.jump) != 0) {
        jpeg_destroy_compress(&cinfo);
        std::free(mem);
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &mem, &mem_size);
    cinfo.image_width = static_cast<JDIMENSION>(enc_width);
    cinfo.image_height = static_cast<JDIMENSION>(enc_height);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, std::clamp(quality, 1, 100), TRUE);
    jpeg_start_compress(&cinfo, TRUE);
    for (int y = 0; y < enc_height; y++) {
        rows[y] = const_cast<JSAMPROW>(image + static_cast<size_t>(y) * enc_width * 3);
    }
    while (cinfo.next_scanline < cinfo.image_height) {
        jpeg_write_scanlines(&cinfo, rows.data() + cinfo.next_scanline,
                             cinfo.image_height - cinfo.next_scanline);
    }
    jpeg_finish_compress(&cinfo);
    jpeg->assign(mem, mem + mem_size);

    std::free(mem);
    jpeg_destroy_compress(&cinfo);
    return true;
}

}  // namespace aidl::android::hardware::camera::rockchip
