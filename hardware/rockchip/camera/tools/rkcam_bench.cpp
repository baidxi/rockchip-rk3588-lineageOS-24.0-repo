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

// rkcam-bench: the per-frame work of the camera HAL's software ISP on one
// captured raw frame, timed stage by stage (on the board, as root).  The
// frame is what rkcam-snap wrote (-o FILE, uncompacted RAW10: a 16-bit
// sample each); it is converted the way the HAL converts an output stream:
// statistics, AE and AWB, the temporal filter (ProcessFrame), the plan of
// the output (PlanFor), the conversion of the rows (RenderRgba or
// RenderYuv420) and the unsharp mask.
//
//   rkcam-bench [--raw FILE] [--size WxH] [--out WxH] [--format rgba|yuv]
//               [--camera N] [--frames N] [--write FILE]
//
// The times are the means over the last three quarters of the frames (the
// first ones warm the 3A and the caches): wall time per frame and the CPU
// time of the process per frame (all threads).  --write keeps the last
// output (RGBA, or YCbCr planes one after another) for a comparison of two
// versions: the same frame and the same IQ give the same output.

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "CameraIq.h"
#include "ImageProcessor.h"
#include "ThreadPool.h"

using aidl::android::hardware::camera::rockchip::AeRequest;
using aidl::android::hardware::camera::rockchip::CameraIq;
using aidl::android::hardware::camera::rockchip::CropRegion;
using aidl::android::hardware::camera::rockchip::FrameState;
using aidl::android::hardware::camera::rockchip::IqStore;
using aidl::android::hardware::camera::rockchip::RawFrame;
using aidl::android::hardware::camera::rockchip::RawPipeline;
using aidl::android::hardware::camera::rockchip::ThreadPool;

