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

#define LOG_TAG "HevcDecoder"
// #define LOG_NDEBUG 0

#include "HevcDecoder.h"

#include <log/log.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <numeric>

#include <base/bind.h>
#include <base/callback_helpers.h>

namespace android::hardware::rockchip::media {

namespace {

using Queue = V4L2StatelessDevice::Queue;
using DecodeStatus = android::VideoDecoder::DecodeStatus;

// Each of the driver's bitstream buffers holds one access unit.
constexpr size_t kMinInputBufferSize = 512 * 1024;
constexpr size_t kMaxInputBufferSize = 8 * 1024 * 1024;
constexpr size_t kBitstreamBuffers = 2;
// The CAPTURE buffers hold the references, the frames not output yet and
// the picture being decoded.
constexpr size_t kMinCaptureBuffers = 8;
constexpr size_t kMaxCaptureBuffers = 24;
constexpr int kDecodeTimeoutMs = 1000;

// Dequeues a buffer once it is done; the request has completed already, so
// this is only for the queue to catch up.
int dequeueDone(const V4L2StatelessDevice& device, Queue queue, uint32_t* flags) {
    int index = device.dequeueBuffer(queue, flags);
    if (index < 0 && device.wait(queue, 100)) {
        index = device.dequeueBuffer(queue, flags);
    }
    return index;
}

}  // namespace

HevcDecoder::HevcDecoder(uint32_t debugStreamId, size_t inputBufferSize, size_t numOutputBuffers,
                         android::VideoDecoder::GetPoolCB getPoolCB,
                         android::VideoDecoder::OutputCB outputCB,
                         android::VideoDecoder::ErrorCB errorCB,
                         scoped_refptr<::base::SequencedTaskRunner> taskRunner)
      : mDebugStreamId(debugStreamId),
        mInputBufferSize(std::clamp(inputBufferSize, kMinInputBufferSize, kMaxInputBufferSize)),
        mNumOutputBuffers(numOutputBuffers),
        mGetPoolCB(std::move(getPoolCB)),
        mOutputCB(std::move(outputCB)),
        mErrorCB(std::move(errorCB)),
        mTaskRunner(std::move(taskRunner)),
        mWeakThis(mWeakThisFactory.GetWeakPtr()) {}

HevcDecoder::~HevcDecoder() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
    }
    mDevice.reset();
    mFramePool.reset();
}

void HevcDecoder::decode(std::unique_ptr<android::ConstBitstreamBuffer> buffer,
                         android::VideoDecoder::DecodeCB decodeCb) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    mInputs.push_back(Input{std::move(buffer), std::move(decodeCb), 0, false});
    pump();
}

void HevcDecoder::drain(android::VideoDecoder::DecodeCB drainCb) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (mDrainCb) {
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(std::move(mDrainCb), DecodeStatus::kAborted));
    }
    mDrainCb = std::move(drainCb);
    mDraining = true;
    // Whatever is decoded by now follows everything that comes after it.
    for (Frame& frame : mFrames) {
        frame.mayOutput = true;
    }
    pump();
}

void HevcDecoder::flush() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    mGeneration++;
    mDrainCb.Reset();
    mDraining = false;
    // The component abandons the works of the inputs right after this: their
    // callbacks are dropped along with them.
    mInputs.clear();
    mFrames.clear();
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
        mStreaming = false;
    }
    // Every buffer is back.
    std::iota(mFreeSlots.begin(), mFreeSlots.end(), 0);
    std::fill(mSlotFree.begin(), mSlotFree.end(), true);
    std::fill(mSlotHoldsFrame.begin(), mSlotHoldsFrame.end(), false);
    dropReferences();
    // The blocks go back to the pool.  A block asked for before the flush
    // comes back on the task runner and is dropped there.  The CAPTURE
    // buffers keep the blocks they were queued with: the queues are not
    // reallocated, and the mappings stay.
    mBlocks.clear();
    for (size_t slot = 0; slot < mSlotBlocks.size(); slot++) {
        mSlotBlocks[slot].reset();
        mSlotBlockIds[slot] = 0;
        mSlotCaptureBuffers[slot] = -1;
    }
}

