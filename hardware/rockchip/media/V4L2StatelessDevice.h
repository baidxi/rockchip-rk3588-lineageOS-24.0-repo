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

#include <linux/v4l2-controls.h>
#include <linux/videodev2.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace android::hardware::rockchip::media {

// A stateless V4L2 memory-to-memory video device used through the media
// controller request API.  The OUTPUT queue carries the bitstream and the
// CAPTURE queue the decoded frames.  A queue is either a set of MMAP buffers
// or, for the CAPTURE queue, of DMABUF buffers the caller provides (the
// memory of a frame block, which the decoded pixels fill; the driver keeps
// the COLMV workspace of the decoder in a buffer of its own).  One decode is
// one media request, holding the controls and one bitstream buffer; the frame
// is decoded into a CAPTURE buffer queued on its own, and the request is
// complete once both buffers are done.
class V4L2StatelessDevice {
  public:
    enum class Queue { Output, Capture };

    // The first video device that decodes |outputPixelFormat| on request and
   // belongs to a media controller, or nullptr.
    static std::unique_ptr<V4L2StatelessDevice> open(uint32_t outputPixelFormat);
    ~V4L2StatelessDevice();

    // Sets a control on the queue right away, outside of any request.  The
    // driver takes the format of the decoded frames from the first SPS set
    // this way, and refuses to change it once CAPTURE buffers are allocated.
    bool setOutputControl(v4l2_ext_control* control) const;

    bool getFormat(Queue queue, v4l2_format* format) const;
    // Sets the format; the driver adjusts it, |format| gets its values.
    bool setFormat(Queue queue, v4l2_format* format) const;

    // Allocates |count| MMAP buffers, or frees them all when |count| is 0.
    // The driver may hand out fewer than asked for, or none.
    bool requestBuffers(Queue queue, size_t count);
    // Allocates |count| DMABUF buffers: the caller queues each one with
    // queueDmabuf() and its file descriptor.  Frees them all when |count| is 0.
    bool requestDmabufBuffers(Queue queue, size_t count);
    size_t bufferCount(Queue queue) const;
    void* bufferData(Queue queue, size_t index) const;
    size_t bufferSize(Queue queue, size_t index) const;

    bool start(Queue queue) const;
    // Returns every buffer left in the queue as done with an error.
    bool stop(Queue queue) const;

    // Queues the MMAP buffer |index| with |bytesUsed| bytes and |timestamp|
    // nanoseconds, as part of the request |requestFd| or of none when it is
    // negative.
    bool queueBuffer(Queue queue, size_t index, size_t bytesUsed, uint64_t timestamp,
                     int requestFd) const;
    // Queues the DMABUF |fd| as the memory of the buffer |index|, with the
    // same timestamp and request rules as queueBuffer().
    bool queueDmabuf(Queue queue, size_t index, int fd, size_t bytesUsed, uint64_t timestamp,
                     int requestFd) const;
    // Waits up to |timeoutMs| for a buffer of the queue to be done.
    bool wait(Queue queue, int timeoutMs) const;
    // Dequeues a buffer, or returns -1 when none is done; the buffer's flags
    // go to |flags|.
    int dequeueBuffer(Queue queue, uint32_t* flags) const;

    // A media request for one decode, to be released with close(): a file
    // descriptor or -1.
    int allocateRequest() const;
    // Sets |ctrls| on the request; the array must stay valid until the
    // request is queued.
    bool setRequestControls(int requestFd, std::vector<v4l2_ext_control>* ctrls) const;
    // The control the last setRequestControls() failed on, counting from zero.
    size_t lastControlsError() const;
    bool queueRequest(int requestFd) const;
    // Waits for the request to complete; false on error or when the device
    // did not finish it within |timeoutMs|.
    bool waitRequest(int requestFd, int timeoutMs) const;

  private:
    V4L2StatelessDevice(int videoFd, int mediaFd);

    struct Buffer {
        void* data = nullptr;
        size_t size = 0;
    };

    static unsigned bufferType(Queue queue);
    std::vector<Buffer>& buffers(Queue queue);
    const std::vector<Buffer>& buffers(Queue queue) const;
    unsigned& memory(Queue queue);
    unsigned memory(Queue queue) const;
    bool requestBuffersImpl(Queue queue, size_t count, unsigned memory);

    int mVideoFd;
    mutable size_t mControlsError = 0;
    int mMediaFd;
    std::vector<Buffer> mOutputBuffers;
    std::vector<Buffer> mCaptureBuffers;
    unsigned mOutputMemory = V4L2_MEMORY_MMAP;
    unsigned mCaptureMemory = V4L2_MEMORY_MMAP;
};

}  // namespace android::hardware::rockchip::media
