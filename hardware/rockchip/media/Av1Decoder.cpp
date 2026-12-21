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

#define LOG_TAG "Av1Decoder"
// #define LOG_NDEBUG 0

#include "Av1Decoder.h"

#include <linux/dma-buf.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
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
// The vb2 OUTPUT queue's buffers are allocated from CMA.  An access unit
// (one temporal unit) is far smaller than the 64 MB input size the interface
// reports for 4K; keep the per-buffer allocation bounded.
constexpr size_t kMaxBitstreamBufferSize = 8 * 1024 * 1024;
constexpr size_t kBitstreamBuffers = 2;
// The eight reference slots of the AV1 decoder, the picture being decoded
// and room for the frames waiting to be copied out.
constexpr size_t kCaptureBuffers = 12;
constexpr int kDecodeTimeoutMs = 1000;
constexpr int kRefSlots = 8;
// The gralloc driver pads the rows of a frame to whole cache lines.
constexpr uint32_t kFrameStrideAlignment = 64;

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

Av1Decoder::Av1Decoder(uint32_t debugStreamId, size_t inputBufferSize, size_t numOutputBuffers,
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

Av1Decoder::~Av1Decoder() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
    }
    mDevice.reset();
    mFramePool.reset();
}

void Av1Decoder::decode(std::unique_ptr<android::ConstBitstreamBuffer> buffer,
                        android::VideoDecoder::DecodeCB decodeCb) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    ALOGV("#%u: decode buffer id %u size %zu", mDebugStreamId, buffer->id, buffer->size);
    Input input;
    input.buffer = std::move(buffer);
    input.decodeCb = std::move(decodeCb);
    mInputs.push_back(std::move(input));
    pump();
}

void Av1Decoder::drain(android::VideoDecoder::DecodeCB drainCb) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (mDrainCb) {
        mTaskRunner->PostTask(FROM_HERE,
                              ::base::BindOnce(std::move(mDrainCb), DecodeStatus::kAborted));
    }
    mDrainCb = std::move(drainCb);
    mDraining = true;
    pump();
}

void Av1Decoder::flush() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    mGeneration++;
    mDrainCb.Reset();
    mDraining = false;
    mInputs.clear();
    mFrames.clear();
    mPendingFrame.reset();
    mPendingBitstreamId = -1;
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
        mStreaming = false;
    }
    mParser.reset();
    mRefSlots.fill(RefSlot{});
    for (size_t i = 0; i < mSlotFree.size(); i++) mSlotFree[i] = true;
    mFreeSlots.clear();
    for (size_t i = 0; i < mSlotFree.size(); i++) {
        mFreeSlots.push_back(static_cast<int32_t>(i));
    }
}

void Av1Decoder::pump() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    while (true) {
        if (mFailed) {
            if (mInputs.empty()) break;
            finishInput();
            continue;
        }
        if (mPendingFrame) {
            const int32_t bitstreamId = mPendingBitstreamId;
            const Picture picture = decodeFrame(*mPendingFrame, bitstreamId);
            if (picture == Picture::kNeedsFrame) break;
            mPendingFrame.reset();
            mPendingBitstreamId = -1;
            if (picture == Picture::kDecoded && bitstreamId >= 0) {
                mInputs.front().hasOutput = true;
            }
            continue;
        }
        if (mInputs.empty()) break;
        Input& input = mInputs.front();
        if (!input.begun) {
            C2ReadView view = input.buffer->dmabuf.map().get();
            if (view.error() != C2_OK) {
                fail("cannot read an input buffer");
                continue;
            }
            const uint8_t* const data = view.data() + input.buffer->offset;
            input.data.assign(data, data + input.buffer->size);
            mParser.begin(input.data.data(), input.data.size());
            input.begun = true;
        }
        // A frame that decodes takes a CAPTURE buffer; keep one free before
        // parsing it, so the parser state is never left half applied.  Before
        // the device is set up there are no CAPTURE buffers yet: the first
        // frame has to be parsed to learn the sequence and the size.
        if (mDevice && mFreeSlots.empty()) break;
        Av1Frame frame;
        if (!mParser.next(&frame)) {
            if (mParser.error()) {
                ALOGW("#%u: AV1 bitstream error; the rest of the input is dropped",
                      mDebugStreamId);
                mParser.reset();
                dropReferences();
            }
            finishInput();
            continue;
        }
        const bool displays = frame.showExistingFrame || frame.showFrame;
        const int32_t bitstreamId = (!input.hasOutput && displays) ? input.buffer->id : -1;
        mPendingFrame = std::move(frame);
        mPendingBitstreamId = bitstreamId;
    }
    requestFrame();
}

