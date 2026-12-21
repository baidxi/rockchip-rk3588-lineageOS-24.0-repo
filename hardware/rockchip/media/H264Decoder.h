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

#include "H264AccessUnit.h"
#include "H264Dpb.h"
#include "V4L2StatelessDevice.h"

namespace android::hardware::rockchip::media {

// The H.264 decoder on rkvdec, the stateless decoder of the SoC, driven
// through the V4L2 request API.
//
// A picture is decoded into a CAPTURE buffer of the driver, where it stays as
// long as it is a reference: these buffers are the slots of the decoded
// picture buffer.  A slot holds a block of the frame pool (the memory of one
// of the client's output buffers): the driver decodes directly into it, as a
// DMABUF CAPTURE buffer, so a frame is output by sharing the block it was
// decoded into rather than by copying it.
//
// The pool hands out a block when it is asked for, on its fetch thread; the
// callback arrives on the task runner, so nothing may wait there for a block:
// a picture that finds no CAPTURE slot or no block free, and the access units
// queued behind it, wait until one is released.  The pool may hand out again
// a block the client has already released while the decoder still keeps it
// as a reference picture; such a block replaces the one of its slot.
class H264Decoder : public android::VideoDecoder {
  public:
    H264Decoder(uint32_t debugStreamId, size_t inputBufferSize, size_t numOutputBuffers,
                android::VideoDecoder::GetPoolCB getPoolCB, android::VideoDecoder::OutputCB outputCB,
                android::VideoDecoder::ErrorCB errorCB,
                scoped_refptr<::base::SequencedTaskRunner> taskRunner);
    ~H264Decoder() override;

    void decode(std::unique_ptr<android::ConstBitstreamBuffer> buffer,
                android::VideoDecoder::DecodeCB decodeCb) override;
    void drain(android::VideoDecoder::DecodeCB drainCb) override;
    void flush() override;

  private:
    // What became of a picture offered to the device.
    enum class Picture { kDecoded, kDropped, kNoBuffer };

    // The visible rectangle of the pictures of a parameter set, and so the
    // size of the frames output for it.
    struct Geometry {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t left = 0;
        uint32_t top = 0;
        bool operator==(const Geometry&) const = default;
    };

    // A work's buffer, with the access units not read yet.
    struct Input {
        std::unique_ptr<android::ConstBitstreamBuffer> buffer;
        android::VideoDecoder::DecodeCB decodeCb;
        size_t offset = 0;
        // A work gets one frame at most, from the first picture of its buffer
        // that decodes; the other pictures are decoded as references only.
        bool hasOutput = false;
    };

    // A decoded picture waiting for a frame buffer to be output into.
    struct Frame {
        int32_t bitstreamId;
        int32_t slot;
        int32_t picOrderCnt;
        // A picture with a greater count has been decoded since, or the
        // stream drains: no picture displayed before this one is still to
        // come.
        bool mayOutput = false;
    };

    // A block of the frame pool: the memory a picture is decoded into.
    struct Block {
        std::shared_ptr<C2GraphicBlock> block;
        uint32_t id = 0;
        // The CAPTURE buffer the block is queued in.
        int32_t captureBuffer = -1;
    };

    // A CAPTURE buffer of the driver and the block it holds the dmabuf of.
    // The driver keeps a dmabuf mapped in the buffer it was queued in until
    // another one is queued there; a block keeps its buffer to keep its
    // mapping from frame to frame.
    struct CaptureBuffer {
        uint32_t blockId = 0;
        bool used = false;
    };

    bool setup(const H264Sps& sps, const Geometry& geometry);
    bool configureDevice(const v4l2_ctrl_h264_sps& sps, uint32_t maxReferences);
    Picture decodePicture(const H264AccessUnit& unit, int32_t bitstreamId);

    // Reads the access units of the buffers waiting, as far as the CAPTURE
    // buffers and the frame blocks allow, then outputs the frames that are due.
    void pump();
    void finishInput();
    // Asks the pool for a block for the picture waiting for one.
    void requestBlock();
    // The block asked for, or none on error.
    void onBlock(uint32_t generation,
                 std::optional<android::VideoFramePool::FrameWithBlockId> frameWithBlockId);
    // Outputs the frames that may be output now, in display order; true if
    // one was output.
    bool outputFrames();
    // The CAPTURE buffer for the block |blockId|, or -1 when none can take it.
    int32_t captureBufferForBlock(uint32_t blockId);
    void finishDrain();
    // The decoder cannot go on: the inputs left are reported and the
    // component is told.
    void fail(const char* reason);