void HevcDecoder::pump() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    bool progress = true;
    while (progress) {
        progress = false;
        while (!mInputs.empty()) {
            if (mFailed) {
                finishInput();
                progress = true;
                continue;
            }
            Input& input = mInputs.front();
            C2ReadView view = input.buffer->dmabuf.map().get();
            if (view.error() != C2_OK) {
                fail("cannot read an input buffer");
                continue;
            }
            const uint8_t* const data = view.data() + input.buffer->offset;
            const size_t size = input.buffer->size;
            HevcAccessUnitReader reader(data + input.offset, size - input.offset, &mParameterSets);
            HevcAccessUnit unit;
            bool waiting = false;
            while (reader.next(&unit) && !mFailed) {
                input.offset = static_cast<size_t>(unit.data + unit.size - data);
                if (!unit.hasPicture) {
                    progress = true;
                    continue;
                }
                const int32_t bitstreamId = input.hasOutput ? -1 : input.buffer->id;
                const Picture picture = decodePicture(unit, bitstreamId);
                if (picture == Picture::kDecoded) {
                    input.hasOutput = input.hasOutput || bitstreamId >= 0;
                    progress = true;
                } else if (picture == Picture::kNoBuffer) {
                    // The unit is read again once a CAPTURE buffer or a block
                    // is free.
                    input.offset = static_cast<size_t>(unit.data - data);
                    waiting = true;
                    break;
                } else {
                    progress = true;
                }
            }
            if (waiting) {
                break;
            }
            finishInput();
            progress = true;
        }
        // Outputting frames can free the CAPTURE slot or the block that a
        // picture waits for.
        if (!mFailed && outputFrames()) {
            progress = true;
        }
    }
}

void HevcDecoder::finishInput() {
    Input input = std::move(mInputs.front());
    mInputs.pop_front();
    DecodeStatus status = DecodeStatus::kOk;
    if (mFailed) {
        status = DecodeStatus::kError;
    } else if (!input.hasOutput) {
        status = DecodeStatus::kAborted;
    }
    // Posted, as the V4L2 decoder does: the component reports the work from
    // the callback, which must not happen within the call that queued it.
    mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(std::move(input.decodeCb), status));
}

bool HevcDecoder::setup(const HevcSps& sps, const Geometry& geometry) {
    const bool fits =
            mDevice && sps.codedWidth() <= mCodedWidth && sps.codedHeight() <= mCodedHeight;
    if (!fits) {
        if (!configureDevice(sps)) {
            fail("cannot set the decoder up");
            return false;
        }
    } else if (!mStreaming && !startQueues()) {
        fail("cannot start the decoder queues");
        return false;
    }
    if (!mFramePool || mPoolWidth != mCaptureStride || mPoolHeight != mCaptureHeight) {
        // The blocks are decoded into as they are the CAPTURE buffers of the
        // driver: of its size.  The visible rectangle is a part of a block.
        // A block asked for before is of the pool being replaced.
        mGeneration++;
        mFramePool.reset();
        mBlocks.clear();
        mPoolWidth = mCaptureStride;
        mPoolHeight = mCaptureHeight;
        mFramePool = mGetPoolCB.Run(ui::Size(mPoolWidth, mPoolHeight),
                                    HalPixelFormat::YCBCR_420_888, mNumOutputBuffers);
        if (!mFramePool) {
            fail("cannot get a frame pool");
            return false;
        }
    }
    mGeometry = geometry;
    return true;
}

