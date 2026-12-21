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

#define LOG_TAG "V4L2StatelessDevice"
// #define LOG_NDEBUG 0

#include "V4L2StatelessDevice.h"

#include <linux/media.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

namespace android::hardware::rockchip::media {

namespace {

constexpr char kVideoDevice[] = "/dev/video";
constexpr char kMediaDevice[] = "/dev/media";
constexpr unsigned kMaxDeviceIndex = 32;

// The request ioctls of the kernel's uapi/linux/media.h; bionic's copy of the
// header predates them.  The first one allocates a request, the second is
// called on the request's own descriptor.
constexpr unsigned long kMediaRequestAlloc = _IOR('|', 0x05, int);
constexpr unsigned long kMediaRequestQueue = _IO('|', 0x80);

bool ioctlRetry(int fd, unsigned long request, void* argument) {
    int status;
    do {
        status = ioctl(fd, request, argument);
    } while (status < 0 && errno == EINTR);
    return status >= 0;
}

int openDevice(const char* path) {
    return TEMP_FAILURE_RETRY(open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC));
}

std::string devicePath(const char* prefix, unsigned index) {
    return std::string(prefix) + std::to_string(index);
}

bool supportsFormat(int fd, uint32_t pixelFormat) {
    for (uint32_t index = 0;; index++) {
        v4l2_fmtdesc description{};
        description.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        description.index = index;
        if (!ioctlRetry(fd, VIDIOC_ENUM_FMT, &description)) {
            return false;
        }
        if (description.pixelformat == pixelFormat) {
            return true;
        }
    }
}

// Asks for no buffer, for the capabilities of the queue.
bool supportsRequests(int fd) {
    v4l2_requestbuffers request{};
    request.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    if (!ioctlRetry(fd, VIDIOC_REQBUFS, &request)) {
        return false;
    }
    return request.capabilities & V4L2_BUF_CAP_SUPPORTS_REQUESTS;
}

// The media controller that has the device node |device| among its
// interfaces, which is the one to allocate the requests of the node from.
int openMediaController(dev_t device) {
    for (unsigned index = 0; index < kMaxDeviceIndex; index++) {
        int fd = openDevice(devicePath(kMediaDevice, index).c_str());
        if (fd < 0) {
            continue;
        }
        // The first call returns the counts, the second the interfaces.
        media_v2_topology counts{};
        ioctlRetry(fd, MEDIA_IOC_G_TOPOLOGY, &counts);
        std::vector<media_v2_interface> interfaces(counts.num_interfaces);
        media_v2_topology topology{};
        topology.num_interfaces = static_cast<uint32_t>(interfaces.size());
        topology.ptr_interfaces = reinterpret_cast<uint64_t>(interfaces.data());
        bool found = false;
        if (!interfaces.empty() && ioctlRetry(fd, MEDIA_IOC_G_TOPOLOGY, &topology)) {
            for (const media_v2_interface& interface : interfaces) {
                found = interface.devnode.major == major(device) &&
                        interface.devnode.minor == minor(device);
                if (found) {
                    break;
                }
            }
        }
        if (found) {
            return fd;
        }
        close(fd);
    }
    return -1;
}

}  // namespace

V4L2StatelessDevice::V4L2StatelessDevice(int videoFd, int mediaFd)
      : mVideoFd(videoFd), mMediaFd(mediaFd) {}

V4L2StatelessDevice::~V4L2StatelessDevice() {
    requestBuffers(Queue::Output, 0);
    requestBuffers(Queue::Capture, 0);
    close(mMediaFd);
    close(mVideoFd);
}

// static
std::unique_ptr<V4L2StatelessDevice> V4L2StatelessDevice::open(uint32_t outputPixelFormat) {
    for (unsigned index = 0; index < kMaxDeviceIndex; index++) {
        int videoFd = openDevice(devicePath(kVideoDevice, index).c_str());
        if (videoFd < 0) {
            continue;
        }
        std::unique_ptr<V4L2StatelessDevice> device;
        v4l2_capability capability{};
        struct stat status {};
        if (ioctlRetry(videoFd, VIDIOC_QUERYCAP, &capability) &&
            (capability.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE) &&
            (capability.device_caps & V4L2_CAP_STREAMING) && supportsFormat(videoFd, outputPixelFormat) &&
            supportsRequests(videoFd) && fstat(videoFd, &status) == 0) {
            int mediaFd = openMediaController(status.st_rdev);
            if (mediaFd >= 0) {
                ALOGI("Using /dev/video%d (%.*s), requests from its media controller", index,
                      (int)sizeof(capability.card), capability.card);
                device.reset(new V4L2StatelessDevice(videoFd, mediaFd));
            }
        }
        if (device) {
            return device;
        }
        close(videoFd);
    }
    return nullptr;
}

bool V4L2StatelessDevice::setOutputControl(v4l2_ext_control* control) const {
    v4l2_ext_controls controls{};
    controls.ctrl_class = V4L2_CTRL_CLASS_CODEC_STATELESS;
    controls.count = 1;
    controls.controls = control;
    return ioctlRetry(mVideoFd, VIDIOC_S_EXT_CTRLS, &controls);
}

