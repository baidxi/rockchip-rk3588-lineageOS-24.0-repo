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

#define LOG_TAG "RkvencEncoder"
// #define LOG_NDEBUG 0

#include "RkvencEncoder.h"

#include <inttypes.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>

#include <C2Buffer.h>
#include <base/bind.h>
#include <base/bind_helpers.h>

#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/common/VideoPixelFormat.h>

namespace android::hardware::rockchip::media {

namespace {

constexpr char kEncoderCard[] = "Rockchip RK3588 video encoder";
constexpr char kVideoDevice[] = "/dev/video";
constexpr unsigned kMaxDeviceIndex = 32;

// How many source and bit stream buffers the device holds: the frames in
// flight, which lets the core encode one while the next is queued.
constexpr size_t kBufferCount = 4;

// A frame takes the core a few milliseconds. The poll returns more often
// than that, so that neither a flush nor the end waits for a frame.
constexpr int kPollTimeoutMs = 20;
constexpr auto kFrameTimeout = std::chrono::seconds(5);

// A hardware fence signals within 15 ms (C2Fence); one that does not is not
// waited for any longer.
constexpr int64_t kFenceTimeoutNs = 100 * 1000 * 1000;

// The smallest bit stream buffer asked of the block pool.
constexpr size_t kMinStreamBufferSize = 4096;

bool ioctlRetry(int fd, unsigned long request, void* argument) {
    int status;
    do {
        status = ioctl(fd, request, argument);
    } while (status < 0 && errno == EINTR);
    return status >= 0;
}

// The first video node of the encoder, or -1.
int openEncoderDevice() {
    for (unsigned index = 0; index < kMaxDeviceIndex; index++) {
        std::string path = std::string(kVideoDevice) + std::to_string(index);
        int fd = TEMP_FAILURE_RETRY(open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
        if (fd < 0) {
            continue;
        }
        v4l2_capability capability{};
        if (ioctlRetry(fd, VIDIOC_QUERYCAP, &capability) &&
            !strcmp(reinterpret_cast<const char*>(capability.card), kEncoderCard) &&
            (capability.capabilities & V4L2_CAP_VIDEO_M2M_MPLANE) &&
            (capability.capabilities & V4L2_CAP_STREAMING)) {
            return fd;
        }
        close(fd);
    }
    return -1;
}

// Room for a whole picture in 4:2:0, which every intra frame of it needs.
uint32_t bitstreamSize(const ui::Size& size) {
    return static_cast<uint32_t>(std::max<size_t>(size.width, 64) *
                                 std::max<size_t>(size.height, 64) * 3 / 2);
}

}  // namespace

// static
std::unique_ptr<android::VideoEncoder> RkvencEncoder::create(
        VideoCodec codec, const ui::Size& visibleSize, uint32_t keyFramePeriod,
        uint32_t framerate, int32_t level,
        C2Config::bitrate_mode_t bitrateMode, uint32_t bitrate,
        android::VideoEncoder::FetchOutputBufferCB fetchOutputBufferCb,
        android::VideoEncoder::InputBufferDoneCB inputBufferDoneCb,
        android::VideoEncoder::OutputBufferDoneCB outputBufferDoneCb,
        android::VideoEncoder::DrainDoneCB drainDoneCb, android::VideoEncoder::ErrorCB errorCb,
        InputFenceCB inputFenceCb, scoped_refptr<::base::SequencedTaskRunner> taskRunner) {
    ALOG_ASSERT(keyFramePeriod > 0);
    ALOG_ASSERT(framerate > 0);

    auto* encoder = new RkvencEncoder(codec, visibleSize, keyFramePeriod, level,
                                    std::move(fetchOutputBufferCb),
                                    std::move(inputBufferDoneCb), std::move(outputBufferDoneCb),
                                    std::move(drainDoneCb), std::move(errorCb),
                                    std::move(inputFenceCb), std::move(taskRunner));
    encoder->mFramerate = framerate;
    encoder->mBitrateMode = bitrateMode;
    encoder->mBitrate = bitrate;
    encoder->mWeakThis = encoder->mWeakThisFactory.GetWeakPtr();
    encoder->mDeviceThread = std::thread(&RkvencEncoder::deviceLoop, encoder);
    return std::unique_ptr<android::VideoEncoder>(encoder);
}

RkvencEncoder::RkvencEncoder(VideoCodec codec, const ui::Size& visibleSize,
                             uint32_t keyFramePeriod, int32_t level,
                         android::VideoEncoder::FetchOutputBufferCB fetchOutputBufferCb,
                         android::VideoEncoder::InputBufferDoneCB inputBufferDoneCb,
                         android::VideoEncoder::OutputBufferDoneCB outputBufferDoneCb,
                         android::VideoEncoder::DrainDoneCB drainDoneCb,
                         android::VideoEncoder::ErrorCB errorCb, InputFenceCB inputFenceCb,
                         scoped_refptr<::base::SequencedTaskRunner> taskRunner)
      : mCodec(codec),
        mVisibleSize(visibleSize),
        mLevel(level),
        mFetchOutputBufferCb(std::move(fetchOutputBufferCb)),
        mInputBufferDoneCb(std::move(inputBufferDoneCb)),
        mOutputBufferDoneCb(std::move(outputBufferDoneCb)),
        mDrainDoneCb(std::move(drainDoneCb)),
        mErrorCb(std::move(errorCb)),
        mInputFenceCb(std::move(inputFenceCb)),
        mTaskRunner(std::move(taskRunner)),
        mKeyFramePeriod(keyFramePeriod),
        mFramerate(30),
        mBitrateMode(C2Config::BITRATE_CONST),
        mBitrate(0) {}

RkvencEncoder::~RkvencEncoder() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());

