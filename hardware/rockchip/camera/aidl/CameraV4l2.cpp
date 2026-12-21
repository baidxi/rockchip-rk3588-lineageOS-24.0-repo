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

#include "CameraV4l2.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <log/log.h>

namespace aidl::android::hardware::camera::rockchip {

namespace {

constexpr const char* kDriverName = "rk-vicap";
constexpr const char* kIspDriverName = "rkisp3";
constexpr uint32_t kRequestBuffers = 4;

int Xioctl(int fd, unsigned long request, void* arg) {
    int ret;
    do {
        ret = ioctl(fd, request, arg);
    } while (ret == -1 && errno == EINTR);
    return ret;
}

}  // namespace

CameraV4l2::~CameraV4l2() {
    Close();
}

bool CameraV4l2::Probe(const std::string& node, int width, int height) {
    int fd = open(node.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    bool ok = false;
    v4l2_capability cap = {};
    if (Xioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 &&
        strcmp(reinterpret_cast<const char*>(cap.driver), kDriverName) == 0 &&
        (cap.device_caps & V4L2_CAP_VIDEO_CAPTURE)) {
        v4l2_format fmt = {};
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (Xioctl(fd, VIDIOC_G_FMT, &fmt) == 0 &&
            fmt.fmt.pix.width == static_cast<uint32_t>(width) &&
            fmt.fmt.pix.height == static_cast<uint32_t>(height) &&
            fmt.fmt.pix.pixelformat == V4L2_PIX_FMT_SBGGR10) {
            ok = true;
        }
    }

    close(fd);
    return ok;
}

bool CameraV4l2::Open(const std::string& node, int width, int height) {
    return OpenFormat(node, kDriverName, V4L2_PIX_FMT_SBGGR10, width, height);
}

bool CameraV4l2::OpenIsp(const std::string& node, int width, int height) {
    return OpenFormat(node, kIspDriverName, V4L2_PIX_FMT_NV12, width, height);
}

bool CameraV4l2::OpenFormat(const std::string& node, const char* driver, uint32_t format,
                            int width, int height) {
    Close();

    fd_ = open(node.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) {
        ALOGE("camera: open %s failed: %s", node.c_str(), strerror(errno));
        return false;
    }

    v4l2_capability cap = {};
    mplane_ = format == V4L2_PIX_FMT_NV12;
    const uint32_t capture_caps =
            mplane_ ? V4L2_CAP_VIDEO_CAPTURE_MPLANE : V4L2_CAP_VIDEO_CAPTURE;
    // The driver's name up to the given one: the ISP driver as a module for a
    // running board (tests/ispmod.sh) binds under "rkisp3-m".
    if (Xioctl(fd_, VIDIOC_QUERYCAP, &cap) < 0 ||
        strncmp(reinterpret_cast<const char*>(cap.driver), driver, strlen(driver)) != 0 ||
        !(cap.device_caps & capture_caps)) {
        ALOGE("camera: %s is not a %s capture node", node.c_str(), driver);
        Close();
        return false;
    }

    v4l2_format fmt = {};
    fmt.type = BufferType();
    if (Xioctl(fd_, VIDIOC_G_FMT, &fmt) < 0) {
        ALOGE("camera: VIDIOC_G_FMT on %s failed: %s", node.c_str(), strerror(errno));
        Close();
        return false;
    }
    if (fmt.fmt.pix.width == 0 || fmt.fmt.pix.height == 0) {
        ALOGE("camera: %s has no format", node.c_str());
        Close();
        return false;
    }
    // The format is asked for, not assumed: the node may be left on another
    // of its formats (a multi-planar one, by a tool).
    fmt.fmt.pix.pixelformat = format;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;
    fmt.fmt.pix_mp.num_planes = 0;
    if (width > 0 && height > 0) {
        fmt.fmt.pix.width = static_cast<uint32_t>(width);
        fmt.fmt.pix.height = static_cast<uint32_t>(height);
    }
    if (Xioctl(fd_, VIDIOC_S_FMT, &fmt) < 0) {
        ALOGE("camera: VIDIOC_S_FMT on %s failed: %s", node.c_str(), strerror(errno));
        Close();
        return false;
    }

    if (mplane_ && fmt.fmt.pix_mp.num_planes != 1) {
        ALOGE("camera: %s: NV12 as %u memory planes, not one", node.c_str(),
              fmt.fmt.pix_mp.num_planes);
        Close();
        return false;
    }
    width_ = fmt.fmt.pix.width;
    height_ = fmt.fmt.pix.height;
    pixel_format_ = fmt.fmt.pix.pixelformat;
    bytes_per_line_ = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    size_image_ = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;

    const size_t bytes_per_pixel = format == V4L2_PIX_FMT_NV12 ? 1 : 2;
    const size_t luma_size = bytes_per_line_ * static_cast<size_t>(height_);
    const size_t frame_size = format == V4L2_PIX_FMT_NV12 ? luma_size * 3 / 2 : luma_size;
    if (pixel_format_ != format || bytes_per_line_ < static_cast<size_t>(width_) * bytes_per_pixel ||
        size_image_ < frame_size) {
        ALOGE("camera: %s negotiated unsupported format 0x%08x bpl=%zu size=%zu",
              node.c_str(), pixel_format_, bytes_per_line_, size_image_);
        Close();
        return false;
    }

        v4l2_requestbuffers req = {};
    req.count = kRequestBuffers;
    req.type = BufferType();
    req.memory = V4L2_MEMORY_MMAP;
    /*
     * Buffers mapped through the CPU cache.  The DMA of the SoC is not
     * coherent, so the default mapping is not cacheable, and reading a frame
     * through it costs several times a heap buffer (vb2 syncs the caches
     * with the hint instead).  A driver without the hint refuses the flag.
     */
    req.flags = V4L2_MEMORY_FLAG_NON_COHERENT;
    if (Xioctl(fd_, VIDIOC_REQBUFS, &req) < 0) {
        req.flags = 0;
        if (Xioctl(fd_, VIDIOC_REQBUFS, &req) < 0) {
            ALOGE("camera: VIDIOC_REQBUFS on %s failed: %s", node.c_str(), strerror(errno));
            Close();
            return false;
        }
    }
    if (req.count < 2) {
        ALOGE("camera: VIDIOC_REQBUFS on %s gave %u buffers", node.c_str(), req.count);
        Close();
        return false;
    }
    cached_buffers_ = (req.flags & V4L2_MEMORY_FLAG_NON_COHERENT) != 0;


    buffers_.assign(req.count, nullptr);
    buffer_lengths_.assign(req.count, 0);

    for (uint32_t i = 0; i < req.count; ++i) {
        v4l2_buffer buf = {};
        v4l2_plane plane = {};
        buf.type = BufferType();
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (mplane_) {
            buf.m.planes = &plane;
            buf.length = 1;
        }
        if (Xioctl(fd_, VIDIOC_QUERYBUF, &buf) < 0) {
            ALOGE("camera: VIDIOC_QUERYBUF %u on %s failed: %s", i, node.c_str(),
                  strerror(errno));
            Close();
            return false;
        }
        const size_t length = mplane_ ? plane.length : buf.length;
        const off_t offset = mplane_ ? static_cast<off_t>(plane.m.mem_offset)
                                     : buf.m.offset;

        void* mapped = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, offset);
        if (mapped == MAP_FAILED) {
            ALOGE("camera: mmap %u on %s failed: %s", i, node.c_str(), strerror(errno));
            Close();
            return false;
        }
        buffers_[i] = mapped;
        buffer_lengths_[i] = length;

        if (Xioctl(fd_, VIDIOC_QBUF, &buf) < 0) {
            ALOGE("camera: VIDIOC_QBUF %u on %s failed: %s", i, node.c_str(), strerror(errno));
            Close();
            return false;
        }
    }

        ALOGI("camera: %s opened: %dx%d bpl=%zu buffers=%u mapped %s", node.c_str(), width_, height_,
          bytes_per_line_, req.count, cached_buffers_ ? "cacheable" : "uncached");
    return true;
}

void CameraV4l2::Close() {
    if (fd_ >= 0) {
        Stop();
        for (size_t i = 0; i < buffers_.size(); ++i) {
            if (buffers_[i] != nullptr) {
                munmap(buffers_[i], buffer_lengths_[i]);
            }
        }
        close(fd_);
        fd_ = -1;
    }
    buffers_.clear();
    buffer_lengths_.clear();
    width_ = 0;
    height_ = 0;
    pixel_format_ = 0;
    bytes_per_line_ = 0;
    size_image_ = 0;
}

bool CameraV4l2::Start() {
    if (fd_ < 0) {
        return false;
    }
    if (streaming_) {
        return true;
    }
    int type = BufferType();
    if (Xioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
        ALOGE("camera: VIDIOC_STREAMON failed: %s", strerror(errno));
        return false;
    }
    streaming_ = true;
    return true;
}

void CameraV4l2::Stop() {
    if (fd_ >= 0 && streaming_) {
        int type = BufferType();
        if (Xioctl(fd_, VIDIOC_STREAMOFF, &type) < 0) {
            ALOGE("camera: VIDIOC_STREAMOFF failed: %s", strerror(errno));
        }
        streaming_ = false;
    }
}

bool CameraV4l2::Dequeue(Frame* frame, int timeout_ms) {
    if (fd_ < 0 || !streaming_ || frame == nullptr) {
        return false;
    }

    struct pollfd pfd = {};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    int ret = poll(&pfd, 1, timeout_ms);
    if (ret <= 0) {
        if (ret == 0) {
            if (timeout_ms > 0) {
                ALOGW("camera: timeout waiting for a raw frame");
            }
        } else if (errno != EINTR) {
            ALOGE("camera: poll failed: %s", strerror(errno));
        }
        return false;
    }

    v4l2_buffer buf = {};
    v4l2_plane plane = {};
    buf.type = BufferType();
    buf.memory = V4L2_MEMORY_MMAP;
    if (mplane_) {
        buf.m.planes = &plane;
        buf.length = 1;
    }
    if (Xioctl(fd_, VIDIOC_DQBUF, &buf) < 0) {
        if (errno != EAGAIN) {
            ALOGE("camera: VIDIOC_DQBUF failed: %s", strerror(errno));
        }
        return false;
    }
    if (buf.index >= buffers_.size() || buffers_[buf.index] == nullptr) {
        ALOGE("camera: dequeued invalid buffer index %u", buf.index);
        return false;
    }

    size_t len = buffer_lengths_[buf.index];
    frame->data = buffers_[buf.index];
    frame->index = buf.index;
    const uint32_t used = mplane_ ? plane.bytesused : buf.bytesused;
    frame->bytes_used = used ? static_cast<uint32_t>(std::min<size_t>(used, len))
                             : static_cast<uint32_t>(size_image_);
    frame->timestamp_ns = static_cast<int64_t>(buf.timestamp.tv_sec) * 1000000000LL +
                          static_cast<int64_t>(buf.timestamp.tv_usec) * 1000LL;
    return true;
}

__u32 CameraV4l2::BufferType() const {
    return mplane_ ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_CAPTURE;
}

bool CameraV4l2::InputSize(int* width, int* height) {
    if (fd_ < 0 || width == nullptr || height == nullptr) {
        return false;
    }
    v4l2_selection sel = {};
    sel.type = BufferType();
    sel.target = V4L2_SEL_TGT_CROP;
    std::lock_guard<std::mutex> lock(ioctl_lock_);
    if (Xioctl(fd_, VIDIOC_G_SELECTION, &sel) < 0) {
        return false;
    }
    *width = static_cast<int>(sel.r.width);
    *height = static_cast<int>(sel.r.height);
    return true;
}

// The elements of an array control (U16, U32, INT32 or boolean), through
// VIDIOC_G_EXT_CTRLS: VIDIOC_G_CTRL takes scalars only.
bool CameraV4l2::GetControlArray(uint32_t id, int64_t* values, uint32_t count) {
    if (fd_ < 0 || values == nullptr || count == 0) {
        return false;
    }
    v4l2_query_ext_ctrl query = {};
    query.id = id;
    std::lock_guard<std::mutex> lock(ioctl_lock_);
    if (Xioctl(fd_, VIDIOC_QUERY_EXT_CTRL, &query) < 0) {
        return false;
    }
    if (query.elems < count || query.nr_of_dims != 1) {
        return false;
    }
    union {
        int32_t s32[64];
        uint16_t u16[64];
        uint32_t u32[64];
    } data = {};
    v4l2_ext_control control = {};
    control.id = id;
    if (query.type == V4L2_CTRL_TYPE_U16) {
        control.size = query.elems * sizeof(uint16_t);
        control.p_u16 = data.u16;
    } else if (query.type == V4L2_CTRL_TYPE_U32) {
        control.size = query.elems * sizeof(uint32_t);
        control.p_u32 = data.u32;
    } else if (query.type == V4L2_CTRL_TYPE_INTEGER) {
        control.size = query.elems * sizeof(int32_t);
        control.p_s32 = data.s32;
    } else {
        return false;
    }
    v4l2_ext_controls controls = {};
    controls.which = V4L2_CTRL_ID2WHICH(id);
    controls.count = 1;
    controls.controls = &control;
    if (Xioctl(fd_, VIDIOC_G_EXT_CTRLS, &controls) < 0) {
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        values[i] = query.type == V4L2_CTRL_TYPE_U16
                            ? data.u16[i]
                            : query.type == V4L2_CTRL_TYPE_U32 ? data.u32[i] : data.s32[i];
    }
    return true;
}

bool CameraV4l2::SetControlArray(uint32_t id, const int64_t* values, uint32_t count) {
    if (fd_ < 0 || values == nullptr || count == 0 || count > 64) {
        return false;
    }
    v4l2_query_ext_ctrl query = {};
    query.id = id;
    std::lock_guard<std::mutex> lock(ioctl_lock_);
    if (Xioctl(fd_, VIDIOC_QUERY_EXT_CTRL, &query) < 0 || query.elems != count ||
        query.nr_of_dims != 1) {
        return false;
    }
    union {
        int32_t s32[64];
        uint16_t u16[64];
        uint32_t u32[64];
    } data = {};
    v4l2_ext_control control = {};
    control.id = id;
    if (query.type == V4L2_CTRL_TYPE_U16) {
        control.size = count * sizeof(uint16_t);
        control.p_u16 = data.u16;
        for (uint32_t i = 0; i < count; i++) {
            data.u16[i] = static_cast<uint16_t>(std::clamp<int64_t>(values[i], 0, 0xffff));
        }
    } else if (query.type == V4L2_CTRL_TYPE_U32) {
        control.size = count * sizeof(uint32_t);
        control.p_u32 = data.u32;
        for (uint32_t i = 0; i < count; i++) {
            data.u32[i] = static_cast<uint32_t>(std::max<int64_t>(values[i], 0));
        }
    } else if (query.type == V4L2_CTRL_TYPE_INTEGER) {
        control.size = count * sizeof(int32_t);
        control.p_s32 = data.s32;
        for (uint32_t i = 0; i < count; i++) {
            data.s32[i] = static_cast<int32_t>(values[i]);
        }
    } else {
        return false;
    }
    v4l2_ext_controls controls = {};
    controls.which = V4L2_CTRL_ID2WHICH(id);
    controls.count = 1;
    controls.controls = &control;
    return Xioctl(fd_, VIDIOC_S_EXT_CTRLS, &controls) == 0;
}

bool CameraV4l2::QueryControl(uint32_t id, int64_t* value, int64_t* minimum, int64_t* maximum) {
    if (fd_ < 0 || value == nullptr) {
        return false;
    }
    v4l2_query_ext_ctrl query = {};
    query.id = id;
    std::lock_guard<std::mutex> lock(ioctl_lock_);
    if (Xioctl(fd_, VIDIOC_QUERY_EXT_CTRL, &query) < 0) {
        return false;
    }
    if (query.type == V4L2_CTRL_TYPE_INTEGER64 || query.type == V4L2_CTRL_TYPE_STRING) {
        // The value of these is read with VIDIOC_G_EXT_CTRLS.
        v4l2_ext_controls controls = {};
        v4l2_ext_control control = {};
        control.id = id;
        controls.ctrl_class = V4L2_CTRL_ID2CLASS(id);
        controls.count = 1;
        controls.controls = &control;
        if (Xioctl(fd_, VIDIOC_G_EXT_CTRLS, &controls) < 0) {
            return false;
        }
        *value = control.value64;
    } else {
        v4l2_control control = {};
        control.id = id;
        if (Xioctl(fd_, VIDIOC_G_CTRL, &control) < 0) {
            return false;
        }
        *value = control.value;
    }
    if (minimum != nullptr) {
        *minimum = query.minimum;
    }
    if (maximum != nullptr) {
        *maximum = query.maximum;
    }
    return true;
}

bool CameraV4l2::SetControl(uint32_t id, int64_t value) {
    if (fd_ < 0) {
        return false;
    }
    v4l2_control control = {};
    control.id = id;
    control.value = static_cast<int32_t>(value);
    std::lock_guard<std::mutex> lock(ioctl_lock_);
    if (Xioctl(fd_, VIDIOC_S_CTRL, &control) < 0) {
        return false;
    }
    return true;
}

bool CameraV4l2::Queue(uint32_t index) {
    if (fd_ < 0 || !streaming_ || index >= buffers_.size()) {
        return false;
    }
    v4l2_buffer buf = {};
    v4l2_plane plane = {};
    buf.type = BufferType();
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = index;
    if (mplane_) {
        // The multi-planar API wants the planes array with every buffer
        // ioctl, also to queue a capture buffer.
        buf.m.planes = &plane;
        buf.length = 1;
    }
    if (Xioctl(fd_, VIDIOC_QBUF, &buf) < 0) {
        ALOGE("camera: VIDIOC_QBUF %u failed: %s", index, strerror(errno));
        return false;
    }
    return true;
}

}  // namespace aidl::android::hardware::camera::rockchip
