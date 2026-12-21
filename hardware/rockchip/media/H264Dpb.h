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

#include <algorithm>
#include <cstdint>
#include <vector>

#include "H264Parser.h"

namespace android::hardware::rockchip::media {

// The decoded picture buffer of a stream of frame pictures, 8.2 of the
// specification: the picture order count of each picture, and the pictures
// marked "used for reference" with their marking (sliding window or memory
// management control operations).
// A picture lives in a buffer slot the caller provides; a slot stays occupied
// while its picture is a reference.
class H264Dpb {
  public:
    // Supplies a free buffer slot for a picture the stream infers (gaps in
    // frame_num), with the timestamp identifying it to the kernel; returns
    // false when there is none.
    using AcquireSlot = bool (*)(void* context, int32_t* slot, uint64_t* timestamp);

    void reset();

    // The most references kept: the sliding window of a stream that allows
    // more drops its oldest ones at this count instead.
    void setMaxReferences(size_t count) {
        mMaxReferences = std::min(count, size_t{V4L2_H264_NUM_DPB_ENTRIES});
    }

    // Prepares the decode of the picture whose first slice header is |sh|,
    // decoded into |slot| (identified to the kernel by |timestamp|): computes
    // its picture order count, fills the reference list of |decodeParams|
    // with the pictures that are references before it, then marks the buffer
    // for after its decoding. Slots of pictures that stop being references
    // are appended to |freedSlots|. Returns false for a picture the decoder
    // cannot handle or when the stream is inconsistent.
    bool preparePicture(const H264Sps& sps, const H264SliceHeader& sh, int32_t slot,
                        uint64_t timestamp, AcquireSlot acquireSlot, void* acquireContext,
                        v4l2_ctrl_h264_decode_params* decodeParams,
                        std::vector<int32_t>* freedSlots);

    bool isReference(int32_t slot) const;
    // Picture order count of the current picture, for the output timestamps.
    int32_t currentPicOrderCnt() const { return mCurrentPicOrderCnt; }

  private:
    struct Reference {
        bool longTerm = false;
        uint32_t longTermFrameIdx = 0;
        uint32_t frameNum = 0;
        int32_t topFieldOrderCnt = 0;
        int32_t bottomFieldOrderCnt = 0;
        int32_t slot = -1;
        uint64_t timestamp = 0;
    };

    bool computePicOrderCnt(const H264Sps& sps, const H264SliceHeader& sh, int32_t* top,
                            int32_t* bottom, int32_t* picOrderCntMsb, int32_t* frameNumOffset);
    void markShortTermUnusedByPicNum(const H264Sps& sps, uint32_t frameNum,
                                     std::vector<int32_t>* freedSlots);
    void markLongTermUnusedByIdx(uint32_t idx, std::vector<int32_t>* freedSlots);
    void insertSlidingWindow(const H264Sps& sps, uint32_t frameNum, std::vector<int32_t>* freedSlots);
    void addReference(bool longTerm, uint32_t longTermFrameIdx, uint32_t frameNum, int32_t top,
                      int32_t bottom, int32_t slot, uint64_t timestamp);

    std::vector<Reference> mReferences;
    size_t mMaxReferences = V4L2_H264_NUM_DPB_ENTRIES;
    // State carried between pictures, updated by reference pictures only.
    bool mHavePrev = false;
    uint32_t mPrevFrameNum = 0;
    // How far past the wraps of frame_num the count of type 2 has come.
    uint32_t mFrameNumWrapOffset = 0;
    int32_t mPrevPicOrderCntMsb = 0;
    uint32_t mPrevPicOrderCntLsb = 0;
    bool mHaveLongTermIdxLimit = false;
    uint32_t mMaxLongTermFrameIdx = 0;
    int32_t mCurrentPicOrderCnt = 0;
};

}  // namespace android::hardware::rockchip::media
