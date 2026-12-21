#pragma once

#include <linux/v4l2-controls.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "HevcParser.h"

namespace android::hardware::rockchip::media {

// The decoded picture buffer of a stream of frame pictures (8.3): the
// picture order count of each picture, and the pictures marked "used for
// short-term reference" or "used for long-term reference".
// A picture lives in a buffer slot the caller provides; a slot stays occupied
// while its picture is a reference.
class HevcDpb {
  public:
    enum class Prepare {
        // The picture is decoded.
        kOk,
        // The picture is not decoded and not shown, and the stream goes on:
        // a picture whose output flag is off, or a leading picture (RASL) of
        // an intra random access picture whose references were dropped.
        kSkip,
        // The stream cannot be decoded from here: the decoder waits for the
        // next intra random access picture.
        kError,
    };

    void reset();

    // The most references kept, by what the driver has buffers for.
    void setMaxReferences(size_t count) {
        mMaxReferences = std::min(count, size_t{V4L2_HEVC_DPB_ENTRIES_NUM_MAX});
    }

    // Prepares the decode of the picture whose first slice segment header is
    // |slice|, decoded into |slot| (identified to the kernel by |timestamp|):
    // computes its picture order count, fills |decodeParams| with the
    // reference pictures of the buffer and the sets the picture refers to,
    // then marks the buffer for after the decoding; the slots of the pictures
    // that stop being references are appended to |freedSlots|.
    Prepare preparePicture(const HevcSps& sps, const HevcSliceHeader& slice, int32_t slot,
                           uint64_t timestamp, v4l2_ctrl_hevc_decode_params* decodeParams,
                           std::vector<int32_t>* freedSlots);

    bool isReference(int32_t slot) const;
    // The picture order count of the current picture.
    int32_t currentPicOrderCnt() const { return mCurrentPicOrderCnt; }
    // The pictures held for output that precede the current one are output
    // first: an intra random access picture whose leading pictures are
    // dropped (NoRaslOutputFlag).
    bool currentNoRaslOutput() const { return mNoRaslOutputFlag; }

  private:
    struct Picture {
        int32_t picOrderCnt = 0;
        int32_t slot = -1;
        uint64_t timestamp = 0;
        bool longTerm = false;
    };

    int32_t computePicOrderCnt(const HevcSps& sps, const HevcSliceHeader& slice,
                               bool noRaslOutput);
    void dropReferences(std::vector<int32_t>* freedSlots);

    std::vector<Picture> mReferences;
    size_t mMaxReferences = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;
    // State carried between pictures (8.3.1), for the base temporal layer.
    bool mHavePrevious = false;
    uint32_t mPreviousPicOrderCntMsb = 0;
    uint32_t mPreviousPicOrderCntLsb = 0;
    // The first picture after a reset, and the leading pictures of the intra
    // random access picture before.
    bool mFirstPicture = true;
    bool mDroppingLeadingPictures = false;
    int32_t mCurrentPicOrderCnt = 0;
    bool mNoRaslOutputFlag = false;
};

}  // namespace android::hardware::rockchip::media