    // No callback runs after this; the thread ends with the device.
    mWeakThisFactory.InvalidateWeakPtrs();
    {
        std::lock_guard<std::mutex> lock(mLock);
        mExit = true;
    }
    mWork.notify_all();
    mDeviceThread.join();
}

bool RkvencEncoder::encode(std::unique_ptr<InputFrame> buffer) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (!buffer) {
        ALOGW("Empty encode request");
        return false;
    }

    std::lock_guard<std::mutex> lock(mLock);
    if (mFailed) {
        return false;
    }
    auto frame = std::make_unique<Frame>();
    frame->index = buffer->index();
    frame->timestamp = buffer->timestamp();
    frame->input = std::move(buffer);
    mFrames.push_back(std::move(frame));
    mWork.notify_one();

    return true;
}

void RkvencEncoder::drain() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    {
        std::lock_guard<std::mutex> lock(mLock);
        mDraining = true;
    }
    mWork.notify_one();
}

void RkvencEncoder::flush() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    // The frames of before report to nobody, and neither does the drain.
    mGeneration++;
    std::unique_lock<std::mutex> lock(mLock);
    mFlush = true;
    mWork.notify_one();
    mFlushed.wait(lock, [this] { return !mFlush; });
}

bool RkvencEncoder::setBitrate(uint32_t bitrate) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (bitrate == 0) {
        ALOGE("A bit rate of 0 is no rate");
        return false;
    }
    std::lock_guard<std::mutex> lock(mLock);
    mBitrate = bitrate;
    mBitratePending = true;
    return true;
}

bool RkvencEncoder::setPeakBitrate(uint32_t /*peakBitrate*/) {
    // The core has no peak bit rate: the mode alone decides.
    return true;
}

bool RkvencEncoder::setFramerate(uint32_t framerate) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (framerate == 0) {
        ALOGE("A frame rate of 0 is no rate");
        return false;
    }
    std::lock_guard<std::mutex> lock(mLock);
    mFramerate = framerate;
    mFrameratePending = true;
    return true;
}

void RkvencEncoder::requestKeyframe() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    std::lock_guard<std::mutex> lock(mLock);
    mKeyframeRequested = true;
}