bool HevcDecoder::configureDevice(const HevcSps& sps) {
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
        mStreaming = false;
    }
    if (!mDevice) {
        mDevice = V4L2StatelessDevice::open(V4L2_PIX_FMT_HEVC_SLICE);
        if (!mDevice) {
            ALOGE("#%u: No stateless H.265 decoder device", mDebugStreamId);
            return false;
        }
    }
    mDevice->requestBuffers(Queue::Capture, 0);
    mDevice->requestBuffers(Queue::Output, 0);
    v4l2_format coded{};
    coded.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_HEVC_SLICE;
    coded.fmt.pix_mp.width = sps.codedWidth();
    coded.fmt.pix_mp.height = sps.codedHeight();
    coded.fmt.pix_mp.plane_fmt[0].sizeimage = mInputBufferSize;
    if (!mDevice->setFormat(Queue::Output, &coded)) {
        ALOGE("#%u: Cannot set the coded format", mDebugStreamId);
        return false;
    }
    mCodedWidth = coded.fmt.pix_mp.width;
    mCodedHeight = coded.fmt.pix_mp.height;
    // The format of the decoded frames follows from the first parameter set.
    const v4l2_ctrl_hevc_sps& spsControl = sps.v4l2;
    v4l2_ext_control control{};
    control.id = V4L2_CID_STATELESS_HEVC_SPS;
    control.size = sizeof(spsControl);
    control.ptr = const_cast<v4l2_ctrl_hevc_sps*>(&spsControl);
    v4l2_format decoded{};
    decoded.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    if (!mDevice->setOutputControl(&control) || !mDevice->setFormat(Queue::Capture, &decoded)) {
        ALOGE("#%u: Cannot set the decoded format", mDebugStreamId);
        return false;
    }
    const v4l2_pix_format_mplane& format = decoded.fmt.pix_mp;
    mCaptureStride = format.plane_fmt[0].bytesperline;
    mCaptureHeight = format.height;
    // The references, the pictures held for reordering and the frames waiting
    // for their buffer all live in CAPTURE buffers.
    const uint32_t maxReferences = sps.v4l2.sps_max_dec_pic_buffering_minus1 + 1;
    const size_t slotCount = std::clamp<size_t>(
            maxReferences + 4 + sps.v4l2.sps_max_num_reorder_pics, kMinCaptureBuffers,
            kMaxCaptureBuffers);
    // The CAPTURE buffers are the blocks of the frame pool, queued as DMABUF
    // buffers: the driver decodes straight into the memory of a block.  A
    // block keeps the buffer it is queued in, so there is one CAPTURE buffer
    // for every block the pool can hand out (at most mNumOutputBuffers), and
    // the driver keeps the dmabuf mapped instead of mapping it again for
    // every frame.
    const size_t captureCount = std::max(slotCount, mNumOutputBuffers);
    if (!mDevice->requestDmabufBuffers(Queue::Capture, captureCount) ||
        mDevice->bufferCount(Queue::Capture) < slotCount) {
        ALOGE("#%u: Got %zu of %zu CAPTURE buffers", mDebugStreamId,
              mDevice->bufferCount(Queue::Capture), captureCount);
        return false;
    }
    if (!mDevice->requestBuffers(Queue::Output, kBitstreamBuffers) ||
        mDevice->bufferCount(Queue::Output) == 0) {
        ALOGE("#%u: No bitstream buffer", mDebugStreamId);
        return false;
    }
    // The picture slots, and the blocks of the buffers just freed are gone.
    mFreeSlots.resize(slotCount);
    std::iota(mFreeSlots.begin(), mFreeSlots.end(), 0);
    mSlotFree.assign(mFreeSlots.size(), true);
    mSlotHoldsFrame.assign(mFreeSlots.size(), false);
    mSlotReferenced.assign(mFreeSlots.size(), false);
    mSlotBlocks.assign(mFreeSlots.size(), nullptr);
    mSlotBlockIds.assign(mFreeSlots.size(), 0);
    mSlotCaptureBuffers.assign(mFreeSlots.size(), -1);
    mCaptureBuffers.assign(mDevice->bufferCount(Queue::Capture), CaptureBuffer{});
    dropReferences();
    // The references never take the buffer of the picture being decoded, nor
    // those of the frames held back for reordering or waiting for their frame
    // buffer: taking one would leave no buffer to decode the picture that
    // releases them.
    mDpb.setMaxReferences(mFreeSlots.size() - 4);
    if (!startQueues()) {
        return false;
    }
    ALOGI("#%u: Decoding %ux%u into %zu CAPTURE slots, %zu buffers of %ux%u pixels (%u bytes)",
          mDebugStreamId, mCodedWidth, mCodedHeight, mFreeSlots.size(), mCaptureBuffers.size(),
          mCaptureStride, mCaptureHeight, mCaptureStride * mCaptureHeight * 3 / 2);
    return true;
}
HevcDecoder::Picture HevcDecoder::decodePicture(const HevcAccessUnit& unit, int32_t bitstreamId) {
    if (unit.sps == nullptr || unit.pps == nullptr) {
        ALOGW("#%u: A picture refers to parameter sets that have not arrived; dropped",
              mDebugStreamId);
        return Picture::kDropped;
    }
    const HevcSps& sps = *unit.sps;
    const HevcPps& pps = *unit.pps;
    if (sps.v4l2.chroma_format_idc != 1 || sps.v4l2.bit_depth_luma_minus8 != 0) {
        ALOGW("#%u: Only 8-bit 4:2:0 is decoded; picture dropped", mDebugStreamId);
        return Picture::kDropped;
    }
    if (mWaitForIdr && !unit.slice.isIrap()) {
        return Picture::kDropped;
    }
    // The frames decoded by now are output first: they live in the CAPTURE
    // buffers the device would allocate anew, and their blocks are of the
    // size of the frames.  They all precede the pictures of the new size, so
    // the ones held back for reordering go as well.
    const Geometry geometry{sps.width, sps.height, sps.cropLeft, sps.cropTop};
    const bool fits =
            mDevice && sps.codedWidth() <= mCodedWidth && sps.codedHeight() <= mCodedHeight;
    if (!fits || geometry != mGeometry) {
        bool held = false;
        for (Frame& frame : mFrames) {
            held = true;
            frame.mayOutput = true;
        }
        if (held) {
            return Picture::kNoBuffer;
        }
    }
    if (!setup(sps, geometry)) {
        return Picture::kDropped;
    }
    const int32_t slot = takeSlot();
    if (slot < 0) {
        return Picture::kNoBuffer;
    }
    if (mBlocks.empty()) {
        releaseSlot(slot);
        requestBlock();
        return Picture::kNoBuffer;
    }
    // The references of the picture, and where it is decoded: into the block
    // of the CAPTURE slot.
    const uint64_t timestamp = nextTimestamp();
    v4l2_ctrl_hevc_decode_params decodeParams{};
    std::vector<int32_t> released;
    const HevcDpb::Prepare prepared =
            mDpb.preparePicture(sps, unit.slice, slot, timestamp, &decodeParams, &released);
    if (prepared != HevcDpb::Prepare::kOk) {
        if (prepared == HevcDpb::Prepare::kError) {
            ALOGW("#%u: The picture buffer cannot take the picture; dropped", mDebugStreamId);
            dropReferences();
        }
        releaseSlot(slot);
        return Picture::kDropped;
    }
    Block block = std::move(mBlocks.front());
    mBlocks.pop_front();
    v4l2_ctrl_hevc_sps spsControl = sps.v4l2;
    v4l2_ctrl_hevc_pps ppsControl = pps.v4l2;
    v4l2_ctrl_hevc_scaling_matrix scalingMatrix{};
    assembleHevcScalingMatrix(sps, pps, &scalingMatrix);
    // The reference picture sets of the SPS as signalled, for the driver of
    // this SoC: arrays of the sizes it takes, the sets first.
    v4l2_ctrl_hevc_ext_sps_st_rps shortTermSets[64] = {};
    v4l2_ctrl_hevc_ext_sps_lt_rps longTermSets[32] = {};
    std::copy(sps.rps.signalled.begin(), sps.rps.signalled.end(), shortTermSets);
    std::copy(sps.rps.longTerm.begin(), sps.rps.longTerm.end(), longTermSets);
    std::vector<v4l2_ext_control> controls;
    auto add = [&controls](uint32_t id, void* data, size_t size) {
        v4l2_ext_control control{};
        control.id = id;
        control.ptr = data;
        control.size = size;
        controls.push_back(control);
    };
    add(V4L2_CID_STATELESS_HEVC_DECODE_PARAMS, &decodeParams, sizeof(decodeParams));
    add(V4L2_CID_STATELESS_HEVC_SPS, &spsControl, sizeof(spsControl));
    add(V4L2_CID_STATELESS_HEVC_PPS, &ppsControl, sizeof(ppsControl));
    add(V4L2_CID_STATELESS_HEVC_SCALING_MATRIX, &scalingMatrix, sizeof(scalingMatrix));
    add(V4L2_CID_STATELESS_HEVC_EXT_SPS_ST_RPS, shortTermSets, sizeof(shortTermSets));
    add(V4L2_CID_STATELESS_HEVC_EXT_SPS_LT_RPS, longTermSets, sizeof(longTermSets));
    const int requestFd = mDevice->allocateRequest();
    bool ok = requestFd >= 0 && mDevice->setRequestControls(requestFd, &controls);
    if (!ok) {
        ALOGW("#%u: The decoder rejects the controls of a picture (control %d: %s); dropped",
              mDebugStreamId, requestFd >= 0 ? static_cast<int>(mDevice->lastControlsError()) : -1,
              strerror(errno));
    } else if (unit.size > mDevice->bufferSize(Queue::Output, 0)) {
        ALOGW("#%u: An access unit of %zu bytes does not fit a bit stream buffer of %zu bytes; dropped",
              mDebugStreamId, unit.size, mDevice->bufferSize(Queue::Output, 0));
        ok = false;
    }
    // The block the picture is decoded into is the memory of its CAPTURE
    // buffer.
    const C2Handle* const handle = block.block->handle();
    const int dmabufFd = handle != nullptr && handle->numFds > 0 ? handle->data[0] : -1;
    if (ok && dmabufFd < 0) {
        ALOGW("#%u: The frame block has no dmabuf; picture dropped", mDebugStreamId);
        ok = false;
    }
    // Whether the CAPTURE buffer went to its queue: from then on it only
    // comes back through the queue.
    bool queued = false;
    bool completed = false;
    uint32_t outputFlags = 0;
    uint32_t captureFlags = 0;
    int output = -1;
    int capture = -1;
    const int32_t captureBuffer = block.captureBuffer;
    if (ok) {
        mSlotBlocks[slot] = block.block;
        mSlotBlockIds[slot] = block.id;
        mSlotCaptureBuffers[slot] = captureBuffer;
        memcpy(mDevice->bufferData(Queue::Output, 0), unit.data, unit.size);
        queued = mDevice->queueDmabuf(Queue::Capture, captureBuffer, dmabufFd, 0, timestamp, -1);
        completed = queued &&
                    mDevice->queueBuffer(Queue::Output, 0, unit.size, timestamp, requestFd) &&
                    mDevice->queueRequest(requestFd) &&
                    mDevice->waitRequest(requestFd, kDecodeTimeoutMs);
        // Once the request is complete both buffers are done.
        if (completed) {
            output = dequeueDone(*mDevice, Queue::Output, &outputFlags);
            capture = dequeueDone(*mDevice, Queue::Capture, &captureFlags);
        }
    } else {
        // The block was not queued: the slot takes it, so that the release
        // below (the picture is dropped) hands it back to the pool.
        mSlotBlocks[slot] = std::move(block.block);
        mSlotBlockIds[slot] = block.id;
        mSlotCaptureBuffers[slot] = captureBuffer;
    }
    if (requestFd >= 0) {
        close(requestFd);
    }
    const bool decoded = output == 0 && capture == captureBuffer &&
                         !(outputFlags & V4L2_BUF_FLAG_ERROR) && !(captureFlags & V4L2_BUF_FLAG_ERROR);
    if (queued && (output < 0 || capture < 0)) {
        // Buffers are left in the queues: stopping them hands every one back.
        ALOGE("#%u: The decoder did not finish a picture", mDebugStreamId);
        if (!restartQueues()) {
            fail("cannot restart the queues of the decoder");
        }
    }
    for (const int32_t releasedSlot : released) {
        referenceReleased(releasedSlot);
    }
    // The picture is a reference from now on, as far as it decoded.
    mSlotHoldsFrame[slot] = decoded;
    updateSlot(slot);
    if (decoded) {
        mWaitForIdr = false;
        const int32_t picOrderCnt = mDpb.currentPicOrderCnt();
        // A picture with a greater count has been decoded since; and the
        // pictures before an intra random access one that dropped its
        // leading pictures are all that is still to come.
        const bool all = mDpb.currentNoRaslOutput();
        for (Frame& frame : mFrames) {
            frame.mayOutput = frame.mayOutput || all || frame.picOrderCnt < picOrderCnt;
        }
        if (unit.slice.picOutputFlag) {
            mFrames.push_back(Frame{bitstreamId, slot, picOrderCnt, mDraining});
            if (bitstreamId < 0) {
                frameOutput(slot);
            }
        } else {
            frameOutput(slot);
        }
        return Picture::kDecoded;
    }
    // Nothing of the picture is usable, and neither is what referred to it.
    dropReferences();
    return Picture::kDropped;
}