    // The CAPTURE buffers.  A free one is dequeued and in no use; one holds
    // a frame until the frame is output, and is a reference until the
    // picture buffer releases it.  A slot holds a block while a picture lives
    // in it (an inferred reference has none).
    int32_t takeSlot();
    void releaseSlot(int32_t slot);
    void frameOutput(int32_t slot);
    void referenceReleased(int32_t slot);
    // Takes whether the picture buffer still holds the slot as a reference.
    void updateSlot(int32_t slot);
    // Forgets every reference, as the decoder does until the next IDR.
    void dropReferences();
    // Stops the queues and starts them again: every buffer queued comes back.
    bool restartQueues();
    bool startQueues();
    static bool acquireSlot(void* context, int32_t* slot, uint64_t* timestamp);
    // The device identifies its buffers by timestamp, in nanoseconds with the
    // microsecond precision of the timeval in struct v4l2_buffer: the kernel
    // finds the buffer of a reference picture by the timestamp of its frame.
    uint64_t nextTimestamp() {
        return mNextTimestamp++ * 1000;
    }

    const uint32_t mDebugStreamId;
    // The size of the driver's bitstream buffers.
    const size_t mInputBufferSize;
    const size_t mNumOutputBuffers;
    android::VideoDecoder::GetPoolCB mGetPoolCB;
    android::VideoDecoder::OutputCB mOutputCB;
    android::VideoDecoder::ErrorCB mErrorCB;
    scoped_refptr<::base::SequencedTaskRunner> mTaskRunner;

    std::unique_ptr<V4L2StatelessDevice> mDevice;
    bool mStreaming = false;
    // The size the device was set up for, and the layout of its CAPTURE
    // buffers.
    uint32_t mCodedWidth = 0;
    uint32_t mCodedHeight = 0;
    uint32_t mCaptureStride = 0;
    uint32_t mCaptureHeight = 0;
    std::vector<int32_t> mFreeSlots;
    std::vector<bool> mSlotFree;
    std::vector<bool> mSlotHoldsFrame;
    std::vector<bool> mSlotReferenced;
    // The slots taken by acquireSlot() while a picture is prepared.
    std::vector<int32_t> mInferredSlots;

    H264Dpb mDpb;
    H264ParameterSets mParameterSets;
    // No picture is decoded before the next IDR, after a flush as at the
    // start: the references of the others are gone.
    bool mWaitForIdr = true;
    uint64_t mNextTimestamp = 1;

    Geometry mGeometry;
    // The size of the blocks of the frame pool, which is the size of the
    // driver's CAPTURE buffers.
    uint32_t mPoolWidth = 0;
    uint32_t mPoolHeight = 0;
    std::unique_ptr<android::VideoFramePool> mFramePool;
    // Blocks of the pool not given to a slot yet.
    std::deque<Block> mBlocks;
    // The CAPTURE buffers and the block each is pinned to.
    std::vector<CaptureBuffer> mCaptureBuffers;
    // What each CAPTURE slot holds while a picture lives in it.
    std::vector<std::shared_ptr<C2GraphicBlock>> mSlotBlocks;
    std::vector<uint32_t> mSlotBlockIds;
    std::vector<int32_t> mSlotCaptureBuffers;
    bool mFetchingBlock = false;
    // Counts the flushes and the pools: a block asked for before one is not
    // used.
    uint32_t mGeneration = 0;

    std::deque<Input> mInputs;
    std::deque<Frame> mFrames;
    android::VideoDecoder::DecodeCB mDrainCb;
    bool mDraining = false;
    bool mFailed = false;

    ::base::WeakPtrFactory<H264Decoder> mWeakThisFactory{this};
    ::base::WeakPtr<H264Decoder> mWeakThis;
};

}  // namespace android::hardware::rockchip::media
