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

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <sys/types.h>

#include <linux/v4l2-controls.h>
#include <linux/videodev2.h>

#include <C2Buffer.h>
#include <C2Config.h>
#include <base/callback.h>
#include <base/memory/weak_ptr.h>
#include <base/sequenced_task_runner.h>
#include <ui/Size.h>

#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/VideoEncoder.h>

namespace android::hardware::rockchip::media {

// The fence of the input frame |index|, taken by the encoder before the core
// reads the frame; a fence that already fired when there is none.
using InputFenceCB = ::base::RepeatingCallback<::C2Fence(uint64_t index)>;

// The encoder of VEPU580, H.264 or H.265, through the memory-to-memory V4L2
// device of its driver ("Rockchip RK3588 video encoder").
//
// The source pictures arrive as dmabufs and are imported; the bit stream is
// written into buffers of the driver and copied from there into the buffers
// of the block pool, on the task runner. The device is driven by a thread of
// its own, so that the task runner of the component stays free while the
// core encodes; every callback of the VideoEncoder interface runs on the
// task runner.
//
// The device takes the format of the first frame, which is the one the
// input surface is allocated in: 8 bit RGB, in any of the four byte orders,
// which the core converts itself; NV12 and NV21 are taken as well. The
// VideoPixelFormat names are byte orders here (RGBA is R, G, B, A in
// memory).
class RkvencEncoder : public android::VideoEncoder {
  public:
    // |codec| the standard, H264 or HEVC; |keyFramePeriod| in frames,
    // |framerate| in frames a second; |level| a V4L2_MPEG_VIDEO_H264_LEVEL_*
    // or V4L2_MPEG_VIDEO_HEVC_LEVEL_* the stream declares at least.
    static std::unique_ptr<android::VideoEncoder> create(
            VideoCodec codec, const ui::Size& visibleSize, uint32_t keyFramePeriod,
            uint32_t framerate,
            int32_t level, C2Config::bitrate_mode_t bitrateMode, uint32_t bitrate,
            android::VideoEncoder::FetchOutputBufferCB fetchOutputBufferCb,
            android::VideoEncoder::InputBufferDoneCB inputBufferDoneCb,
            android::VideoEncoder::OutputBufferDoneCB outputBufferDoneCb,
            android::VideoEncoder::DrainDoneCB drainDoneCb, android::VideoEncoder::ErrorCB errorCb,
            InputFenceCB inputFenceCb, scoped_refptr<::base::SequencedTaskRunner> taskRunner);
    ~RkvencEncoder() override;

    bool encode(std::unique_ptr<InputFrame> buffer) override;
    void drain() override;
    void flush() override;

    bool setBitrate(uint32_t bitrate) override;
    // The core has no peak bit rate: the mode alone decides.
    bool setPeakBitrate(uint32_t peakBitrate) override;
    bool setFramerate(uint32_t framerate) override;
    void requestKeyframe() override;

    VideoPixelFormat inputFormat() const override { return VideoPixelFormat::RGBA; }
    const ui::Size& visibleSize() const override { return mVisibleSize; }
    // The core pads to macroblocks itself.
    const ui::Size& codedSize() const override { return mVisibleSize; }

  private:
    // One bit stream buffer of the device (CAPTURE queue).
    struct StreamBuffer {
        void* data = nullptr;
        size_t size = 0;
        bool free = true;
    };

    // A frame between encode() and its callbacks.
    struct Frame {
        std::unique_ptr<InputFrame> input;
        uint64_t index = 0;
        int64_t timestamp = 0;
        int sourceBuffer = -1;    // the device buffer importing the source, once queued
        int streamBuffer = -1;    // the one receiving the bit stream
        bool sourceDone = false;  // the core is done reading the source
        bool streamDone = false;  // the bit stream is in the buffer
        size_t streamSize = 0;
        bool keyframe = false;
    };

    RkvencEncoder(VideoCodec codec, const ui::Size& visibleSize, uint32_t keyFramePeriod,
                  int32_t level,
                android::VideoEncoder::FetchOutputBufferCB fetchOutputBufferCb,
                android::VideoEncoder::InputBufferDoneCB inputBufferDoneCb,
                android::VideoEncoder::OutputBufferDoneCB outputBufferDoneCb,
                android::VideoEncoder::DrainDoneCB drainDoneCb,
                android::VideoEncoder::ErrorCB errorCb, InputFenceCB inputFenceCb,
                scoped_refptr<::base::SequencedTaskRunner> taskRunner);