bool V4L2StatelessDevice::getFormat(Queue queue, v4l2_format* format) const {
    format->type = bufferType(queue);
    return ioctlRetry(mVideoFd, VIDIOC_G_FMT, format);
}

bool V4L2StatelessDevice::setFormat(Queue queue, v4l2_format* format) const {
    format->type = bufferType(queue);
    return ioctlRetry(mVideoFd, VIDIOC_S_FMT, format);
}

bool V4L2StatelessDevice::requestBuffers(Queue queue, size_t count) {
    return requestBuffersImpl(queue, count, V4L2_MEMORY_MMAP);
}

bool V4L2StatelessDevice::requestDmabufBuffers(Queue queue, size_t count) {
    return requestBuffersImpl(queue, count, V4L2_MEMORY_DMABUF);
}

bool V4L2StatelessDevice::requestBuffersImpl(Queue queue, size_t count, unsigned memoryMode) {
    std::vector<Buffer>& mapped = buffers(queue);
    for (const Buffer& buffer : mapped) {
        if (buffer.data) {
            munmap(buffer.data, buffer.size);
        }
    }
    mapped.clear();

    // Freeing the buffers works in either mode; ask in the one the queue was
    // allocated with so the kernel sees the same memory model.
    if (count == 0) {
        memoryMode = memory(queue);
    }

    v4l2_requestbuffers request{};
    request.type = bufferType(queue);
    request.memory = memoryMode;
    request.count = count;
    if (!ioctlRetry(mVideoFd, VIDIOC_REQBUFS, &request)) {
        ALOGE("VIDIOC_REQBUFS(%u buffers) failed: %s", static_cast<unsigned>(count), strerror(errno));
        return false;
    }
    memory(queue) = memoryMode;
    if (memoryMode == V4L2_MEMORY_DMABUF) {
        // The caller queues the dmabufs; there is nothing to map here.
        for (uint32_t index = 0; index < request.count; index++) {
            mapped.push_back(Buffer{});
        }
        return true;
    }
    for (uint32_t index = 0; index < request.count; index++) {
        v4l2_plane plane{};
        v4l2_buffer buffer{};
        buffer.type = request.type;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = index;
        buffer.length = 1;
        buffer.m.planes = &plane;
        void* data = nullptr;
        if (ioctlRetry(mVideoFd, VIDIOC_QUERYBUF, &buffer)) {
            data = mmap(nullptr, plane.length, PROT_READ | PROT_WRITE, MAP_SHARED, mVideoFd,
                        plane.m.mem_offset);
        }
        if (data == MAP_FAILED) {
            ALOGE("Cannot map buffer %u of the %s queue", index,
                  queue == Queue::Output ? "bitstream" : "decoded frame");
            data = nullptr;
        }
        mapped.push_back(Buffer{data, plane.length});
    }
    return true;
}

size_t V4L2StatelessDevice::bufferCount(Queue queue) const {
    return buffers(queue).size();
}

void* V4L2StatelessDevice::bufferData(Queue queue, size_t index) const {
    const std::vector<Buffer>& mapped = buffers(queue);
    return index < mapped.size() ? mapped[index].data : nullptr;
}

size_t V4L2StatelessDevice::bufferSize(Queue queue, size_t index) const {
    const std::vector<Buffer>& mapped = buffers(queue);
    return index < mapped.size() ? mapped[index].size : 0;
}

bool V4L2StatelessDevice::start(Queue queue) const {
    unsigned type = bufferType(queue);
    return ioctlRetry(mVideoFd, VIDIOC_STREAMON, &type);
}

bool V4L2StatelessDevice::stop(Queue queue) const {
    unsigned type = bufferType(queue);
    return ioctlRetry(mVideoFd, VIDIOC_STREAMOFF, &type);
}

bool V4L2StatelessDevice::queueBuffer(Queue queue, size_t index, size_t bytesUsed, uint64_t timestamp,
                                      int requestFd) const {
    const std::vector<Buffer>& mapped = buffers(queue);
    if (index >= mapped.size() || !mapped[index].data) {
        return false;
    }
    v4l2_plane plane{};
    plane.bytesused = bytesUsed;
    plane.length = mapped[index].size;
    v4l2_buffer buffer{};
    buffer.type = bufferType(queue);
    buffer.memory = V4L2_MEMORY_MMAP;
    buffer.index = index;
    buffer.field = V4L2_FIELD_NONE;
    buffer.timestamp.tv_sec = timestamp / 1000000000;
    buffer.timestamp.tv_usec = (timestamp % 1000000000) / 1000;
    buffer.length = 1;
    buffer.m.planes = &plane;
    if (requestFd >= 0) {
        buffer.flags = V4L2_BUF_FLAG_REQUEST_FD;
        buffer.request_fd = requestFd;
    }
    return ioctlRetry(mVideoFd, VIDIOC_QBUF, &buffer);
}

