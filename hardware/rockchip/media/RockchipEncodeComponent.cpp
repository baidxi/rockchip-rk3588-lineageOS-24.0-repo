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

#define LOG_TAG "RockchipEncodeComponent"
// #define LOG_NDEBUG 0

#include "RockchipEncodeComponent.h"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <inttypes.h>
#include <utility>
#include <vector>

#include <C2AllocatorGralloc.h>
#include <C2Buffer.h>
#include <C2Config.h>
#include <base/bind.h>
#include <base/bind_helpers.h>
#include <cutils/native_handle.h>
#include <grallocinfo/grallocinfo.h>
#include <log/log.h>
#include <ui/GraphicBufferMapper.h>

#include <v4l2_codec2/common/EncodeHelpers.h>
#include <v4l2_codec2/common/H264.h>
#include <v4l2_codec2/common/VideoPixelFormat.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>

#include "RkvencEncoder.h"

namespace android::hardware::rockchip::media {

namespace {

// DRM_FORMAT_MOD_LINEAR and DRM_FORMAT_MOD_INVALID: a buffer with either is
// in the byte order of its format; anything else is tiled by the GPU.
constexpr uint64_t kModifierLinear = 0;
constexpr uint64_t kModifierInvalid = 0x00ffffffffffffffULL;

// The values of V4L2_CID_MPEG_VIDEO_HEVC_LEVEL of the H.265 levels of Codec 2.
uint8_t c2HevcLevelToV4L2Level(C2Config::level_t level) {
    switch (level) {
        case C2Config::LEVEL_HEVC_MAIN_1: return V4L2_MPEG_VIDEO_HEVC_LEVEL_1;
        case C2Config::LEVEL_HEVC_MAIN_2: return V4L2_MPEG_VIDEO_HEVC_LEVEL_2;
        case C2Config::LEVEL_HEVC_MAIN_2_1: return V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1;
        case C2Config::LEVEL_HEVC_MAIN_3: return V4L2_MPEG_VIDEO_HEVC_LEVEL_3;
        case C2Config::LEVEL_HEVC_MAIN_3_1: return V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1;
        case C2Config::LEVEL_HEVC_MAIN_4: return V4L2_MPEG_VIDEO_HEVC_LEVEL_4;
        case C2Config::LEVEL_HEVC_MAIN_4_1: return V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1;
        case C2Config::LEVEL_HEVC_MAIN_5: return V4L2_MPEG_VIDEO_HEVC_LEVEL_5;
        case C2Config::LEVEL_HEVC_MAIN_5_1: return V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1;
        case C2Config::LEVEL_HEVC_MAIN_5_2: return V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2;
        case C2Config::LEVEL_HEVC_MAIN_6: return V4L2_MPEG_VIDEO_HEVC_LEVEL_6;
        case C2Config::LEVEL_HEVC_MAIN_6_1: return V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1;
        case C2Config::LEVEL_HEVC_MAIN_6_2: return V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2;
        default: return V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1;
    }
}

// The bytes of the VPS, SPS and PPS that open an H.265 bit stream in the
// Annex B format, start codes included: everything up to the first NAL unit
// that is none of them. Zero when the stream does not open with a VPS.
size_t hevcParameterSetsSize(const uint8_t* data, size_t size) {
    if (size < 6 || data[0] != 0 || data[1] != 0 || data[2] != 0 || data[3] != 1 ||
        data[4] >> 1 != 32)
        return 0;
    for (size_t i = 5; i + 3 < size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            // A NAL unit starts here; its start code has four bytes when a
            // zero precedes them.
            const uint8_t type = data[i + 3] >> 1;
            if (type < 32 || type > 34) return i - (data[i - 1] == 0 ? 1 : 0);
        }
    }
    return size;
}

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b) << 8 |
           static_cast<uint32_t>(c) << 16 | static_cast<uint32_t>(d) << 24;
}