namespace {

int Usage() {
    fprintf(stderr,
            "usage: rkcam-bench [--raw FILE] [--size WxH] [--out WxH] [--format rgba|yuv]\n"
            "                   [--camera N] [--frames N] [--write FILE]\n");
    return 2;
}

bool ParseSize(const char* text, int* width, int* height) {
    int w = 0, h = 0;
    if (sscanf(text, "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0 || (w & 1) || (h & 1)) {
        return false;
    }
    *width = w;
    *height = h;
    return true;
}

double Now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

double Cpu() {
    timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

struct Stage {
    double wall = 0.0;
    double cpu = 0.0;
};

}  // namespace

int main(int argc, char** argv) {
    const char* raw_path = "/data/local/tmp/frame.raw";
    const char* write_path = nullptr;
    int raw_width = 1632, raw_height = 1224;
    int out_width = 640, out_height = 480;
    int camera = 0;
    int frames = 60;
    bool yuv = false;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--raw" && i + 1 < argc) {
            raw_path = argv[++i];
        } else if (arg == "--size" && i + 1 < argc) {
            if (!ParseSize(argv[++i], &raw_width, &raw_height)) {
                return Usage();
            }
        } else if (arg == "--out" && i + 1 < argc) {
            if (!ParseSize(argv[++i], &out_width, &out_height)) {
                return Usage();
            }
        } else if (arg == "--format" && i + 1 < argc) {
            const std::string format = argv[++i];
            if (format == "yuv") {
                yuv = true;
            } else if (format != "rgba") {
                return Usage();
            }
        } else if (arg == "--camera" && i + 1 < argc) {
            camera = atoi(argv[++i]);
        } else if (arg == "--frames" && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (arg == "--write" && i + 1 < argc) {
            write_path = argv[++i];
        } else {
            return Usage();
        }
    }
    if (frames < 4) {
        frames = 4;
    }

    const size_t raw_bytes = static_cast<size_t>(raw_width) * raw_height * sizeof(uint16_t);
    std::vector<uint16_t> raw(raw_width * raw_height);
    FILE* file = fopen(raw_path, "rb");
    if (file == nullptr || fread(raw.data(), 1, raw_bytes, file) != raw_bytes) {
        fprintf(stderr, "rkcam-bench: cannot read %zu bytes from %s: %s\n", raw_bytes, raw_path,
                strerror(errno));
        if (file != nullptr) {
            fclose(file);
        }
        return 1;
    }
    fclose(file);

    // What the board's camera runs with.
    IqStore store;
    const CameraIq iq = store.Get(camera);

    ThreadPool pool(4);
    RawPipeline pipeline(&pool);
    const RawFrame frame(raw.data(), raw_width, raw_height, static_cast<size_t>(raw_width));
    // The output shows the centre of the frame (camera3: never squeeze).
    CropRegion crop;
    crop.width = raw_width;
    crop.height = raw_height;
    const double raw_aspect = static_cast<double>(raw_width) / raw_height;
    const double out_aspect = static_cast<double>(out_width) / out_height;
    if (raw_aspect > out_aspect) {
        crop.width = static_cast<int>(raw_height * out_aspect) & ~1;
        crop.left = ((raw_width - crop.width) / 2) & ~1;
    } else if (raw_aspect < out_aspect) {
        crop.height = static_cast<int>(raw_width / out_aspect) & ~1;
        crop.top = ((raw_height - crop.height) / 2) & ~1;
    }

    const size_t out_stride = yuv ? static_cast<size_t>(out_width) : static_cast<size_t>(out_width) * 4;
    std::vector<uint8_t> output(out_stride * out_height * (yuv ? 3 : 1));
    std::vector<uint8_t> unsharpened(output.size());
    AeRequest ae;
    FrameState state;
    enum { kProcess, kPlan, kRender, kSharpen, kStages };
    Stage stage[kStages];
    double frame_wall = 0.0, frame_cpu = 0.0;
    const int measured = frames - frames / 4;
    RawPipeline::Plan plan{};

    for (int n = 0; n < frames; n++) {
        const bool count = n >= frames / 4;
        double wall = Now(), cpu = Cpu();
        pipeline.ProcessFrame(frame, crop, iq, ae, nullptr, &state);
        double next_wall = Now(), next_cpu = Cpu();
        if (count) {
            stage[kProcess].wall += next_wall - wall;
            stage[kProcess].cpu += next_cpu - cpu;
        }
        wall = next_wall;
        cpu = next_cpu;
        plan = pipeline.PlanFor(crop, out_width, out_height);
        next_wall = Now();
        next_cpu = Cpu();
        if (count) {
            stage[kPlan].wall += next_wall - wall;
            stage[kPlan].cpu += next_cpu - cpu;
        }
        wall = next_wall;
        cpu = next_cpu;
        uint8_t* rendered = iq.tuning.sharpen > 0.0f ? unsharpened.data() : output.data();
        if (yuv) {
            uint8_t* y = rendered;
            uint8_t* cb = y + out_stride * out_height;
            uint8_t* cr = cb + (out_stride / 2) * (out_height / 2);
            pool.RunRows(out_height, [&](int begin, int end) {
                pipeline.RenderYuv420(plan, begin, end, y, cb, cr, out_width, out_width / 2, 1);
            });
        } else {
            pool.RunRows(out_height, [&](int begin, int end) {
                pipeline.RenderRgba(plan, begin, end, rendered, out_stride);
            });
        }
        next_wall = Now();
        next_cpu = Cpu();
        if (count) {
            stage[kRender].wall += next_wall - wall;
            stage[kRender].cpu += next_cpu - cpu;
        }
        wall = next_wall;
        cpu = next_cpu;
        if (iq.tuning.sharpen > 0.0f) {
            pool.RunRows(out_height, [&](int begin, int end) {
                if (yuv) {
                    RawPipeline::SharpenPlane(unsharpened.data(), output.data(), out_stride,
                                              out_width, out_height, begin, end, iq.tuning.sharpen);
                } else {
                    RawPipeline::SharpenRgba(unsharpened.data(), output.data(), out_stride,
                                             out_width, out_height, begin, end, iq.tuning.sharpen);
                }
            });
            next_wall = Now();
            next_cpu = Cpu();
            if (count) {
                stage[kSharpen].wall += next_wall - wall;
                stage[kSharpen].cpu += next_cpu - cpu;
            }
            wall = next_wall;
            cpu = next_cpu;
        }
    }
    for (int s = 0; s < kStages; s++) {
        frame_wall += stage[s].wall;
        frame_cpu += stage[s].cpu;
    }

    printf("%s: %dx%d -> %dx%d %s, %d frames, mean of %d\n", iq.sensor.name.c_str(), raw_width,
           raw_height, out_width, out_height, yuv ? "yuv" : "rgba", frames, measured);
    static const char* const names[kStages] = {"process (filter, stats, 3A)", "plan", "render",
                                               "sharpen"};
    for (int s = 0; s < kStages; s++) {
        printf("  %-30s %7.3f ms wall  %7.3f ms cpu\n", names[s], stage[s].wall * 1e3 / measured,
               stage[s].cpu * 1e3 / measured);
    }
    printf("  %-30s %7.3f ms wall  %7.3f ms cpu  (%.1f fps on this time)\n", "frame",
           frame_wall * 1e3 / measured, frame_cpu * 1e3 / measured, measured / frame_wall);

    if (write_path != nullptr) {
        FILE* out = fopen(write_path, "wb");
        if (out == nullptr ||
            fwrite(output.data(), 1, output.size(), out) != output.size()) {
            fprintf(stderr, "rkcam-bench: cannot write %s: %s\n", write_path, strerror(errno));
            return 1;
        }
        fclose(out);
    }
    return 0;
}