void RkvencEncoder::deviceLoop() {
#ifdef __linux__
    pthread_setname_np(pthread_self(), "RkVencDevice");
#endif
    std::unique_lock<std::mutex> lock(mLock);
    for (;;) {
        if (mFlush) {
            dropFrames();
            mFlush = false;
            mFlushed.notify_all();
        }
        if (mExit) {
            break;
        }

        if (mFailed) {
            // Nothing is encoded any more; a flush still drops what comes.
            mFrames.clear();
            mWork.wait(lock, [this] { return mExit || mFlush; });
            continue;
        }

        // What the device takes goes in.
        while (queueNext(&lock) && !mFailed) {
        }
        if (mFailed) {
            continue;
        }
        const bool inDevice =
                std::any_of(mFrames.begin(), mFrames.end(),
                            [](const std::unique_ptr<Frame>& frame) {
                                return frame->sourceBuffer >= 0;
                            });
        if (!inDevice) {
            if (mDraining && idle()) {
                mDraining = false;
                mTaskRunner->PostTask(
                        FROM_HERE,
                        ::base::BindOnce(&RkvencEncoder::drainDone, mWeakThis, mGeneration));
            }
            // Nothing is in the device. Sleep until there is something to
            // queue, or a drain ends with the last bit stream going out.
            mWork.wait(lock, [this] {
                if (mExit || mFlush) {
                    return true;
                }
                if (mFrames.empty()) {
                    return mDraining && idle();
                }
                // A frame waits for the device to open or for a bit stream
                // buffer, which comes back from the task runner.
                return mDeviceFd < 0 ||
                       std::any_of(mStreamBuffers.begin(), mStreamBuffers.end(),
                                   [](const StreamBuffer& buffer) { return buffer.free; });
            });
            continue;
        }
        if (std::chrono::steady_clock::now() - mFrameStart > kFrameTimeout) {
            fail("the core did not finish a frame");
            continue;
        }

        // Frames are in the device: wait briefly.
        lock.unlock();
        struct pollfd pollFd = {.fd = mDeviceFd, .events = POLLIN | POLLOUT, .revents = 0};
        int status = poll(&pollFd, 1, kPollTimeoutMs);
        int pollError = errno;
        lock.lock();

        if (mFailed) {
            continue;
        }
        if (status < 0) {
            if (pollError != EINTR) {
                fail("poll on the device");
            }
        } else if (pollFd.revents & (POLLERR | POLLNVAL)) {
            fail("the device signalled an error");
        } else if (status > 0) {
            dequeueFinished(&lock);
        }
    }
    closeDevice();
}