// What the core makes of a source buffer, from its DRM format: the pixel
// format in the byte order of the VideoPixelFormat names, and how many
// planes the buffer has. The core converts 8 bit RGB itself.
bool sourceFormat(uint32_t format, android::VideoPixelFormat* pixelFormat, uint32_t* planes) {
    switch (format) {
        case fourcc('A', 'B', '2', '4'):  // ABGR8888: R, G, B, A in memory
        case fourcc('X', 'B', '2', '4'):  // XBGR8888: R, G, B, X
            *pixelFormat = android::VideoPixelFormat::RGBA;
            *planes = 1;
            return true;
        case fourcc('B', 'G', '2', '4'):  // BGRA8888: A, B, G, R
        case fourcc('B', 'X', '2', '4'):  // BGRX8888: X, B, G, R
            *pixelFormat = android::VideoPixelFormat::ABGR;
            *planes = 1;
            return true;
        case fourcc('A', 'R', '2', '4'):  // ARGB8888: B, G, R, A
        case fourcc('X', 'R', '2', '4'):  // XRGB8888: B, G, R, X
            *pixelFormat = android::VideoPixelFormat::BGRA;
            *planes = 1;
            return true;
        case fourcc('R', 'A', '2', '4'):  // RGBA8888: A, R, G, B
        case fourcc('R', 'X', '2', '4'):  // RGBX8888: X, R, G, B
            *pixelFormat = android::VideoPixelFormat::ARGB;
            *planes = 1;
            return true;
        case fourcc('N', 'V', '1', '2'):
            *pixelFormat = android::VideoPixelFormat::NV12;
            *planes = 2;
            return true;
        case fourcc('N', 'V', '2', '1'):
            *pixelFormat = android::VideoPixelFormat::NV21;
            *planes = 2;
            return true;
        default:
            return false;
    }
}

}  // namespace

// static
std::shared_ptr<C2Component> RockchipEncodeComponent::create(
        const std::string& name, c2_node_id_t id,
        std::shared_ptr<android::EncodeInterface> intfImpl,
        C2ComponentFactory::ComponentDeleter deleter) {
    return std::shared_ptr<C2Component>(new RockchipEncodeComponent(name, id, std::move(intfImpl)),
                                        deleter);
}

RockchipEncodeComponent::RockchipEncodeComponent(const std::string& name, c2_node_id_t id,
                                                 std::shared_ptr<android::EncodeInterface> intfImpl)
      : android::EncodeComponent(name, id, std::move(intfImpl)) {
    mWeakThis = mWeakThisFactory.GetWeakPtr();
}

RockchipEncodeComponent::~RockchipEncodeComponent() {
    mWeakThisFactory.InvalidateWeakPtrs();
}

c2_status_t RockchipEncodeComponent::queue_nb(std::list<std::unique_ptr<C2Work>>* const items) {
    if (mComponentState != ComponentState::RUNNING) {
        ALOGE("Trying to queue work item while component is not running");
        return C2_BAD_STATE;
    }

    // A frame of a surface comes with the fence of its rendering, which the
    // encoder waits for.
    {
        std::lock_guard<std::mutex> lock(mFenceLock);
        for (const auto& work : *items) {
            if (work->input.buffers.empty() || !work->input.buffers[0]) {
                continue;
            }
            // The fence travels with the graphic block.
            const C2BufferData data = work->input.buffers[0]->data();
            ::C2Fence fence =
                    data.graphicBlocks().empty() ? ::C2Fence() : data.graphicBlocks()[0].fence();
            if (fence.valid() && !fence.ready()) {
                mInputFences[work->input.ordinal.frameIndex.peeku()] = fence;
            }
        }
    }

    while (!items->empty()) {
        mEncoderTaskRunner->PostTask(
                FROM_HERE, ::base::BindOnce(&RockchipEncodeComponent::queueTask, mWeakThis,
                                            std::move(items->front())));
        items->pop_front();
    }

    return C2_OK;
}

