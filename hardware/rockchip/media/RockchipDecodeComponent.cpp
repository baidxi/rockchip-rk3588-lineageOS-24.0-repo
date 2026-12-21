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

#define LOG_TAG "RockchipDecodeComponent"
// #define LOG_NDEBUG 0

#include "RockchipDecodeComponent.h"

#include "RockchipComponentFactory.h"

#include <atomic>
#include <utility>

#include <base/bind.h>
#include <base/callback_helpers.h>
#include <log/log.h>
#include <utils/Trace.h>

#include <v4l2_codec2/common/VideoTypes.h>

#include "Av1Decoder.h"
#include "H264Decoder.h"
#include "HevcDecoder.h"

namespace android::hardware::rockchip::media {

namespace {

// The buffers the client keeps besides the ones the decoder holds: those
// CCodecBufferChannel keeps in flight, with a smoothness factor of 4, and the
// three a Surface has rendered but not released yet.  The same count
// V4L2DecodeComponent asks for.
constexpr size_t kClientBuffers = 4 + 3;

}  // namespace

// static
std::shared_ptr<C2Component> RockchipDecodeComponent::create(
        const std::string& name, c2_node_id_t id,
        std::shared_ptr<android::DecodeInterface> intfImpl,
        C2ComponentFactory::ComponentDeleter deleter) {
    static std::atomic<uint32_t> nextDebugStreamId = 0;
    const uint32_t debugStreamId = nextDebugStreamId.fetch_add(1, std::memory_order_relaxed);
    const VideoCodec codec = name == RockchipComponentFactory::kHevcDecoder ? VideoCodec::HEVC
                             : name == RockchipComponentFactory::kAv1Decoder ? VideoCodec::AV1
                                                                             : VideoCodec::H264;
    return std::shared_ptr<C2Component>(
            new RockchipDecodeComponent(debugStreamId, name, id, std::move(intfImpl), codec),
            deleter);
}

RockchipDecodeComponent::RockchipDecodeComponent(uint32_t debugStreamId,
                                                 const std::string& name, c2_node_id_t id,
                                                 std::shared_ptr<android::DecodeInterface> intfImpl,
                                                 VideoCodec codec)
      : android::DecodeComponent(debugStreamId, name, id, std::move(intfImpl)),
        mCodec(codec) {}

void RockchipDecodeComponent::startTask(c2_status_t* status, ::base::WaitableEvent* done) {
    ALOG_ASSERT(mDecoderTaskRunner->RunsTasksInCurrentSequence());
    ::base::ScopedClosureRunner signalDone(
            ::base::BindOnce(&::base::WaitableEvent::Signal, ::base::Unretained(done)));
    *status = C2_CORRUPTED;

    // The component resets |mDecoder| before it stops the decoder thread, so
    // |this| outlives the callbacks bound to it.
    // What the decoder has in common is where it gets its frame buffers, how
    // it hands them out and how it fails: the two decoders take the same
    // callbacks.
    android::VideoDecoder::GetPoolCB getPoolCB =
            ::base::BindRepeating(&RockchipDecodeComponent::getVideoFramePool,
                                  ::base::Unretained(this));
    android::VideoDecoder::OutputCB outputCB =
            ::base::BindRepeating(&RockchipDecodeComponent::onOutputFrameReady,
                                  ::base::Unretained(this));
    android::VideoDecoder::ErrorCB errorCB =
            ::base::BindRepeating(&RockchipDecodeComponent::reportError, ::base::Unretained(this),
                                  C2_CORRUPTED);
    const size_t outputBuffers =
            android::DecodeInterface::getOutputDelay(mCodec) + kClientBuffers;
    if (mCodec == VideoCodec::HEVC) {
        mDecoder = std::make_unique<HevcDecoder>(mDebugStreamId, mIntfImpl->getInputBufferSize(),
                                                 outputBuffers, getPoolCB, outputCB, errorCB,
                                                 mDecoderTaskRunner);
    } else if (mCodec == VideoCodec::AV1) {
        mDecoder = std::make_unique<Av1Decoder>(mDebugStreamId, mIntfImpl->getInputBufferSize(),
                                                outputBuffers, getPoolCB, outputCB, errorCB,
                                                mDecoderTaskRunner);
    } else {
        mDecoder = std::make_unique<H264Decoder>(mDebugStreamId, mIntfImpl->getInputBufferSize(),
                                                 outputBuffers, getPoolCB, outputCB, errorCB,
                                                 mDecoderTaskRunner);
    }

    // The color aspects of the output start out as the interface's.
    if (mIntfImpl->queryColorAspects(&mCurrentColorAspects) != C2_OK) {
        return;
    }
    mPendingColorAspectsChange = false;
    *status = C2_OK;
}

}  // namespace android::hardware::rockchip::media