void HevcDecoder::requestBlock() {
    if (mFetchingBlock || !mFramePool || mFailed) {
        return;
    }
    mFetchingBlock = true;
    if (!mFramePool->getVideoFrame(::base::BindOnce(&HevcDecoder::onBlock, mWeakThis, mGeneration))) {
        mFetchingBlock = false;
        fail("cannot ask for a frame block");
    }
}

void HevcDecoder::onBlock(
        uint32_t generation,
        std::optional<android::VideoFramePool::FrameWithBlockId> frameWithBlockId) {
    mFetchingBlock = false;
    if (mFailed) {
        return;
    }
    if (generation != mGeneration) {
        // The decoder was flushed: the block goes back to the pool when
        // |frameWithBlockId| is dropped, and a picture waiting for a block
        // asks for another one.
        frameWithBlockId.reset();
        pump();
        return;
    }
    std::shared_ptr<C2GraphicBlock> block;
    uint32_t blockId = 0;
    if (frameWithBlockId && frameWithBlockId->first) {
        block = frameWithBlockId->first->getBlock();
        blockId = frameWithBlockId->second;
    }
    if (!block) {
        fail("no frame block for a decoded picture");
        return;
    }
    // The pool may hand out the memory of a block the client has already
    // displayed and released while the decoder still keeps it as a reference
    // picture: the slot that holds it takes this block in place of the old
    // one (the same memory), and the block is not free for a new picture.
    for (size_t slot = 0; slot < mSlotBlocks.size(); slot++) {
        if (mSlotBlocks[slot] && mSlotBlockIds[slot] == blockId) {
            ALOGV("#%u: The pool gave out the block of slot %zu again; adopted", mDebugStreamId,
                  slot);
            mSlotBlocks[slot] = std::move(block);
            pump();
            return;
        }
    }
    const int32_t captureBuffer = captureBufferForBlock(blockId);
    if (captureBuffer < 0) {
        fail("no free CAPTURE buffer for a frame block");
        return;
    }
    mBlocks.push_back(Block{std::move(block), blockId, captureBuffer});
    pump();
}