void RockchipEncodeComponent::queueTask(std::unique_ptr<C2Work> work) {
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    // The component stopped since the work was queued; its work items were
    // reported as aborted then.
    if (!mEncoder) {
        return;
    }

    // Currently only a single worklet per work item is supported. An input
    // buffer should always be supplied unless this is a drain or CSD request.
    ALOG_ASSERT(work->input.buffers.size() <= 1u && work->worklets.size() == 1u);

    // Set the default values for the output worklet.
    work->worklets.front()->output.flags = static_cast<C2FrameData::flags_t>(0);
    work->worklets.front()->output.buffers.clear();
    work->worklets.front()->output.ordinal = work->input.ordinal;

    uint64_t index = work->input.ordinal.frameIndex.peeku();
    int64_t timestamp = static_cast<int64_t>(work->input.ordinal.timestamp.peeku());
    bool endOfStream = work->input.flags & C2FrameData::FLAG_END_OF_STREAM;

    // The input could be a null buffer: then there is nothing to encode on.
    if (!work->input.buffers.empty() && !work->input.buffers[0]) {
        work->input.buffers.clear();
    }

    // The framework might queue an empty CSD request: the parameter sets go
    // out with the first frame.
    if (work->input.buffers.empty() && !endOfStream) {
        reportWork(std::move(work));
        return;
    }

    // By the time we get an input buffer, the output block pool should be
    // configured.
    if (!mOutputBlockPool && !getBlockPool()) {
        reportError(C2_CORRUPTED);
        return;
    }

    if (!work->input.buffers.empty() &&
        !encode(work->input.buffers.front()->data().graphicBlocks().front(), index, timestamp)) {
        return;
    }

    mWorkQueue.push_back(std::move(work));
    if (endOfStream) {
        mEncoder->drain();
    }
}

bool RockchipEncodeComponent::encode(const C2ConstGraphicBlock& block, uint64_t index,
                                     int64_t timestamp) {
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(mEncoder);

    // The frame as the core takes it: its dmabufs, and its planes from the
    // metadata of the buffer. A Codec 2 handle carries the buffer's native
    // handle behind its header, with extra data after it: the mapper wants
    // the native handle, imported.
    const C2Handle* const handle = block.handle();
    native_handle_t* raw = android::UnwrapNativeCodec2GrallocHandle(handle);
    buffer_handle_t imported = nullptr;
    struct grallocinfo_buffer info;
    int error = -EINVAL;
    if (raw && android::GraphicBufferMapper::get().importBufferNoValidate(raw, &imported) ==
                       android::OK) {
        error = grallocinfo_get(imported, &info);
        android::GraphicBufferMapper::get().freeBuffer(imported);
    }
    native_handle_delete(raw);
    if (error) {
        ALOGE("The mapper cannot describe frame %" PRIu64 " (%s)", index, strerror(-error));
        reportError(C2_CORRUPTED);
        return false;
    }
    android::VideoPixelFormat pixelFormat;
    uint32_t planes = 0;
    if (info.modifier != kModifierLinear && info.modifier != kModifierInvalid) {
        ALOGE("Frame %" PRIu64 " is tiled (modifier 0x%016llx), which the core cannot read",
              index, static_cast<unsigned long long>(info.modifier));
        reportError(C2_CORRUPTED);
        return false;
    }
    if (!sourceFormat(info.fourcc, &pixelFormat, &planes) || info.num_planes < planes) {
        ALOGE("Frame %" PRIu64 " has format 0x%08x with %u plane(s), which the core does not take",
              index, info.fourcc, info.num_planes);
        reportError(C2_CORRUPTED);
        return false;
    }
    if (!mFormatLogged) {
        mFormatLogged = true;
        ALOGI("Frames are DRM format 0x%08x, %u plane(s), stride %u", info.fourcc, info.num_planes,
              info.strides[0]);
    }

    std::vector<int> fds;
    for (int i = 0; i < handle->numFds; i++) {
        fds.push_back(handle->data[i]);
    }
    std::vector<android::VideoFramePlane> layouts;
    for (uint32_t i = 0; i < planes; i++) {
        layouts.push_back({info.strides[i], info.offsets[i], 0});
    }

    // The frame rate follows the frames' timestamps: a surface delivers what
    // the display shows, which may be far less than the frame rate asked for.
    constexpr int64_t kMaxFramerateDiff = 5;
    if (mLastFrameTime && (timestamp > *mLastFrameTime)) {
        int64_t newFramerate = std::max(
                static_cast<int64_t>(std::round(1000000.0 / (timestamp - *mLastFrameTime))),
                static_cast<int64_t>(1LL));
        // Frames may come faster than the level of the stream allows.
        if (newFramerate > mMaxFramerate) {
            newFramerate = mMaxFramerate;
        }
        if (std::abs(static_cast<int64_t>(mFramerate) - newFramerate) > kMaxFramerateDiff) {
            ALOGV("Adjusting framerate to %" PRId64 " based on frame timestamps", newFramerate);
            mInterface->setFramerate(static_cast<uint32_t>(newFramerate));
        }
    }
    mLastFrameTime = timestamp;

    // Update dynamic encoding parameters (bitrate, framerate, key frame) if
    // requested.
    if (!updateEncodingParameters()) {
        return false;
    }

    auto frame = std::make_unique<android::VideoEncoder::InputFrame>(
            std::move(fds), layouts, pixelFormat, index, timestamp);
    if (!mEncoder->encode(std::move(frame))) {
        return false;
    }

    return true;
}

