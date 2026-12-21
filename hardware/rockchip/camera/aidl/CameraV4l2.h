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
#include <linux/videodev2.h>
#include <mutex>
#include <string>
#include <vector>

#include "V4l2Controls.h"

namespace aidl::android::hardware::camera::rockchip {

// Minimal V4L2 MMAP capture wrapper: the rk-vicap raw capture nodes (one
// uncompacted 16-bit-per-pixel Bayer frame per buffer, the low 10 bits carry
// the RAW10 sample) and the mainpath node of the ISP (NV12).  The wrapper
// maps a small ring of MMAP buffers and keeps them queued while streaming.
class CameraV4l2 : public V4l2Controls {
  public:
    struct Frame {
        const void* data = nullptr;
        uint32_t index = 0;
        uint32_t bytes_used = 0;
        int64_t timestamp_ns = 0;
    };

    CameraV4l2() = default;
    ~CameraV4l2();
    CameraV4l2(const CameraV4l2&) = delete;
    CameraV4l2& operator=(const CameraV4l2&) = delete;

    // Checks that |node| is an rk-vicap capture node of the given raw size.
    static bool Probe(const std::string& node, int width, int height);

    // Opens and configures |node| for the sensor's raw format and maps the
    // capture buffers.  With a size, the sensor is asked for that mode first
    // (VIDIOC_S_FMT); a driver that cannot switch gives its fixed size
    // instead.  Does not start streaming.
    bool Open(const std::string& node, int width = 0, int height = 0);
    // The same for the ISP's mainpath node (driver rkisp3): NV12 of |width|
    // x |height|.  The sensor's mode follows the size when it has to: the
    // driver asks the sensor for one that covers it.
    bool OpenIsp(const std::string& node, int width, int height);
    void Close();

    bool Start();
    void Stop();

    // Waits up to |timeout_ms| for a captured frame.  The frame's buffer is
    // not requeued until Queue() is called with its index.
    bool Dequeue(Frame* frame, int timeout_ms);
    bool Queue(uint32_t index);

    int width() const { return width_; }
    int height() const { return height_; }
    size_t bytes_per_line() const { return bytes_per_line_; }
    bool IsOpen() const { return fd_ >= 0; }
    bool is_nv12() const { return pixel_format_ == V4L2_PIX_FMT_NV12; }
    // Where the chroma of an NV12 buffer starts: the luma is stored for the
    // height rounded up to 16 lines.
    size_t chroma_offset() const {
        return bytes_per_line_ * ((static_cast<size_t>(height_) + 15) & ~size_t(15));
    }
    // The frame the ISP takes, as the node's crop selection target tells
    // it: the sensor's mode.
    bool InputSize(int* width, int* height);

    // The V4L2 controls of the node: with the mainline Rockchip capture
    // driver they are the sensor's (exposure, gain, blanking), passed on by
    // the rk-vicap video node.
    bool QueryControl(uint32_t id, int64_t* value, int64_t* minimum = nullptr,
                      int64_t* maximum = nullptr) override;
    bool SetControl(uint32_t id, int64_t value) override;
    bool GetControlArray(uint32_t id, int64_t* values, uint32_t count) override;
    bool SetControlArray(uint32_t id, const int64_t* values, uint32_t count) override;

  private:
    __u32 BufferType() const;
    bool OpenFormat(const std::string& node, const char* driver, uint32_t format, int width,
                    int height);
    int fd_ = -1;
    int width_ = 0;
    int height_ = 0;
    uint32_t pixel_format_ = 0;
    size_t bytes_per_line_ = 0;
    size_t size_image_ = 0;
        std::vector<void*> buffers_;
    std::vector<size_t> buffer_lengths_;
    bool streaming_ = false;
    bool cached_buffers_ = false;
    bool mplane_ = false;       // the ISP's node: the multi-planar API with one memory plane
    std::mutex ioctl_lock_;
};

}  // namespace aidl::android::hardware::camera::rockchip