int32_t HevcDecoder::captureBufferForBlock(uint32_t blockId) {
    for (size_t index = 0; index < mCaptureBuffers.size(); index++) {
        if (mCaptureBuffers[index].used && mCaptureBuffers[index].blockId == blockId) {
            return static_cast<int32_t>(index);
        }
    }
    // An id no picture holds any more can give its buffer to this block.
    auto held = [this](uint32_t id) {
        for (size_t slot = 0; slot < mSlotBlocks.size(); slot++) {
            if (mSlotBlocks[slot] && mSlotBlockIds[slot] == id) {
                return true;
            }
        }
        for (const Block& block : mBlocks) {
            if (block.id == id) {
                return true;
            }
        }
        return false;
    };
    for (size_t index = 0; index < mCaptureBuffers.size(); index++) {
        if (!mCaptureBuffers[index].used) {
            mCaptureBuffers[index] = CaptureBuffer{blockId, true};
            return static_cast<int32_t>(index);
        }
    }
    for (size_t index = 0; index < mCaptureBuffers.size(); index++) {
        if (!held(mCaptureBuffers[index].blockId)) {
            mCaptureBuffers[index] = CaptureBuffer{blockId, true};
            return static_cast<int32_t>(index);
        }
    }
    return -1;
}

bool HevcDecoder::outputFrames() {
    bool output = false;
    while (mFramePool && !mFailed && !mFrames.empty()) {
        // The first one in display order among the frames that may be output.
        auto next = mFrames.end();
        for (auto it = mFrames.begin(); it != mFrames.end(); ++it) {
            if (it->mayOutput && (next == mFrames.end() || it->picOrderCnt < next->picOrderCnt)) {
                next = it;
            }
        }
        if (next == mFrames.end()) {
            break;
        }
        const int32_t slot = next->slot;
        const int32_t bitstreamId = next->bitstreamId;
        std::shared_ptr<C2GraphicBlock> block = mSlotBlocks[slot];
        mFrames.erase(next);
        if (!block) {
            fail("a decoded picture has no frame block");
            return output;
        }
        std::unique_ptr<android::VideoFrame> frame = android::VideoFrame::Create(std::move(block));
        if (!frame) {
            fail("cannot wrap a frame block");
            return output;
        }
        frame->setVisibleRect(::android::Rect(mGeometry.left, mGeometry.top,
                                             mGeometry.left + mGeometry.width,
                                             mGeometry.top + mGeometry.height));
        frame->setBitstreamId(bitstreamId);
        frameOutput(slot);
        mOutputCB.Run(std::move(frame));
        output = true;
    }
    if (!mFailed) {
        finishDrain();
    }
    return output;
}