    // The thread of the device.
    void deviceLoop();
    // Opens the device and sets it up for the first frame; the source
    // buffers come from prepareSource().
    bool openDevice();
    // Sets the source format, the one of |frame|, and asks for the source
    // buffers: before the first frame and again after a flush.
    bool prepareSource(const InputFrame& frame);
    bool setControls(std::vector<v4l2_ext_control>* controls);
    // Sets the bit rate, frame rate and key frame request that changed
    // since the last frame. |lock| is held.
    bool applySettings();
    // Queues the first frame that is not in the device yet, once its fence
    // has fired and a bit stream buffer is free; starts streaming before
    // the first one. |lock| is held.
    bool queueNext(std::unique_lock<std::mutex>* lock);
    // A free source buffer for the dmabuf |fd| names: the one that holds
    // it already, else one that holds nothing, else any. |lock| is held.
    ssize_t takeSourceBuffer(int fd);
    // Dequeues the buffers the device is done with and hands the frames
    // that are complete on. |lock| is held.
    bool dequeueFinished(std::unique_lock<std::mutex>* lock);
    // The task runner: the bit stream of a frame goes into a buffer of the
    // block pool and the callbacks run. |generation| is the flush the frame
    // belongs to.
    void outputFrame(uint32_t generation, uint64_t index, int64_t timestamp, int streamBuffer,
                     size_t size, bool keyframe);
    // The task runner: every frame before the drain is out.
    void drainDone(uint32_t generation);
    // The task runner: the component is told.
    void reportError();
    // Nothing can be encoded any more: the device stops, the frames left
    // are dropped and the component is told.
    void fail(const char* what);
    // Stops streaming and forgets every frame. |lock| is held.
    void dropFrames();
    // Whether no frame is in the device and no bit stream waits to go out.
    bool idle() const;
    // At the end of the device thread: everything the device holds goes.
    void closeDevice();

    static constexpr size_t kMaxPlanes = 2;

    const VideoCodec mCodec;
    const ui::Size mVisibleSize;
    const int32_t mLevel;
    android::VideoEncoder::FetchOutputBufferCB mFetchOutputBufferCb;
    android::VideoEncoder::InputBufferDoneCB mInputBufferDoneCb;
    android::VideoEncoder::OutputBufferDoneCB mOutputBufferDoneCb;
    android::VideoEncoder::DrainDoneCB mDrainDoneCb;
    android::VideoEncoder::ErrorCB mErrorCb;
    InputFenceCB mInputFenceCb;
    scoped_refptr<::base::SequencedTaskRunner> mTaskRunner;

    // Everything below is under mLock. The settings are what the interface
    // wants; the pending ones are not on the device yet.
    const uint32_t mKeyFramePeriod;
    uint32_t mFramerate;
    bool mFrameratePending = true;
    C2Config::bitrate_mode_t mBitrateMode;
    uint32_t mBitrate;
    bool mBitratePending = true;
    bool mKeyframeRequested = false;

    std::mutex mLock;
    std::condition_variable mWork;      // a frame to queue, a flush, the end
    std::condition_variable mFlushed;
    std::deque<std::unique_ptr<Frame>> mFrames;
    // The source buffers (OUTPUT queue) take imports; a free one is true.
    // Each keeps the dmabuf it imported last, by inode: a frame whose
    // dmabuf is already imported into a buffer goes into that one, and the
    // queue has nothing to map.
    std::vector<bool> mSourceBuffers;
    std::vector<ino_t> mSourceOwners;
    std::vector<StreamBuffer> mStreamBuffers;
    unsigned int mSourcePlanes = 0;
    size_t mSourcePlaneSize[2] = {};
    bool mStreaming = false;
    bool mDraining = false;
    bool mFlush = false;
    bool mExit = false;
    bool mFailed = false;
    std::chrono::steady_clock::time_point mFrameStart;

    int mDeviceFd = -1;
    std::thread mDeviceThread;

    // Counts the flushes: a frame of an earlier one reports to nobody.
    uint32_t mGeneration = 0;

    ::base::WeakPtrFactory<RkvencEncoder> mWeakThisFactory{this};
    ::base::WeakPtr<RkvencEncoder> mWeakThis;
};

}  // namespace android::hardware::rockchip::media