bool RkvencEncoder::openDevice() {
    ALOG_ASSERT(mDeviceFd < 0);
    ALOG_ASSERT(!mStreaming);

    mDeviceFd = openEncoderDevice();
    if (mDeviceFd < 0) {
        ALOGE("No encoder device");
        return false;
    }

    // The parameter sets precede the first frame and every intra frame after
    // it; the rate control decides the QP of a frame from the mode and the
    // rate. The QPs are where the rate control starts; V4L2 has no QP controls
    // for H.265, a stream takes these two whatever its standard is.
    std::vector<v4l2_ext_control> controls = {
            {.id = V4L2_CID_MPEG_VIDEO_GOP_SIZE,
             .value = static_cast<int32_t>(std::min<uint32_t>(mKeyFramePeriod, INT32_MAX))},
            {.id = V4L2_CID_MPEG_VIDEO_HEADER_MODE,
             .value = static_cast<int32_t>(V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME)},
            {.id = V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR, .value = 1},
            {.id = V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, .value = 1},
            {.id = V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, .value = 26},
            {.id = V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP, .value = 28},
            {.id = static_cast<uint32_t>(
                     mCodec == VideoCodec::HEVC ? V4L2_CID_MPEG_VIDEO_HEVC_LEVEL
                                                 : V4L2_CID_MPEG_VIDEO_H264_LEVEL),
             .value = mLevel},
    };
    if (!setControls(&controls)) {
        ALOGE("VIDIOC_S_EXT_CTRLS failed: %s", strerror(errno));
        return false;
    }

    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    format.fmt.pix_mp.pixelformat =
            mCodec == VideoCodec::HEVC ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;
    format.fmt.pix_mp.width = mVisibleSize.width;
    format.fmt.pix_mp.height = mVisibleSize.height;
    format.fmt.pix_mp.plane_fmt[0].sizeimage = bitstreamSize(mVisibleSize);
    if (!ioctlRetry(mDeviceFd, VIDIOC_S_FMT, &format)) {
        ALOGE("VIDIOC_S_FMT of the bit stream failed: %s", strerror(errno));
        return false;
    }

    v4l2_requestbuffers request{};
    request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    request.memory = V4L2_MEMORY_MMAP;
    request.count = kBufferCount;
    if (!ioctlRetry(mDeviceFd, VIDIOC_REQBUFS, &request) || request.count == 0) {
        ALOGE("VIDIOC_REQBUFS of the bit stream failed: %s", strerror(errno));
        return false;
    }
    mStreamBuffers.resize(request.count);
    for (size_t i = 0; i < mStreamBuffers.size(); i++) {
        v4l2_buffer buffer{};
        v4l2_plane plane{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.index = i;
        buffer.length = 1;
        buffer.m.planes = &plane;
        if (!ioctlRetry(mDeviceFd, VIDIOC_QUERYBUF, &buffer)) {
            ALOGE("VIDIOC_QUERYBUF failed: %s", strerror(errno));
            return false;
        }
        mStreamBuffers[i].size = plane.length;
        mStreamBuffers[i].data = mmap(nullptr, plane.length, PROT_READ, MAP_SHARED, mDeviceFd,
                                      plane.m.mem_offset);
        if (mStreamBuffers[i].data == MAP_FAILED) {
            mStreamBuffers[i].data = nullptr;
            ALOGE("mmap of a bit stream buffer failed: %s", strerror(errno));
            return false;
        }
    }

    ALOGI("Device open for %s %ux%u, a key frame every %u frame(s), level %d",
          mCodec == VideoCodec::HEVC ? "H.265" : "H.264", mVisibleSize.width,
          mVisibleSize.height, mKeyFramePeriod, mLevel);
    return true;
}

bool RkvencEncoder::prepareSource(const InputFrame& frame) {
    ALOG_ASSERT(mSourceBuffers.empty());

    v4l2_format format{};
    format.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    v4l2_pix_format_mplane& pix = format.fmt.pix_mp;
    pix.width = mVisibleSize.width;
    pix.height = mVisibleSize.height;
    unsigned int planes = 0;
    switch (frame.pixelFormat()) {
        case VideoPixelFormat::RGBA:  // R, G, B, A in memory
            pix.pixelformat = V4L2_PIX_FMT_RGBA32;
            planes = 1;
            break;
        case VideoPixelFormat::ABGR:  // A, B, G, R
            pix.pixelformat = V4L2_PIX_FMT_BGRA32;
            planes = 1;
            break;
        case VideoPixelFormat::BGRA:  // B, G, R, A
            pix.pixelformat = V4L2_PIX_FMT_ABGR32;
            planes = 1;
            break;
        case VideoPixelFormat::ARGB:  // A, R, G, B
            pix.pixelformat = V4L2_PIX_FMT_ARGB32;
            planes = 1;
            break;
        case VideoPixelFormat::NV12:
            pix.pixelformat = V4L2_PIX_FMT_NV12M;
            planes = 2;
            break;
        case VideoPixelFormat::NV21:
            pix.pixelformat = V4L2_PIX_FMT_NV21M;
            planes = 2;
            break;
        default:
            ALOGE("The input is %s, which the core does not take",
                  videoPixelFormatToString(frame.pixelFormat()).c_str());
            return false;
    }
    if (frame.planes().size() < planes) {
        ALOGE("The input has %zu planes, %u are needed", frame.planes().size(), planes);
        return false;
    }
    for (unsigned int i = 0; i < planes; i++) {
        pix.plane_fmt[i].bytesperline = frame.planes()[i].mStride;
    }
    if (!ioctlRetry(mDeviceFd, VIDIOC_S_FMT, &format)) {
        ALOGE("VIDIOC_S_FMT of the source failed: %s", strerror(errno));
        return false;
    }
    mSourcePlanes = pix.num_planes;
    for (unsigned int i = 0; i < mSourcePlanes && i < RkvencEncoder::kMaxPlanes; i++) {
        mSourcePlaneSize[i] = pix.plane_fmt[i].sizeimage;
    }

    v4l2_requestbuffers request{};
    request.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    request.memory = V4L2_MEMORY_DMABUF;
    request.count = kBufferCount;
    if (!ioctlRetry(mDeviceFd, VIDIOC_REQBUFS, &request) || request.count == 0) {
        ALOGE("VIDIOC_REQBUFS of the source failed: %s", strerror(errno));
        return false;
    }
    mSourceBuffers.assign(request.count, true);
    mSourceOwners.assign(request.count, 0);

    return true;
}

bool RkvencEncoder::setControls(std::vector<v4l2_ext_control>* controls) {
    v4l2_ext_controls deviceControls{};
    deviceControls.ctrl_class = V4L2_CTRL_CLASS_MPEG;
    deviceControls.count = controls->size();
    deviceControls.controls = controls->data();
    return ioctlRetry(mDeviceFd, VIDIOC_S_EXT_CTRLS, &deviceControls);
}

bool RkvencEncoder::applySettings() {
    std::vector<v4l2_ext_control> controls;
    if (mBitratePending) {
        controls.push_back(
                {.id = V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
                 .value = static_cast<int32_t>(mBitrateMode == C2Config::BITRATE_VARIABLE ?
                                               V4L2_MPEG_VIDEO_BITRATE_MODE_VBR :
                                               V4L2_MPEG_VIDEO_BITRATE_MODE_CBR)});
        controls.push_back(
                {.id = V4L2_CID_MPEG_VIDEO_BITRATE, .value = static_cast<int32_t>(mBitrate)});
    }
    if (mKeyframeRequested) {
        controls.push_back({.id = V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, .value = 1});
    }
    if (!controls.empty() && !setControls(&controls)) {
        ALOGE("VIDIOC_S_EXT_CTRLS failed: %s", strerror(errno));
        return false;
    }
    mBitratePending = false;
    mKeyframeRequested = false;

    if (mFrameratePending) {
        // The frame interval is what the rate control gives a frame.
        v4l2_streamparm parameter{};
        parameter.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        parameter.parm.output.timeperframe.numerator = 1;
        parameter.parm.output.timeperframe.denominator = mFramerate;
        if (!ioctlRetry(mDeviceFd, VIDIOC_S_PARM, &parameter)) {
            ALOGE("VIDIOC_S_PARM failed: %s", strerror(errno));
            return false;
        }
        mFrameratePending = false;
    }

    return true;
}

ssize_t RkvencEncoder::takeSourceBuffer(int fd) {
    struct stat status;
    ssize_t any = -1;

    if (fstat(fd, &status)) {
        status.st_ino = 0;
    }
    for (size_t i = 0; i < mSourceBuffers.size(); i++) {
        if (!mSourceBuffers[i]) {
            continue;
        }
        if (status.st_ino && mSourceOwners[i] == status.st_ino) {
            return i;
        }
        if (any < 0 && !mSourceOwners[i]) {
            any = i;
        }
    }
    if (any >= 0) {
        return any;
    }
    for (size_t i = 0; i < mSourceBuffers.size(); i++) {
        if (mSourceBuffers[i]) {
            return i;
        }
    }
    return -1;
}

bool RkvencEncoder::queueNext(std::unique_lock<std::mutex>* lock) {
    // The first frame that is not in the device yet.
    Frame* frame = nullptr;
    bool inDevice = false;
    for (const auto& candidate : mFrames) {
        if (candidate->sourceBuffer >= 0) {
            inDevice = true;
        } else if (!frame) {
            frame = candidate.get();
        }
    }
    if (!frame) {
        return false;
    }
    if (mDeviceFd < 0 && !openDevice()) {
        fail("opening the device");
        return false;
    }
    if (std::none_of(mStreamBuffers.begin(), mStreamBuffers.end(),
                     [](const StreamBuffer& buffer) { return buffer.free; })) {
        // The bit streams of finished frames are being copied out.
        return false;
    }

    // The frame is read once its fence has fired.
    ::C2Fence fence = mInputFenceCb.Run(frame->index);
    if (fence.valid() && !fence.ready()) {
        lock->unlock();
        c2_status_t status = fence.wait(kFenceTimeoutNs);
        lock->lock();
        if (status != C2_OK) {
            ALOGW("The fence of frame %" PRIu64 " did not fire (%d)", frame->index, status);
        }
    }

    // Before the first frame, and again after a flush, the source buffers
    // are made for the format of the frame.
    if (mSourceBuffers.empty() && !prepareSource(*frame->input)) {
        fail("the format of the source");
        return false;
    }
    const std::vector<int>& fds = frame->input->fds();
    if (fds.empty()) {
        fail("a frame without a dmabuf");
        return false;
    }
    // The queue keeps the dmabuf; the descriptor is ours to close.
    int fd = TEMP_FAILURE_RETRY(dup(fds[0]));
    if (fd < 0) {
        fail("the dmabuf of a frame");
        return false;
    }
    struct stat status;
    ino_t owner = fstat(fd, &status) ? 0 : status.st_ino;
    ssize_t sourceIndex = takeSourceBuffer(fd);
    if (sourceIndex < 0) {
        // There can be fewer source buffers than bit stream buffers.
        close(fd);
        return false;
    }
    if (!applySettings()) {
        close(fd);
        fail("the settings");
        return false;
    }

    if (!mStreaming) {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        bool started = ioctlRetry(mDeviceFd, VIDIOC_STREAMON, &type);
        if (started) {
            type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            started = ioctlRetry(mDeviceFd, VIDIOC_STREAMON, &type);
        }
        if (!started) {
            ALOGE("VIDIOC_STREAMON failed: %s", strerror(errno));
            fail("starting the queues");
            return false;
        }
        mStreaming = true;
    }

    // The source: its dmabuf imported, with the offset of each plane in it.
    // The first plane's descriptor is made already.
    v4l2_buffer sourceBuffer{};
    v4l2_plane sourcePlanes[RkvencEncoder::kMaxPlanes]{};
    sourceBuffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    sourceBuffer.memory = V4L2_MEMORY_DMABUF;
    sourceBuffer.index = sourceIndex;
    sourceBuffer.flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
    sourceBuffer.timestamp.tv_sec = frame->timestamp / 1000000;
    sourceBuffer.timestamp.tv_usec = frame->timestamp % 1000000;
    sourceBuffer.length = mSourcePlanes;
    sourceBuffer.m.planes = sourcePlanes;
    // A plane that starts at offset 0 after the first one lives in the next
    // dmabuf of the buffer.
    unsigned int fdIndex = 0;
    for (unsigned int i = 0; i < mSourcePlanes; i++) {
        if (i > 0 && frame->input->planes()[i].mOffset == 0) {
            fdIndex++;
        }
        int planeFd = i == 0 ? fd
                             : fdIndex < fds.size() ? TEMP_FAILURE_RETRY(dup(fds[fdIndex])) : -1;
        off_t size = planeFd < 0 ? -1 : lseek(planeFd, 0, SEEK_END);
        sourcePlanes[i].m.fd = planeFd;
        sourcePlanes[i].length = size > 0 ? static_cast<uint32_t>(size) : 0;
        sourcePlanes[i].data_offset = static_cast<uint32_t>(frame->input->planes()[i].mOffset);
        sourcePlanes[i].bytesused = sourcePlanes[i].data_offset + mSourcePlaneSize[i];
    }
    bool queued = ioctlRetry(mDeviceFd, VIDIOC_QBUF, &sourceBuffer);
    for (unsigned int i = 0; i < mSourcePlanes; i++) {
        if (sourcePlanes[i].m.fd >= 0) {
            close(sourcePlanes[i].m.fd);
        }
    }
    if (!queued) {
        ALOGE("VIDIOC_QBUF of the source failed: %s", strerror(errno));
        fail("queueing the source");
        return false;
    }

    auto stream = std::find_if(mStreamBuffers.begin(), mStreamBuffers.end(),
                               [](const StreamBuffer& buffer) { return buffer.free; });
    ALOG_ASSERT(stream != mStreamBuffers.end());
    v4l2_buffer streamBuffer{};
    v4l2_plane streamPlane{};
    streamBuffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    streamBuffer.memory = V4L2_MEMORY_MMAP;
    streamBuffer.index = stream - mStreamBuffers.begin();
    streamBuffer.flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
    streamBuffer.timestamp = sourceBuffer.timestamp;
    streamBuffer.length = 1;
    streamBuffer.m.planes = &streamPlane;
    if (!ioctlRetry(mDeviceFd, VIDIOC_QBUF, &streamBuffer)) {
        ALOGE("VIDIOC_QBUF of the bit stream failed: %s", strerror(errno));
        fail("queueing the bit stream");
        return false;
    }

    mSourceBuffers[sourceIndex] = false;
    mSourceOwners[sourceIndex] = owner;
    stream->free = false;
    frame->sourceBuffer = sourceBuffer.index;
    frame->streamBuffer = streamBuffer.index;
    if (!inDevice) {
        mFrameStart = std::chrono::steady_clock::now();
    }

    return true;
}

bool RkvencEncoder::dequeueFinished(std::unique_lock<std::mutex>* /*lock*/) {
    for (;;) {
        v4l2_buffer buffer{};
        v4l2_plane planes[RkvencEncoder::kMaxPlanes]{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        buffer.memory = V4L2_MEMORY_DMABUF;
        buffer.length = mSourcePlanes;
        buffer.m.planes = planes;
        if (!ioctlRetry(mDeviceFd, VIDIOC_DQBUF, &buffer)) {
            if (errno != EAGAIN) {
                fail("dequeuing the source");
                return false;
            }
            break;
        }
        ALOG_ASSERT(buffer.index < mSourceBuffers.size());
        mSourceBuffers[buffer.index] = true;
        for (const auto& frame : mFrames) {
            if (frame->sourceBuffer == static_cast<int>(buffer.index)) {
                // The core is done with the frame.
                frame->sourceDone = true;
                frame->input.reset();
            }
        }
    }

    for (;;) {
        v4l2_buffer buffer{};
        v4l2_plane plane{};
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        buffer.memory = V4L2_MEMORY_MMAP;
        buffer.length = 1;
        buffer.m.planes = &plane;
        if (!ioctlRetry(mDeviceFd, VIDIOC_DQBUF, &buffer)) {
            if (errno != EAGAIN) {
                fail("dequeuing the bit stream");
                return false;
            }
            break;
        }
        if (buffer.flags & V4L2_BUF_FLAG_ERROR) {
            fail("the device could not encode a frame");
            return false;
        }
        for (auto& frame : mFrames) {
            if (frame->streamBuffer == static_cast<int>(buffer.index)) {
                frame->streamDone = true;
                frame->streamSize = plane.bytesused;
                frame->keyframe = buffer.flags & V4L2_BUF_FLAG_KEYFRAME;
            }
        }
    }

    // A frame the device is done with goes out. Its bit stream buffer stays
    // taken until the copy on the task runner is done.
    for (auto it = mFrames.begin(); it != mFrames.end();) {
        Frame& frame = **it;
        if (frame.sourceDone && frame.streamDone) {
            mTaskRunner->PostTask(
                    FROM_HERE,
                    ::base::BindOnce(&RkvencEncoder::outputFrame, mWeakThis, mGeneration, frame.index,
                                     frame.timestamp, frame.streamBuffer, frame.streamSize,
                                     frame.keyframe));
            it = mFrames.erase(it);
        } else {
            ++it;
        }
    }

    return true;
}

void RkvencEncoder::outputFrame(uint32_t generation, uint64_t index, int64_t timestamp,
                              int streamBuffer, size_t size, bool keyframe) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    // A flush may have dropped the frame in the meantime: its buffer was
    // given out again then, by the device thread.
    if (generation != mGeneration) {
        return;
    }

    std::unique_ptr<android::BitstreamBuffer> buffer;
    mFetchOutputBufferCb.Run(std::max(size, kMinStreamBufferSize), &buffer);
    bool copied = false;
    if (buffer) {
        void* data = nullptr;
        {
            std::lock_guard<std::mutex> lock(mLock);
            data = mStreamBuffers[streamBuffer].data;
        }
        {
            // The mapping lasts as long as the view.
            C2WriteView view = buffer->dmabuf->map().get();
            if (view.error() == C2_OK && buffer->offset + size <= view.capacity() && data) {
                memcpy(view.data() + buffer->offset, data, size);
                copied = true;
            }
        }
        if (!copied) {
            ALOGE("The bit stream of a frame (%zu bytes) does not go into its buffer", size);
            buffer.reset();
        }
    } else {
        ALOGE("No buffer for the bit stream of a frame");
    }

    {
        std::lock_guard<std::mutex> lock(mLock);
        mStreamBuffers[streamBuffer].free = true;
    }
    mWork.notify_one();

    if (buffer) {
        ALOGV("frame %" PRIu64 ": %zu bytes%s", index, size, keyframe ? ", key frame" : "");
        mInputBufferDoneCb.Run(index);
        mOutputBufferDoneCb.Run(size, timestamp, keyframe, std::move(buffer));
    }
}

void RkvencEncoder::drainDone(uint32_t generation) {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    if (generation == mGeneration) {
        mDrainDoneCb.Run(true);
    }
}

void RkvencEncoder::fail(const char* what) {
    if (mFailed) {
        return;
    }
    ALOGE("The encoder cannot go on: %s", what);
    mFailed = true;
    dropFrames();
    mTaskRunner->PostTask(FROM_HERE, ::base::BindOnce(&RkvencEncoder::reportError, mWeakThis));
}

void RkvencEncoder::reportError() {
    ALOG_ASSERT(mTaskRunner->RunsTasksInCurrentSequence());
    mErrorCb.Run();
}

void RkvencEncoder::dropFrames() {
    if (mStreaming) {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        ioctlRetry(mDeviceFd, VIDIOC_STREAMOFF, &type);
        type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        ioctlRetry(mDeviceFd, VIDIOC_STREAMOFF, &type);
        mStreaming = false;
    }
    mFrames.clear();
    for (StreamBuffer& buffer : mStreamBuffers) {
        buffer.free = true;
    }
    // The imports go with the source buffers, which gives the surfaces
    // their buffers back.
    if (!mSourceBuffers.empty()) {
        v4l2_requestbuffers request{};
        request.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        request.memory = V4L2_MEMORY_DMABUF;
        ioctlRetry(mDeviceFd, VIDIOC_REQBUFS, &request);
        mSourceBuffers.clear();
        mSourceOwners.clear();
    }
    mDraining = false;
}

bool RkvencEncoder::idle() const {
    if (!mFrames.empty()) {
        return false;
    }
    return std::all_of(mStreamBuffers.begin(), mStreamBuffers.end(),
                       [](const StreamBuffer& buffer) { return buffer.free; });
}

void RkvencEncoder::closeDevice() {
    dropFrames();
    for (StreamBuffer& buffer : mStreamBuffers) {
        if (buffer.data) {
            munmap(buffer.data, buffer.size);
            buffer.data = nullptr;
        }
    }
    mStreamBuffers.clear();
    if (mDeviceFd >= 0) {
        close(mDeviceFd);
        mDeviceFd = -1;
    }
}

}  // namespace android::hardware::rockchip::media
