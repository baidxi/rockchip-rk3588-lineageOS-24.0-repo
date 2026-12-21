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

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

#include <C2Buffer.h>
#include <base/callback.h>
#include <base/memory/weak_ptr.h>
#include <base/sequenced_task_runner.h>
#include <ui/Size.h>

#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/VideoDecoder.h>
#include <v4l2_codec2/components/VideoFramePool.h>

#include "Av1Parser.h"
#include "V4L2StatelessDevice.h"

namespace android::hardware::rockchip::media {

// The AV1 decoder on the Verisilicon VPU981 (av1d@fdc70000), a stateless V4L2
// decoder driven through the media request API.  Its structure is that of the
// H.265 decoder (HevcDecoder); the bitstream is parsed by Av1Parser (the OBU
// parser of libgav1) into the V4L2 AV1 controls.
//
// A picture is decoded into a CAPTURE buffer, where it stays as long as one of
// the eight reference slots of the AV1 decoder points at it (the driver finds
// the reference frames by the timestamps the user space gives it).  A shown
// frame is copied into a buffer of the block pool in display order.
class Av1Decoder : public android::VideoDecoder {
  public:
    Av1Decoder(uint32_t debugStreamId, size_t inputBufferSize, size_t numOutputBuffers,
               android::VideoDecoder::GetPoolCB getPoolCB, android::VideoDecoder::OutputCB outputCB,
               android::VideoDecoder::ErrorCB errorCB,
               scoped_refptr<::base::SequencedTaskRunner> taskRunner);
    ~Av1Decoder() override;

    void decode(std::unique_ptr<android::ConstBitstreamBuffer> buffer,
                android::VideoDecoder::DecodeCB decodeCb) override;
    void drain(android::VideoDecoder::DecodeCB drainCb) override;
    void flush() override;

  private:
    // What became of a parsed frame offered to the device.
    enum class Picture {
        kDecoded,
        kDropped,
        // The device must be reconfigured or a CAPTURE buffer is not free
        // yet: the parsed frame is kept and offered again when the pending
        // frames have been copied out.
        kNeedsFrame,
    };

    struct Geometry {
        uint32_t width = 0;
        uint32_t height = 0;
        bool operator==(const Geometry&) const = default;
    };

    // A work's buffer, with the access units not parsed yet.
    struct Input {
        std::unique_ptr<android::ConstBitstreamBuffer> buffer;
        android::VideoDecoder::DecodeCB decodeCb;
        // The bytes of the input, kept so the parser can read them across
        // calls; the C2 view is released right after the copy.
        std::vector<uint8_t> data;
        bool begun = false;
        // A work gets one frame at most: the first displayed frame of its
        // buffer.
        bool hasOutput = false;
    };

    // A decoded (or shown) picture waiting for a frame buffer to be output
    // into.  AV1 outputs in the order the frames are shown, so the queue is
    // in display order.
    struct Frame {
        uint32_t id = 0;
        int32_t bitstreamId = -1;
        int32_t slot = -1;
    };

    // One of the eight reference slots of the AV1 decoder.
    struct RefSlot {
        int32_t slot = -1;
        uint64_t timestamp = 0;
    };

    bool configureDevice(const Av1Sequence& sequence, const Av1Frame& frame);
    Picture decodeFrame(const Av1Frame& frame, int32_t bitstreamId);

    void pump();
    void finishInput();
    void requestFrame();
    void onFrame(uint32_t frameId, uint32_t generation,
                 std::optional<android::VideoFramePool::FrameWithBlockId> frameWithBlockId);
    bool copyFrame(android::VideoFrame& frame, int32_t slot) const;
    void finishDrain();
    void fail(const char* reason);

    // The CAPTURE buffers.
    int32_t takeSlot();
    void releaseUnusedSlots();
    void dropReferences();
    // Invalidates the reference slots libgav1 no longer has.
    void syncReferenceSlots();
    void applyRefresh(const Av1Frame& frame, int32_t slot, uint64_t timestamp);
    // Stops the queues and starts them again: every buffer queued comes back.
    bool restartQueues();
    bool startQueues();
    // The device identifies its buffers by timestamp, in nanoseconds with the
    // microsecond precision of the timeval in struct v4l2_buffer: the kernel
    // finds the buffer of a reference picture by the timestamp of its frame.
    uint64_t nextTimestamp() { return mNextTimestamp++ * 1000; }

    const uint32_t mDebugStreamId;
    // The size of the driver's bitstream buffers.
    const size_t mInputBufferSize;
    const size_t mNumOutputBuffers;
    android::VideoDecoder::GetPoolCB mGetPoolCB;
    android::VideoDecoder::OutputCB mOutputCB;
    android::VideoDecoder::ErrorCB mErrorCB;
    scoped_refptr<::base::SequencedTaskRunner> mTaskRunner;

    Av1Parser mParser;
    std::unique_ptr<V4L2StatelessDevice> mDevice;
    bool mStreaming = false;
    // The coded size the device was set up for, and the layout of its CAPTURE
    // buffers.
    uint32_t mConfiguredWidth = 0;
    uint32_t mConfiguredHeight = 0;
    uint32_t mCaptureStride = 0;
    uint32_t mCaptureHeight = 0;
    std::vector<int32_t> mFreeSlots;
    std::vector<bool> mSlotFree;
    std::array<RefSlot, 8> mRefSlots{};

    // A parsed frame that waited for the device or a buffer.
    std::optional<Av1Frame> mPendingFrame;
    int32_t mPendingBitstreamId = -1;

    Geometry mGeometry;
    std::unique_ptr<android::VideoFramePool> mFramePool;
    bool mFetchingFrame = false;
    // Counts the flushes: a frame buffer asked for before one is not used.
    uint32_t mGeneration = 0;
    uint32_t mNextFrameId = 1;
    std::deque<Frame> mFrames;

    std::deque<Input> mInputs;
    android::VideoDecoder::DecodeCB mDrainCb;
    bool mDraining = false;
    bool mFailed = false;
    uint64_t mNextTimestamp = 1;

    ::base::WeakPtrFactory<Av1Decoder> mWeakThisFactory{this};
    ::base::WeakPtr<Av1Decoder> mWeakThis;
};

}  // namespace android::hardware::rockchip::media
