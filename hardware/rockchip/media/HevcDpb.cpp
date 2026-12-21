// SPDX-License-Identifier: Apache-2.0
//
// Copyright (C) 2026 The LineageOS Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#define LOG_TAG "HevcDpb"

#include "HevcDpb.h"


namespace android::hardware::rockchip::media {

void HevcDpb::reset() {
    mReferences.clear();
    mHavePrevious = false;
    mFirstPicture = true;
    mDroppingLeadingPictures = false;
}

bool HevcDpb::isReference(int32_t slot) const {
    for (const Picture& picture : mReferences) {
        if (picture.slot == slot) {
            return true;
        }
    }
    return false;
}

void HevcDpb::dropReferences(std::vector<int32_t>* freedSlots) {
    for (const Picture& picture : mReferences) {
        freedSlots->push_back(picture.slot);
    }
    mReferences.clear();
}

// 8.3.1: the picture order count of the picture. The count of a picture of a
// temporal layer above the base is the previous base layer count plus one,
// unless it is a leading picture, which counts like the base layer does.
int32_t HevcDpb::computePicOrderCnt(const HevcSps& sps, const HevcSliceHeader& slice,
                                    bool noRaslOutput) {
    const uint32_t maxLsb = 1u << sps.log2MaxPicOrderCntLsb;
    const bool irap = slice.isIrap();
    if (slice.isIdr()) {
        mPreviousPicOrderCntMsb = 0;
        mPreviousPicOrderCntLsb = 0;
        mHavePrevious = true;
        return slice.picOrderCntLsb;  // 0
    }
    if (noRaslOutput) {
        // The leading pictures that would have set the previous counts were
        // not decoded.
        mPreviousPicOrderCntMsb = 0;
        mPreviousPicOrderCntLsb = 0;
        mHavePrevious = true;
    }
    const uint32_t temporalId = slice.nuhTemporalIdPlus1 - 1;
    if (temporalId > 0 && !slice.isRasl() && slice.nalUnitType != kHevcRadlN &&
        slice.nalUnitType != kHevcRadlR && mHavePrevious) {
        return static_cast<int32_t>(mPreviousPicOrderCntMsb + mPreviousPicOrderCntLsb) + 1;
    }
    const uint32_t lsb = slice.picOrderCntLsb;
    uint32_t msb;
    if (!mHavePrevious) {
        msb = 0;
    } else if (lsb < mPreviousPicOrderCntLsb &&
               mPreviousPicOrderCntLsb - lsb >= maxLsb / 2) {
        msb = mPreviousPicOrderCntMsb + maxLsb;
    } else if (lsb > mPreviousPicOrderCntLsb && lsb - mPreviousPicOrderCntLsb > maxLsb / 2) {
        msb = mPreviousPicOrderCntMsb - maxLsb;
    } else {
        msb = mPreviousPicOrderCntMsb;
    }
    mPreviousPicOrderCntMsb = msb;
    mPreviousPicOrderCntLsb = lsb;
    mHavePrevious = true;
    return static_cast<int32_t>(msb) + static_cast<int32_t>(lsb);
}

HevcDpb::Prepare HevcDpb::preparePicture(const HevcSps& sps, const HevcSliceHeader& slice,
                                         int32_t slot, uint64_t timestamp,
                                         v4l2_ctrl_hevc_decode_params* decodeParams,
                                         std::vector<int32_t>* freedSlots) {
    const bool irap = slice.isIrap();
    if (!irap && mFirstPicture) {
        // No reference to start from.
        return Prepare::kError;
    }
    // NoRaslOutputFlag: the first picture in decoding order is an IRAP one.
    mNoRaslOutputFlag = irap && (slice.isIdr() || mFirstPicture);
    mFirstPicture = false;
    if (irap) {
        mDroppingLeadingPictures = mNoRaslOutputFlag && !slice.isIdr();
    } else if (slice.isRasl()) {
        if (mDroppingLeadingPictures) {
            return Prepare::kSkip;
        }
    } else {
        mDroppingLeadingPictures = false;
    }
    if (!slice.picOutputFlag && !slice.isReference()) {
        return Prepare::kSkip;
    }

    const int32_t poc = computePicOrderCnt(sps, slice, mNoRaslOutputFlag);
    mCurrentPicOrderCnt = poc;

    // The reference picture sets of the picture (8.3.2).
    HevcStRps set;
    if (!deriveSliceRps(sps, slice, &set)) {
        return Prepare::kError;
    }
    const uint32_t maxLsb = 1u << sps.log2MaxPicOrderCntLsb;
    int32_t pocLt[kHevcMaxRefPics];
    uint32_t cycle = 0;
    for (uint32_t i = 0; i < slice.numLongTerm; i++) {
        const HevcSliceHeader::LongTerm& lt = slice.longTerm[i];
        if (lt.deltaPocMsbPresentFlag) {
            cycle = (i == 0) ? lt.deltaPocMsbCycleLt + 1 : cycle + lt.deltaPocMsbCycleLt + 1;
        } else if (i == 0) {
            cycle = 0;
        }
        pocLt[i] = static_cast<int32_t>(cycle * maxLsb) + lt.pocLsbLt;
    }
    bool missing = false;
    auto has = [&](int32_t wanted, bool longTerm) {
        for (const Picture& picture : mReferences) {
            if (picture.picOrderCnt == wanted && picture.longTerm == longTerm) {
                return true;
            }
        }
        return false;
    };
    // The pictures the current one refers to: before and after it in output
    // order, short term, and long term.
    uint32_t before[V4L2_HEVC_DPB_ENTRIES_NUM_MAX], after[V4L2_HEVC_DPB_ENTRIES_NUM_MAX];
    uint32_t numStCurrBefore = 0, numStCurrAfter = 0, numLtCurr = 0;
    for (uint32_t i = 0; i < set.numNegativePics; i++) {
        if (!set.usedByCurrPicS0[i]) continue;
        const int32_t wanted = poc + set.deltaPocS0[i];
        missing |= !has(wanted, false);
        if (numStCurrBefore < V4L2_HEVC_DPB_ENTRIES_NUM_MAX) {
            before[numStCurrBefore++] = static_cast<uint32_t>(wanted);
        }
    }
    for (uint32_t i = 0; i < set.numPositivePics; i++) {
        if (!set.usedByCurrPicS1[i]) continue;
        const int32_t wanted = poc + set.deltaPocS1[i];
        missing |= !has(wanted, false);
        if (numStCurrAfter < V4L2_HEVC_DPB_ENTRIES_NUM_MAX) {
            after[numStCurrAfter++] = static_cast<uint32_t>(wanted);
        }
    }
    uint32_t numLt = 0;
    uint8_t ltCurr[V4L2_HEVC_DPB_ENTRIES_NUM_MAX] = {};
    for (uint32_t i = 0; i < slice.numLongTerm; i++) {
        if (!slice.longTerm[i].usedByCurrPicLt) continue;
        missing |= !has(pocLt[i], true);
        if (numLtCurr < V4L2_HEVC_DPB_ENTRIES_NUM_MAX) {
            ltCurr[numLtCurr++] = static_cast<uint8_t>(pocLt[i]);
        }
        numLt++;
    }
    // A missing reference picture: the decoder waits for an intra picture.
    if (missing) return Prepare::kError;

    // The driver: every picture in the buffer that is a reference, and the
    // sets the current picture refers to.
    *decodeParams = v4l2_ctrl_hevc_decode_params{};
    decodeParams->pic_order_cnt_val = poc;
    for (const Picture& picture : mReferences) {
        if (decodeParams->num_active_dpb_entries >= V4L2_HEVC_DPB_ENTRIES_NUM_MAX) {
            break;
        }
        v4l2_hevc_dpb_entry& entry = decodeParams->dpb[decodeParams->num_active_dpb_entries++];
        entry.timestamp = picture.timestamp;
        entry.pic_order_cnt_val = picture.picOrderCnt;
        entry.flags = picture.longTerm ? V4L2_HEVC_DPB_ENTRY_LONG_TERM_REFERENCE : 0;
    }
    for (uint32_t i = 0; i < numStCurrBefore; i++) {
        decodeParams->poc_st_curr_before[i] = static_cast<uint8_t>(before[i]);
    }
    for (uint32_t i = 0; i < numStCurrAfter; i++) {
        decodeParams->poc_st_curr_after[i] = static_cast<uint8_t>(after[i]);
    }
    for (uint32_t i = 0; i < numLtCurr; i++) {
        decodeParams->poc_lt_curr[i] = ltCurr[i];
    }
    decodeParams->num_poc_st_curr_before = numStCurrBefore;
    decodeParams->num_poc_st_curr_after = numStCurrAfter;
    decodeParams->num_poc_lt_curr = numLtCurr;
    decodeParams->short_term_ref_pic_set_size = set.numDeltaPocs();
    decodeParams->long_term_ref_pic_set_size = numLt;
    if (irap) decodeParams->flags |= V4L2_HEVC_DECODE_PARAM_FLAG_IRAP_PIC;
    if (slice.isIdr()) decodeParams->flags |= V4L2_HEVC_DECODE_PARAM_FLAG_IDR_PIC;
    if (slice.noOutputOfPriorPics) {
        decodeParams->flags |= V4L2_HEVC_DECODE_PARAM_FLAG_NO_OUTPUT_OF_PRIOR;
    }

    // After the decoding (8.3.2): the pictures none of the sets names stop
    // being references, those the long term set names become long term
    // references, and the current picture joins, unless it is not kept.
    std::vector<Picture> kept;
    for (Picture& picture : mReferences) {
        bool wanted = false;
        if (picture.longTerm) {
            for (uint32_t i = 0; i < slice.numLongTerm && !wanted; i++) {
                wanted = pocLt[i] == picture.picOrderCnt;
            }
        } else {
            for (uint32_t i = 0; i < set.numNegativePics && !wanted; i++) {
                wanted = poc + set.deltaPocS0[i] == picture.picOrderCnt;
            }
            for (uint32_t i = 0; i < set.numPositivePics && !wanted; i++) {
                wanted = poc + set.deltaPocS1[i] == picture.picOrderCnt;
            }
        }
        if (wanted) {
            kept.push_back(picture);
        } else {
            freedSlots->push_back(picture.slot);
        }
    }
    for (uint32_t i = 0; i < slice.numLongTerm; i++) {
        for (Picture& picture : kept) {
            if (picture.picOrderCnt == pocLt[i]) {
                picture.longTerm = true;
            }
        }
    }
    mReferences = std::move(kept);
    if (slice.isReference()) {
        mReferences.push_back(Picture{poc, slot, timestamp, false});
    }
    // A stream that keeps more references than there are buffers loses the
    // oldest ones that the current picture does not refer to; a picture that
    // needs one of those is not decoded.
    size_t shortTerm = 0;
    for (const Picture& picture : mReferences) {
        shortTerm += !picture.longTerm;
    }
    const size_t limit = std::min<size_t>(sps.v4l2.sps_max_dec_pic_buffering_minus1 + 1,
                                          mMaxReferences);
    while (shortTerm > limit && mReferences.size() > 1) {
        Picture* oldest = nullptr;
        for (Picture& picture : mReferences) {
            if (picture.longTerm || picture.slot == slot) continue;
            if (oldest == nullptr || picture.picOrderCnt < oldest->picOrderCnt) {
                oldest = &picture;
            }
        }
        if (oldest == nullptr) {
            break;
        }
        bool referred = false;
        for (uint32_t i = 0; i < set.numNegativePics && !referred; i++) {
            referred = set.usedByCurrPicS0[i] && poc + set.deltaPocS0[i] == oldest->picOrderCnt;
        }
        for (uint32_t i = 0; i < set.numPositivePics && !referred; i++) {
            referred = set.usedByCurrPicS1[i] && poc + set.deltaPocS1[i] == oldest->picOrderCnt;
        }
        if (referred) {
            break;
        }
        freedSlots->push_back(oldest->slot);
        mReferences.erase(std::find_if(mReferences.begin(), mReferences.end(),
                                       [oldest](const Picture& picture) {
                                           return picture.slot == oldest->slot;
                                       }));
        shortTerm--;
    }
    return Prepare::kOk;
}

}  // namespace android::hardware::rockchip::media