void Av1Decoder::finishInput() {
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

bool Av1Decoder::configureDevice(const Av1Sequence& sequence, const Av1Frame& frame) {
    ALOGI("#%u: configureDevice %ux%u", mDebugStreamId, frame.upscaledWidth, frame.height);
    if (mStreaming) {
        mDevice->stop(Queue::Capture);
        mDevice->stop(Queue::Output);
        mStreaming = false;
    }
    if (!mDevice) {
        mDevice = V4L2StatelessDevice::open(V4L2_PIX_FMT_AV1_FRAME);
        ALOGI("#%u: opened decoder device %p", mDebugStreamId, mDevice.get());
        if (!mDevice) {
            ALOGE("#%u: No stateless AV1 decoder device", mDebugStreamId);
            return false;
        }
    }
    mDevice->requestBuffers(Queue::Capture, 0);
    mDevice->requestBuffers(Queue::Output, 0);

    v4l2_format coded{};
    coded.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_AV1_FRAME;
    coded.fmt.pix_mp.width = frame.upscaledWidth;
    coded.fmt.pix_mp.height = frame.height;
    coded.fmt.pix_mp.plane_fmt[0].sizeimage =
            std::min<size_t>(mInputBufferSize, kMaxBitstreamBufferSize);
    if (!mDevice->setFormat(Queue::Output, &coded)) {
        ALOGE("#%u: Cannot set the AV1 coded format: %s", mDebugStreamId, strerror(errno));
        return false;
    }
    mConfiguredWidth = coded.fmt.pix_mp.width;
    mConfiguredHeight = coded.fmt.pix_mp.height;

    // The sequence control outside any request: the driver takes the bit depth
    // and the post-processor from it and refuses the CAPTURE format until the
    // sequence is known.
    v4l2_ctrl_av1_sequence seqControl = sequence.control;
    v4l2_ext_control control{};
    control.id = V4L2_CID_STATELESS_AV1_SEQUENCE;
    control.size = sizeof(seqControl);
    control.ptr = &seqControl;
    if (!mDevice->setOutputControl(&control)) {
        ALOGE("#%u: Cannot set the AV1 sequence: %s", mDebugStreamId, strerror(errno));
        return false;
    }

    v4l2_format decoded{};
    decoded.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    decoded.fmt.pix_mp.width = mConfiguredWidth;
    decoded.fmt.pix_mp.height = mConfiguredHeight;
    if (!mDevice->setFormat(Queue::Capture, &decoded)) {
        ALOGE("#%u: Cannot set the decoded format: %s", mDebugStreamId, strerror(errno));
        return false;
    }
    const v4l2_pix_format_mplane& format = decoded.fmt.pix_mp;
    mCaptureStride = format.plane_fmt[0].bytesperline;
    mCaptureHeight = format.height;

    if (!mDevice->requestBuffers(Queue::Capture, kCaptureBuffers) ||
        mDevice->bufferCount(Queue::Capture) < 9) {
        ALOGE("#%u: Got %zu of %zu CAPTURE buffers (need 9 for the references)",
              mDebugStreamId, mDevice->bufferCount(Queue::Capture), kCaptureBuffers);
        return false;
    }
    if (!mDevice->requestBuffers(Queue::Output, kBitstreamBuffers) ||
        mDevice->bufferCount(Queue::Output) == 0) {
        ALOGE("#%u: No bitstream buffer", mDebugStreamId);
        return false;
    }
    mFreeSlots.resize(mDevice->bufferCount(Queue::Capture));
    std::iota(mFreeSlots.begin(), mFreeSlots.end(), 0);
    mSlotFree.assign(mFreeSlots.size(), true);
    mRefSlots.fill(RefSlot{});

    const Geometry geometry{frame.upscaledWidth, frame.height};
    if (!mFramePool || geometry != mGeometry) {
        mFramePool.reset();
        mFramePool = mGetPoolCB.Run(ui::Size(geometry.width, geometry.height),
                                    HalPixelFormat::YCBCR_420_888, mNumOutputBuffers);
        if (!mFramePool) {
            ALOGE("#%u: cannot get a frame pool", mDebugStreamId);
            return false;
        }
        mGeometry = geometry;
    }
    if (!startQueues()) {
        ALOGE("#%u: cannot start the decoder queues", mDebugStreamId);
        return false;
    }
    ALOGI("#%u: Decoding AV1 %ux%u into %zu CAPTURE buffers of %u bytes", mDebugStreamId,
          frame.upscaledWidth, frame.height, mFreeSlots.size(), format.plane_fmt[0].sizeimage);
    return true;
}

Av1Decoder::Picture Av1Decoder::decodeFrame(const Av1Frame& frame, int32_t bitstreamId) {
    const Av1Sequence& sequence = mParser.sequence();
    if (sequence.bitDepth != 8 || sequence.monochrome || sequence.subsamplingX != 1 ||
        sequence.subsamplingY != 1) {
        fail("unsupported AV1 sequence (only 8-bit 4:2:0 is decoded)");
        dropReferences();
        return Picture::kDropped;
    }

    // A new sequence header, or another frame size: the device is set up
    // again once the frames of the old setup are copied out.
    const Geometry geometry{frame.upscaledWidth, frame.height};
    const bool needConfigure = !mDevice || frame.sequenceChanged || geometry != mGeometry;
    if (needConfigure) {
        if (!mFrames.empty() || mFetchingFrame) return Picture::kNeedsFrame;
        dropReferences();
        mParser.reset();
        if (!configureDevice(sequence, frame)) {
            fail("cannot set the AV1 decoder up");
            return Picture::kDropped;
        }
        if (!frame.intraFrame) {
            // The references went with the old setup; wait for a key frame.
            ALOGW("#%u: the first AV1 frame of a new sequence or size is not intra; dropped",
                  mDebugStreamId);
            return Picture::kDropped;
        }
    } else {
        syncReferenceSlots();
    }

    if (frame.showExistingFrame) {
        const int refIndex = frame.frameToShow;
        if (refIndex < 0 || refIndex >= kRefSlots || mRefSlots[refIndex].slot < 0 ||
            !mParser.referenceSlotValid(refIndex)) {
            ALOGW("#%u: show_existing_frame of an invalid reference slot %d; dropped",
                  mDebugStreamId, refIndex);
            return Picture::kDropped;
        }
        const int32_t captureSlot = mRefSlots[refIndex].slot;
        const uint64_t timestamp = mRefSlots[refIndex].timestamp;
        applyRefresh(frame, captureSlot, timestamp);
        mParser.commit(frame);
        if (bitstreamId >= 0) {
            const uint32_t id = mNextFrameId++;
            mFrames.push_back(Frame{id, bitstreamId, captureSlot});
        }
        releaseUnusedSlots();
        return Picture::kDecoded;
    }

    const int32_t slot = takeSlot();
    if (slot < 0) return Picture::kNeedsFrame;

    v4l2_ctrl_av1_frame frameControl = frame.frame;
    for (int s = 0; s < kRefSlots; s++) {
        const bool valid = mParser.referenceSlotValid(s) && mRefSlots[s].slot >= 0;
        frameControl.reference_frame_ts[s] = valid ? mRefSlots[s].timestamp : 0;
    }
    if (frame.tileData.empty() ||
        frame.tileData.size() > mDevice->bufferSize(Queue::Output, 0)) {
        ALOGW("#%u: an AV1 frame of %zu bytes does not fit a bitstream buffer of %zu bytes; dropped",
              mDebugStreamId, frame.tileData.size(), mDevice->bufferSize(Queue::Output, 0));
        dropReferences();
        mParser.reset();
        releaseUnusedSlots();
        return Picture::kDropped;
    }

    const uint64_t timestamp = nextTimestamp();
    v4l2_ctrl_av1_sequence seqControl = sequence.control;
    v4l2_ctrl_av1_film_grain filmGrain = frame.filmGrain;
    std::vector<v4l2_ctrl_av1_tile_group_entry> tileEntries(V4L2_AV1_MAX_TILE_COUNT);
    std::copy(frame.tileGroupEntries.begin(), frame.tileGroupEntries.end(), tileEntries.begin());
    std::vector<v4l2_ext_control> controls;
    auto add = [&controls](uint32_t id, void* data, size_t size) {
        v4l2_ext_control control{};
        control.id = id;
        control.ptr = data;
        control.size = size;
        controls.push_back(control);
    };
    add(V4L2_CID_STATELESS_AV1_SEQUENCE, &seqControl, sizeof(seqControl));
    add(V4L2_CID_STATELESS_AV1_FRAME, &frameControl, sizeof(frameControl));
    add(V4L2_CID_STATELESS_AV1_TILE_GROUP_ENTRY, tileEntries.data(),
        tileEntries.size() * sizeof(v4l2_ctrl_av1_tile_group_entry));
    add(V4L2_CID_STATELESS_AV1_FILM_GRAIN, &filmGrain, sizeof(filmGrain));
    const int requestFd = mDevice->allocateRequest();
    const bool controlsOk = requestFd >= 0 && mDevice->setRequestControls(requestFd, &controls);
    if (!controlsOk) {
        ALOGW("#%u: The decoder rejects the controls of a frame (control %d: %s); dropped",
              mDebugStreamId,
              requestFd >= 0 ? static_cast<int>(mDevice->lastControlsError()) : -1,
              strerror(errno));
    }

    bool queued = false;
    bool completed = false;
    uint32_t outputFlags = 0;
    uint32_t captureFlags = 0;
    int output = -1;
    int capture = -1;
    if (controlsOk) {
        memcpy(mDevice->bufferData(Queue::Output, 0), frame.tileData.data(), frame.tileData.size());
        queued = mDevice->queueBuffer(Queue::Capture, slot, 0, timestamp, -1);
        completed = queued &&
                    mDevice->queueBuffer(Queue::Output, 0, frame.tileData.size(), timestamp,
                                         requestFd) &&
                    mDevice->queueRequest(requestFd) &&
                    mDevice->waitRequest(requestFd, kDecodeTimeoutMs);
        // Once the request is complete both buffers are done.
        if (completed) {
            output = dequeueDone(*mDevice, Queue::Output, &outputFlags);
            capture = dequeueDone(*mDevice, Queue::Capture, &captureFlags);
        }
    }
    if (requestFd >= 0) {
        close(requestFd);
    }
    const bool decoded = output == 0 && capture == slot &&
                         !(outputFlags & V4L2_BUF_FLAG_ERROR) &&
                         !(captureFlags & V4L2_BUF_FLAG_ERROR);
    if (queued && (output < 0 || capture < 0)) {
        // Buffers are left in the queues: stopping them hands every one back.
        ALOGE("#%u: The decoder did not finish a frame", mDebugStreamId);
        if (!restartQueues()) {
            fail("cannot restart the queues of the decoder");
        }
    }
    if (!decoded) {
        ALOGW("#%u: AV1 frame did not decode; references dropped", mDebugStreamId);
        dropReferences();
        mParser.reset();
        releaseUnusedSlots();
        return Picture::kDropped;
    }

    // The frame decoded: its reference updates and its display, if shown.
    mParser.commit(frame);
    applyRefresh(frame, slot, timestamp);
    if (frame.showFrame) {
        const uint32_t id = mNextFrameId++;
        mFrames.push_back(Frame{id, bitstreamId, slot});
    }
    releaseUnusedSlots();
    return Picture::kDecoded;
}

void Av1Decoder::syncReferenceSlots() {
    for (int s = 0; s < kRefSlots; s++) {
        if (!mParser.referenceSlotValid(s)) mRefSlots[s] = RefSlot{};
    }
}

void Av1Decoder::applyRefresh(const Av1Frame& frame, int32_t slot, uint64_t timestamp) {
    if (frame.refreshFrameFlags == 0) return;
    for (int s = 0; s < kRefSlots; s++) {
        if (frame.refreshFrameFlags & (1u << s)) {
            mRefSlots[s].slot = slot;
            mRefSlots[s].timestamp = timestamp;
        }
    }
}

void Av1Decoder::dropReferences() {
    mRefSlots.fill(RefSlot{});
    releaseUnusedSlots();
}

void Av1Decoder::releaseUnusedSlots() {
    for (size_t s = 0; s < mSlotFree.size(); s++) {
        if (mSlotFree[s]) continue;
        const int32_t slot = static_cast<int32_t>(s);
        bool used = false;
        for (const RefSlot& ref : mRefSlots) {
            if (ref.slot == slot) {
                used = true;
                break;
            }
        }
        if (!used) {
            for (const Frame& frame : mFrames) {
                if (frame.slot == slot) {
                    used = true;
                    break;
                }
            }
        }
        if (!used) {
            mSlotFree[s] = true;
            mFreeSlots.push_back(slot);
        }
    }
}

int32_t Av1Decoder::takeSlot() {
    if (mFreeSlots.empty()) return -1;
    const int32_t slot = mFreeSlots.back();
    mFreeSlots.pop_back();
    mSlotFree[slot] = false;
    return slot;
}

void Av1Decoder::requestFrame() {
    if (mFetchingFrame) {
        return;
    }
    if (!mFramePool || mFailed || mFrames.empty()) {
        finishDrain();
        return;
    }
    const uint32_t frameId = mFrames.front().id;
    mFetchingFrame = true;
    if (!mFramePool->getVideoFrame(
                ::base::BindOnce(&Av1Decoder::onFrame, mWeakThis, frameId, mGeneration))) {
        mFetchingFrame = false;
        fail("cannot ask for a frame buffer");
    }
}

void Av1Decoder::onFrame(
        uint32_t frameId, uint32_t generation,
        std::optional<android::VideoFramePool::FrameWithBlockId> frameWithBlockId) {
    mFetchingFrame = false;
    std::unique_ptr<android::VideoFrame> frame;
    if (frameWithBlockId) {
        frame = std::move(frameWithBlockId->first);
    }
    const auto it = std::find_if(mFrames.begin(), mFrames.end(),
                                 [frameId](const Frame& candidate) {
                                     return candidate.id == frameId;
                                 });
    // A flushed decoder has no use for the frame: it goes back to the pool.
    if (generation != mGeneration || it == mFrames.end()) {
        requestFrame();
        return;
    }
    if (!frame) {
        fail("no frame buffer for a decoded picture");
        return;
    }
    const Frame output = *it;
    if (!copyFrame(*frame, output.slot)) {
        fail("cannot write a frame buffer");
        return;
    }
    frame->setVisibleRect(::android::Rect(0, 0, mGeometry.width, mGeometry.height));
    frame->setBitstreamId(output.bitstreamId);
    mFrames.erase(it);
    releaseUnusedSlots();
    mOutputCB.Run(std::move(frame));
    pump();
}

bool Av1Decoder::copyFrame(android::VideoFrame& frame, int32_t slot) const {
    const std::vector<int>& fds = frame.getFDs();
    if (fds.empty()) {
        return false;
    }
    const size_t stride = (mGeometry.width + kFrameStrideAlignment - 1) /
                          kFrameStrideAlignment * kFrameStrideAlignment;
    const size_t frameSize = stride * mGeometry.height * 3 / 2;
    void* const destination = mmap(nullptr, frameSize, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0],
                                   0);
    if (destination == MAP_FAILED) {
        ALOGE("#%u: Cannot map a frame buffer: %s", mDebugStreamId, strerror(errno));
        return false;
    }

    // The buffer is written through the CPU.
    dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
    ioctl(fds[0], DMA_BUF_IOCTL_SYNC, &sync);
    const uint8_t* const source = static_cast<const uint8_t*>(
            mDevice->bufferData(Queue::Capture, slot));
    const uint8_t* const chroma = source + mCaptureStride * mCaptureHeight;
    uint8_t* const lumaOut = static_cast<uint8_t*>(destination);
    uint8_t* const chromaOut = lumaOut + stride * mGeometry.height;
    for (uint32_t y = 0; y < mGeometry.height; y++) {
        memcpy(lumaOut + y * stride, source + y * mCaptureStride, mGeometry.width);
    }
    for (uint32_t y = 0; y < mGeometry.height / 2; y++) {
        memcpy(chromaOut + y * stride, chroma + y * mCaptureStride, mGeometry.width);
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
    ioctl(fds[0], DMA_BUF_IOCTL_SYNC, &sync);
    munmap(destination, frameSize);
    return true;
}

void Av1Decoder::finishDrain() {
    if (!mDraining || !mInputs.empty() || !mFrames.empty() || mFetchingFrame || mPendingFrame) {
        return;
    }
    mDraining = false;
    if (mDrainCb) {
        mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(std::move(mDrainCb), DecodeStatus::kOk));
    }
}

void Av1Decoder::fail(const char* reason) {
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

bool Av1Decoder::startQueues() {
    mStreaming = mDevice->start(Queue::Capture) && mDevice->start(Queue::Output);
    return mStreaming;
}

bool Av1Decoder::restartQueues() {
    mDevice->stop(Queue::Capture);
    mDevice->stop(Queue::Output);
    mStreaming = false;
    // Buffers held this side stay held: stopping the queues hands back the
    // queued ones only.
    return startQueues();
}

}  // namespace android::hardware::rockchip::media
