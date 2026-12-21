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

#include "H264Dpb.h"

#include <algorithm>

namespace android::hardware::rockchip::media {

void H264Dpb::reset() {
    mReferences.clear();
    mHavePrev = false;
    mPrevFrameNum = 0;
    mFrameNumWrapOffset = 0;
    mPrevPicOrderCntMsb = 0;
    mPrevPicOrderCntLsb = 0;
    mHaveLongTermIdxLimit = false;
    mMaxLongTermFrameIdx = 0;
    mCurrentPicOrderCnt = 0;
}

// 8.2.1 for frame pictures. Also yields the picture order count most
// significant part and the frame number offset, which the state after the
// picture needs.
bool H264Dpb::computePicOrderCnt(const H264Sps& sps, const H264SliceHeader& sh, int32_t* top,
                                  int32_t* bottom, int32_t* picOrderCntMsb,
                                  int32_t* frameNumOffset) {
    const bool idr = sh.nalUnitType == kNalSliceIdr;
    const uint32_t maxFrameNum = 1u << sps.log2MaxFrameNum;
    const uint32_t maxPocLsb = 1u << sps.log2MaxPicOrderCntLsb;
    const uint32_t prevFrameNum = mHavePrev ? mPrevFrameNum : 0;

    *frameNumOffset = 0;
    if (!idr && (sps.v4l2.flags & V4L2_H264_SPS_FLAG_GAPS_IN_FRAME_NUM_VALUE_ALLOWED) &&
        sh.frameNum != prevFrameNum && sh.frameNum != (prevFrameNum + 1) % maxFrameNum) {
        *frameNumOffset = 2 * maxFrameNum;
    }

    switch (sps.v4l2.pic_order_cnt_type) {
        case 0: {
            int32_t msb = 0;
            if (!idr && mHavePrev) {
                const int32_t prevMsb = mPrevPicOrderCntMsb;
                const uint32_t prevLsb = mPrevPicOrderCntLsb;
                if (sh.picOrderCntLsb < prevLsb && prevLsb - sh.picOrderCntLsb >= maxPocLsb / 2) {
                    msb = prevMsb + maxPocLsb;
                } else if (sh.picOrderCntLsb > prevLsb &&
                           sh.picOrderCntLsb - prevLsb > maxPocLsb / 2) {
                    msb = prevMsb - maxPocLsb;
                } else {
                    msb = prevMsb;
                }
            }
            *picOrderCntMsb = msb;
            *top = msb + sh.picOrderCntLsb;
            *bottom = *top + sh.deltaPicOrderCntBottom;
            break;
        }
        case 1: {
            int32_t absFrameNum;
            if (idr || sh.frameNum == prevFrameNum) {
                // A non-reference picture reusing the previous frame_num.
                absFrameNum = 0;
            } else {
                absFrameNum = prevFrameNum + *frameNumOffset + 1;
            }
            if (sh.nalRefIdc == 0 && absFrameNum > 0) {
                absFrameNum--;
            }
            const uint32_t cycle = sps.v4l2.num_ref_frames_in_pic_order_cnt_cycle;
            int32_t perCycle = 0;
            for (uint32_t i = 0; i < cycle && i < 255; i++) {
                perCycle += sps.v4l2.offset_for_ref_frame[i];
            }
            int32_t used = 0;
            if (absFrameNum > 0 && cycle != 0) {
                const int32_t n = absFrameNum - 1;
                used = (n / cycle) * perCycle + sps.v4l2.offset_for_ref_frame[n % cycle];
            }
            const int32_t topToBottom = sps.v4l2.offset_for_top_to_bottom_field;
            if (sh.nalRefIdc == 0) {
                *top = 2 * (used + topToBottom) / 2;
            } else {
                *top = 2 * used;
            }
            *bottom = *top + topToBottom;
            *top += sh.deltaPicOrderCnt[0];
            *bottom += sh.deltaPicOrderCnt[0];
            *picOrderCntMsb = 0;
            break;
        }
        default: {
            // 8.2.1.3.  A wrap of frame_num adds to the count, and goes on
            // adding: past a wrap the count continues instead of starting
            // over, for the streams whose frame_num wraps before the next
            // IDR.
            if (idr) {
                mFrameNumWrapOffset = 0;
            } else if (mHavePrev && sh.frameNum < mPrevFrameNum) {
                mFrameNumWrapOffset += maxFrameNum;
            }
            // Reference pictures count twice, non-reference ones once less.
            int32_t poc = 2 * (sh.frameNum + mFrameNumWrapOffset + *frameNumOffset);
            if (!idr && sh.nalRefIdc == 0) {
                poc--;
            }
            *top = *bottom = poc;
            *picOrderCntMsb = 0;
            break;
        }
    }
    return true;
}

void H264Dpb::markShortTermUnusedByPicNum(const H264Sps& sps, uint32_t frameNum,
                                           std::vector<int32_t>* freedSlots) {
    for (auto it = mReferences.begin(); it != mReferences.end();) {
        if (!it->longTerm && it->frameNum == frameNum) {
            freedSlots->push_back(it->slot);
            it = mReferences.erase(it);
        } else {
            ++it;
        }
    }
}

void H264Dpb::markLongTermUnusedByIdx(uint32_t idx, std::vector<int32_t>* freedSlots) {
    for (auto it = mReferences.begin(); it != mReferences.end();) {
        if (it->longTerm && it->longTermFrameIdx == idx) {
            freedSlots->push_back(it->slot);
            it = mReferences.erase(it);
        } else {
            ++it;
        }
    }
}

// 8.2.5.3: make room for a short-term reference by dropping the short-term
// reference with the smallest PicNum, the oldest one in the cycle of
// frame_num values.
void H264Dpb::insertSlidingWindow(const H264Sps& sps, uint32_t frameNum,
                                  std::vector<int32_t>* freedSlots) {
    const uint32_t max =
            std::min<uint32_t>(sps.v4l2.max_num_ref_frames, static_cast<uint32_t>(mMaxReferences));
    if (mReferences.size() < max) {
        return;
    }
    const uint32_t maxFrameNum = 1u << sps.log2MaxFrameNum;
    auto oldest = mReferences.end();
    uint32_t oldestAge = 0;
    for (auto it = mReferences.begin(); it != mReferences.end(); ++it) {
        if (it->longTerm) {
            continue;
        }
        const uint32_t age = (frameNum - it->frameNum) % maxFrameNum;
        if (oldest == mReferences.end() || age > oldestAge) {
            oldest = it;
            oldestAge = age;
        }
    }
    if (oldest != mReferences.end()) {
        freedSlots->push_back(oldest->slot);
        mReferences.erase(oldest);
    }
}

void H264Dpb::addReference(bool longTerm, uint32_t longTermFrameIdx, uint32_t frameNum,
                           int32_t top, int32_t bottom, int32_t slot, uint64_t timestamp) {
    if (mReferences.size() >= mMaxReferences) {
        return;
    }
    Reference ref;
    ref.longTerm = longTerm;
    ref.longTermFrameIdx = longTermFrameIdx;
    ref.frameNum = frameNum;
    ref.topFieldOrderCnt = top;
    ref.bottomFieldOrderCnt = bottom;
    ref.slot = slot;
    ref.timestamp = timestamp;
    mReferences.push_back(ref);
}

bool H264Dpb::preparePicture(const H264Sps& sps, const H264SliceHeader& sh, int32_t slot,
                             uint64_t timestamp, AcquireSlot acquireSlot, void* acquireContext,
                             v4l2_ctrl_h264_decode_params* decodeParams,
                             std::vector<int32_t>* freedSlots) {
    // Field pictures are not decoded.
    if (sh.fieldPic) {
        return false;
    }
    const bool idr = sh.nalUnitType == kNalSliceIdr;
    if (idr) {
        // Every reference becomes unused, and the state starts over.
        for (const Reference& ref : mReferences) {
            freedSlots->push_back(ref.slot);
        }
        mReferences.clear();
        mHavePrev = false;
        mHaveLongTermIdxLimit = false;
    }

    int32_t top, bottom, picOrderCntMsb, frameNumOffset;
    if (!computePicOrderCnt(sps, sh, &top, &bottom, &picOrderCntMsb, &frameNumOffset)) {
        return false;
    }
    mCurrentPicOrderCnt = std::min(top, bottom);

    // 8.2.5.2: frames missing between the previous reference and this picture
    // are inferred as short-term references in unused buffers.
    const uint32_t maxFrameNum = 1u << sps.log2MaxFrameNum;
    if (frameNumOffset != 0) {
        const uint32_t prevFrameNum = mHavePrev ? mPrevFrameNum : 0;
        for (uint32_t fn = (prevFrameNum + 1) % maxFrameNum; fn != sh.frameNum;
             fn = (fn + 1) % maxFrameNum) {
            int32_t inferredSlot;
            uint64_t inferredTimestamp;
            if (!acquireSlot(acquireContext, &inferredSlot, &inferredTimestamp)) {
                return false;
            }
            insertSlidingWindow(sps, fn, freedSlots);
            addReference(false, 0, fn, mCurrentPicOrderCnt - 1, mCurrentPicOrderCnt - 1,
                         inferredSlot, inferredTimestamp);
        }
    }

    // The references as they are before this picture is decoded.
    *decodeParams = {};
    size_t n = 0;
    for (const Reference& ref : mReferences) {
        v4l2_h264_dpb_entry& entry = decodeParams->dpb[n++];
        entry.reference_ts = ref.timestamp;
        entry.pic_num = ref.longTerm ? ref.longTermFrameIdx : ref.frameNum;
        entry.frame_num = ref.frameNum;
        entry.fields = V4L2_H264_TOP_FIELD_REF | V4L2_H264_BOTTOM_FIELD_REF;
        entry.top_field_order_cnt = ref.topFieldOrderCnt;
        entry.bottom_field_order_cnt = ref.bottomFieldOrderCnt;
        entry.flags = V4L2_H264_DPB_ENTRY_FLAG_VALID | V4L2_H264_DPB_ENTRY_FLAG_ACTIVE |
                       (ref.longTerm ? V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM : 0);
    }
    decodeParams->nal_ref_idc = sh.nalRefIdc;
    decodeParams->frame_num = sh.frameNum;
    decodeParams->top_field_order_cnt = top;
    decodeParams->bottom_field_order_cnt = bottom;
    decodeParams->idr_pic_id = sh.idrPicId;
    decodeParams->pic_order_cnt_lsb = sh.picOrderCntLsb;
    decodeParams->delta_pic_order_cnt_bottom = sh.deltaPicOrderCntBottom;
    decodeParams->delta_pic_order_cnt0 = sh.deltaPicOrderCnt[0];
    decodeParams->delta_pic_order_cnt1 = sh.deltaPicOrderCnt[1];
    decodeParams->flags = idr ? V4L2_H264_DECODE_PARAM_FLAG_IDR_PIC : 0;
    if (sh.sliceType == V4L2_H264_SLICE_TYPE_P) {
        decodeParams->flags |= V4L2_H264_DECODE_PARAM_FLAG_PFRAME;
    } else if (sh.sliceType == V4L2_H264_SLICE_TYPE_B) {
        decodeParams->flags |= V4L2_H264_DECODE_PARAM_FLAG_BFRAME;
    }

    // The marking for after the decoding of this picture.
    if (sh.nalRefIdc != 0) {
        uint32_t longTermFrameIdx = 0;
        bool currentIsLongTerm = false;
        if (idr) {
            if (sh.longTermReferenceFlag) {
                longTermFrameIdx = 0;
                mHaveLongTermIdxLimit = true;
                mMaxLongTermFrameIdx = 0;
            }
        } else if (sh.adaptiveMarking) {
            // 8.2.5.4.1; the frame number difference is counted in frame_num
            // values, as PicNum is twice the frame number of a frame.
            for (const H264Mmco& mmco : sh.mmco) {
                switch (mmco.op) {
                    case 1:
                        markShortTermUnusedByPicNum(
                                sps, (sh.frameNum - (mmco.differenceOfPicNumsMinus1 + 1)) %
                                         maxFrameNum,
                                freedSlots);
                        break;
                    case 2:
                        markLongTermUnusedByIdx(mmco.longTermPicNum, freedSlots);
                        break;
                    case 3: {
                        const uint32_t picNum =
                                (sh.frameNum - (mmco.differenceOfPicNumsMinus1 + 1)) % maxFrameNum;
                        markLongTermUnusedByIdx(mmco.longTermFrameIdx, freedSlots);
                        for (Reference& ref : mReferences) {
                            if (!ref.longTerm && ref.frameNum == picNum) {
                                ref.longTerm = true;
                                ref.longTermFrameIdx = mmco.longTermFrameIdx;
                            }
                        }
                        break;
                    }
                    case 4:
                        mHaveLongTermIdxLimit = mmco.maxLongTermFrameIdxPlus1 > 0;
                        mMaxLongTermFrameIdx = mmco.maxLongTermFrameIdxPlus1 - 1;
                        for (auto it = mReferences.begin(); it != mReferences.end();) {
                            if (it->longTerm && (!mHaveLongTermIdxLimit ||
                                                 it->longTermFrameIdx > mMaxLongTermFrameIdx)) {
                                freedSlots->push_back(it->slot);
                                it = mReferences.erase(it);
                            } else {
                                ++it;
                            }
                        }
                        break;
                    case 5:
                        for (const Reference& ref : mReferences) {
                            freedSlots->push_back(ref.slot);
                        }
                        mReferences.clear();
                        mHaveLongTermIdxLimit = false;
                        break;
                    case 6:
                        markLongTermUnusedByIdx(mmco.longTermFrameIdx, freedSlots);
                        longTermFrameIdx = mmco.longTermFrameIdx;
                        currentIsLongTerm = true;
                        break;
                    default:
                        break;
                }
            }
        } else {
            insertSlidingWindow(sps, sh.frameNum, freedSlots);
        }
        // Without adaptive marking the picture becomes a short-term
        // reference; with it, only operation 6 says which kind it is. The
        // flag of an IDR picture decides for it.
        const bool markedLongTerm =
                idr ? sh.longTermReferenceFlag : (sh.adaptiveMarking && currentIsLongTerm);
        addReference(markedLongTerm, longTermFrameIdx, sh.frameNum, top, bottom, slot, timestamp);

        // 8.2.1.1: only reference pictures carry the state over.
        mHavePrev = true;
        mPrevFrameNum = sh.frameNum;
        mPrevPicOrderCntMsb = picOrderCntMsb;
        mPrevPicOrderCntLsb = sh.picOrderCntLsb;
    }
    return true;
}

bool H264Dpb::isReference(int32_t slot) const {
    return std::any_of(mReferences.begin(), mReferences.end(),
                       [slot](const Reference& ref) { return ref.slot == slot; });
}

}  // namespace android::hardware::rockchip::media