bool V4L2StatelessDevice::queueDmabuf(Queue queue, size_t index, int fd, size_t bytesUsed,
                                     uint64_t timestamp, int requestFd) const {
    const std::vector<Buffer>& dmabufs = buffers(queue);
    if (fd < 0 || index >= dmabufs.size()) {
        return false;
    }
    v4l2_plane plane{};
    plane.bytesused = bytesUsed;
    // A length of zero lets the kernel take the size of the dmabuf.
    plane.m.fd = fd;
    v4l2_buffer buffer{};
    buffer.type = bufferType(queue);
    buffer.memory = V4L2_MEMORY_DMABUF;
    buffer.index = index;
    buffer.field = V4L2_FIELD_NONE;
    buffer.timestamp.tv_sec = timestamp / 1000000000;
    buffer.timestamp.tv_usec = (timestamp % 1000000000) / 1000;
    buffer.length = 1;
    buffer.m.planes = &plane;
    if (requestFd >= 0) {
        buffer.flags = V4L2_BUF_FLAG_REQUEST_FD;
        buffer.request_fd = requestFd;
    }
    return ioctlRetry(mVideoFd, VIDIOC_QBUF, &buffer);
}

bool V4L2StatelessDevice::wait(Queue queue, int timeoutMs) const {
    pollfd descriptor{mVideoFd, queue == Queue::Capture ? static_cast<int16_t>(POLLIN | POLLRDNORM)
                                                        : static_cast<int16_t>(POLLOUT | POLLWRNORM),
                      0};
    int status;
    do {
        status = poll(&descriptor, 1, timeoutMs);
    } while (status < 0 && errno == EINTR);
    return status > 0;
}

int V4L2StatelessDevice::dequeueBuffer(Queue queue, uint32_t* flags) const {
    v4l2_plane plane{};
    v4l2_buffer buffer{};
    buffer.type = bufferType(queue);
    buffer.memory = memory(queue);
    buffer.length = 1;
    buffer.m.planes = &plane;
    if (!ioctlRetry(mVideoFd, VIDIOC_DQBUF, &buffer)) {
        return -1;
    }
    if (flags) {
        *flags = buffer.flags;
    }
    return buffer.index;
}

int V4L2StatelessDevice::allocateRequest() const {
    int requestFd = -1;
    if (!ioctlRetry(mMediaFd, kMediaRequestAlloc, &requestFd)) {
        ALOGE("Cannot allocate a media request: %s", strerror(errno));
        return -1;
    }
    return requestFd;
}

// The control VIDIOC_S_EXT_CTRLS stopped at, counting from zero.
size_t V4L2StatelessDevice::lastControlsError() const {
    return mControlsError;
}

bool V4L2StatelessDevice::setRequestControls(int requestFd, std::vector<v4l2_ext_control>* controls) const {
    v4l2_ext_controls parameters{};
    parameters.which = V4L2_CTRL_WHICH_REQUEST_VAL;
    parameters.request_fd = requestFd;
    parameters.count = controls->size();
    parameters.controls = controls->data();
    const bool ok = ioctlRetry(mVideoFd, VIDIOC_S_EXT_CTRLS, &parameters);
    if (!ok) {
        mControlsError = parameters.error_idx;
        const v4l2_ext_control& control = (*controls)[parameters.error_idx];
        ALOGE("VIDIOC_S_EXT_CTRLS of control 0x%x (%u bytes) failed: %s", control.id,
              control.size, strerror(errno));
    }
    return ok;
}

bool V4L2StatelessDevice::queueRequest(int requestFd) const {
    // MEDIA_REQUEST_IOC_QUEUE is an ioctl on the request's own descriptor,
    // not on the media device it was allocated from.
    // If it fails, queueRequest() returns false and the caller drops the
    // picture.
    const bool ok = ioctlRetry(requestFd, kMediaRequestQueue, nullptr);
    if (!ok) {
        ALOGE("Cannot queue the request: %s", strerror(errno));
    }
    return ok;
}

bool V4L2StatelessDevice::waitRequest(int requestFd, int timeoutMs) const {
    pollfd descriptor{requestFd, POLLPRI, 0};
    int status;
    do {
        status = poll(&descriptor, 1, timeoutMs);
    } while (status < 0 && errno == EINTR);
    // The poll reports an error for a request that is neither queued nor
    // complete.
    return status > 0 && descriptor.revents == POLLPRI;
}

// static
unsigned V4L2StatelessDevice::bufferType(Queue queue) {
    return queue == Queue::Output ? V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
                                  : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
}

std::vector<V4L2StatelessDevice::Buffer>& V4L2StatelessDevice::buffers(Queue queue) {
    return queue == Queue::Output ? mOutputBuffers : mCaptureBuffers;
}

const std::vector<V4L2StatelessDevice::Buffer>& V4L2StatelessDevice::buffers(Queue queue) const {
    return queue == Queue::Output ? mOutputBuffers : mCaptureBuffers;
}

unsigned& V4L2StatelessDevice::memory(Queue queue) {
    return queue == Queue::Output ? mOutputMemory : mCaptureMemory;
}

unsigned V4L2StatelessDevice::memory(Queue queue) const {
    return queue == Queue::Output ? mOutputMemory : mCaptureMemory;
}

}  // namespace android::hardware::rockchip::media