::C2Fence RockchipEncodeComponent::takeInputFence(uint64_t index) {
    std::lock_guard<std::mutex> lock(mFenceLock);
    auto it = mInputFences.find(index);
    if (it == mInputFences.end()) {
        return ::C2Fence();
    }
    ::C2Fence fence = it->second;
    mInputFences.erase(it);
    return fence;
}

bool RockchipEncodeComponent::initializeEncoder() {
    ALOG_ASSERT(mEncoderTaskRunner->RunsTasksInCurrentSequence());
    ALOG_ASSERT(!mEncoder);

    mLastFrameTime = std::nullopt;
    mFormatLogged = false;

    // The parameter sets precede the first frame, so the first bit stream
    // buffer carries the CSD.
    mHevc = !isH264Profile(mInterface->getOutputProfile());
    mExtractCSD = true;
    mBitrateMode = mInterface->getBitrateMode();
    mBitrate = mInterface->getBitrate();
    {
        std::lock_guard<std::mutex> lock(mFenceLock);
        mInputFences.clear();
    }

    mEncoder = RkvencEncoder::create(
            mHevc ? VideoCodec::HEVC : VideoCodec::H264, mInterface->getInputVisibleSize(),
            mInterface->getKeyFramePeriod(),
            static_cast<uint32_t>(std::round(mInterface->getFramerate())),
            mHevc ? c2HevcLevelToV4L2Level(mInterface->getOutputLevel())
                  : c2LevelToV4L2Level(mInterface->getOutputLevel()),
            mBitrateMode, mBitrate,
            ::base::BindRepeating(&RockchipEncodeComponent::fetchOutputBlock, mWeakThis),
            ::base::BindRepeating(&RockchipEncodeComponent::onInputBufferDone, mWeakThis),
            ::base::BindRepeating(&RockchipEncodeComponent::onEncoderOutput, mWeakThis),
            ::base::BindRepeating(&RockchipEncodeComponent::onDrainDone, mWeakThis),
            ::base::BindRepeating(&RockchipEncodeComponent::reportError, mWeakThis, C2_CORRUPTED),
            ::base::BindRepeating(&RockchipEncodeComponent::takeInputFence,
                                  ::base::Unretained(this)),
            mEncoderTaskRunner);
    if (!mEncoder) {
        ALOGE("Failed to create the encoder");
        return false;
    }

    return true;
}

void RockchipEncodeComponent::onEncoderOutput(
        size_t dataSize, int64_t timestamp, bool keyFrame,
        std::unique_ptr<::android::BitstreamBuffer> buffer) {
    if (mHevc && mExtractCSD && buffer && buffer->dmabuf) {
        C2WriteView view = buffer->dmabuf->map().get();
        size_t size = hevcParameterSetsSize(
                view.data(), std::min(dataSize, static_cast<size_t>(view.capacity())));
        std::unique_ptr<C2StreamInitDataInfo::output> csd;
        if (size > 0 && !mWorkQueue.empty()) {
            csd = C2StreamInitDataInfo::output::AllocUnique(size, 0u);
        }
        if (csd) {
            memcpy(csd->m.value, view.data(), size);
            mWorkQueue.front()->worklets.front()->output.configUpdate.push_back(std::move(csd));
            mExtractCSD = false;
        } else {
            ALOGE("No VPS, SPS and PPS open the first bit stream buffer");
        }
    }
    onOutputBufferDone(dataSize, timestamp, keyFrame, std::move(buffer));
}

}  // namespace android::hardware::rockchip::media