void HevcDecoder::finishDrain() {
    if (!mDraining || !mInputs.empty() || !mFrames.empty()) {
        return;
    }
    mDraining = false;
    if (mDrainCb) {
        mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(std::move(mDrainCb), DecodeStatus::kOk));
    }
}

void HevcDecoder::fail(const char* reason) {
    if (mFailed) {
        return;
    }
    mFailed = true;
    ALOGE("#%u: %s", mDebugStreamId, reason);
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
        mStreaming = false;
    }
    mErrorCB.Run();
}

int32_t HevcDecoder::takeSlot() {
    if (mFreeSlots.empty()) {
        return -1;
    }
    const int32_t slot = mFreeSlots.back();
    mFreeSlots.pop_back();
    mSlotFree[slot] = false;
    return slot;
}

void HevcDecoder::releaseSlot(int32_t slot) {
    if (!mSlotFree[slot]) {
        mSlotFree[slot] = true;
        mSlotBlocks[slot].reset();
        mSlotBlockIds[slot] = 0;
        mSlotCaptureBuffers[slot] = -1;
        mFreeSlots.push_back(slot);
    }
}

void HevcDecoder::frameOutput(int32_t slot) {
    mSlotHoldsFrame[slot] = false;
    if (!mSlotReferenced[slot]) {
        releaseSlot(slot);
    }
}

void HevcDecoder::referenceReleased(int32_t slot) {
    mSlotReferenced[slot] = false;
    if (!mSlotHoldsFrame[slot]) {
        releaseSlot(slot);
    }
}

void HevcDecoder::updateSlot(int32_t slot) {
    mSlotReferenced[slot] = mDpb.isReference(slot);
    if (!mSlotHoldsFrame[slot] && !mSlotReferenced[slot]) {
        releaseSlot(slot);
    }
}

void HevcDecoder::dropReferences() {
    mDpb.reset();
    mWaitForIdr = true;
    for (size_t slot = 0; slot < mSlotReferenced.size(); slot++) {
        mSlotReferenced[slot] = false;
        if (!mSlotHoldsFrame[slot]) {
            releaseSlot(static_cast<int32_t>(slot));
        }
    }
}

bool HevcDecoder::startQueues() {
    mStreaming = mDevice->start(Queue::Capture) && mDevice->start(Queue::Output);
    return mStreaming;
}

bool HevcDecoder::restartQueues() {
    mDevice->stop(Queue::Capture);
    mDevice->stop(Queue::Output);
    mStreaming = false;
    // Buffers held this side stay held: stopping the queues hands back the
    // queued ones only.
    return startQueues();
}

}  // namespace android::hardware::rockchip::media
