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

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace android::hardware::rockchip::media {

// Reader of the RBSP of a NAL unit, i.e. of its payload with the emulation
// prevention bytes removed.
class BitReader {
  public:
    BitReader(const uint8_t* rbsp, size_t size) : mRbsp(rbsp), mSize(size) {}

    bool u(unsigned bits, uint32_t* out);
    bool ue(uint32_t* out);
    bool se(int32_t* out);
    // Position of the next bit, from the start of the RBSP.
    size_t bitPos() const { return mPos; }
    // more_rbsp_data() of the specification: true while there is a bit before
    // the stop bit.
    bool moreRbspData() const;
    bool overflow() const { return mOverflow; }

  private:
    const uint8_t* mRbsp;
    size_t mSize;
    size_t mPos = 0;
    bool mOverflow = false;
};

enum H264NalUnitType : uint8_t {
    kNalSlice = 1,
    kNalSliceDataPartitionA = 2,
    kNalSliceIdr = 5,
    kNalSei = 6,
    kNalSps = 7,
    kNalPps = 8,
    kNalAud = 9,
    kNalFiller = 12,
};

constexpr size_t kH264List4x4 = 16;
constexpr size_t kH264List8x8 = 64;

// The scaling lists of a parameter set as signalled, in zigzag order: the six
// 4x4 lists (intra Y, Cb, Cr, inter Y, Cb, Cr) and the 8x8 intra and inter
// luma lists. A list that is not present is empty.
struct H264ScalingLists {
    std::array<std::vector<uint8_t>, 6> l4;
    std::array<std::vector<uint8_t>, 2> l8;
};

struct H264Sps {
    v4l2_ctrl_h264_sps v4l2{};
    // Bits of frame_num and of pic_order_cnt_lsb.
    uint32_t log2MaxFrameNum = 0;
    uint32_t log2MaxPicOrderCntLsb = 0;
    bool separateColourPlane = false;
    // The visible rectangle of the coded picture.
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    H264ScalingLists scaling;

    // The coded size, whole macroblocks.
    uint32_t codedWidth() const { return (v4l2.pic_width_in_mbs_minus1 + 1) * 16; }
    uint32_t codedHeight() const {
        const uint32_t fields = (v4l2.flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY) ? 1 : 2;
        return fields * (v4l2.pic_height_in_map_units_minus1 + 1) * 16;
    }
};

struct H264Pps {
    v4l2_ctrl_h264_pps v4l2{};
    bool bottomFieldPicOrderInFramePresent = false;
    bool deblockingFilterControlPresent = false;
    bool redundantPicCntPresent = false;
    bool weightedPred = false;
    uint32_t weightedBipredIdc = 0;
    uint32_t numRefIdxL0DefaultActiveMinus1 = 0;
    uint32_t numRefIdxL1DefaultActiveMinus1 = 0;
    H264ScalingLists scaling;
};

// A memory management control operation of dec_ref_pic_marking().
struct H264Mmco {
    uint8_t op = 0;
    uint32_t differenceOfPicNumsMinus1 = 0;
    uint32_t longTermPicNum = 0;
    uint32_t longTermFrameIdx = 0;
    uint32_t maxLongTermFrameIdxPlus1 = 0;
};

// The slice header as far as the decoded picture buffer needs it.
struct H264SliceHeader {
    uint8_t nalUnitType = 0;
    uint8_t nalRefIdc = 0;
    uint32_t firstMbInSlice = 0;
    uint8_t sliceType = 0;  // V4L2_H264_SLICE_TYPE_*
    uint8_t ppsId = 0;
    uint32_t frameNum = 0;
    bool fieldPic = false;
    bool bottomField = false;
    uint16_t idrPicId = 0;
    uint32_t picOrderCntLsb = 0;
    int32_t deltaPicOrderCntBottom = 0;
    int32_t deltaPicOrderCnt[2] = {};
    // dec_ref_pic_marking(): the flags of an IDR picture, or the operations of
    // a non-IDR reference picture when adaptiveMarking is set.
    bool noOutputOfPriorPics = false;
    bool longTermReferenceFlag = false;
    bool adaptiveMarking = false;
    std::vector<H264Mmco> mmco;
};

// Removes the emulation prevention bytes of a NAL unit payload.
std::vector<uint8_t> toRbsp(const uint8_t* nal, size_t size);

// Parse the RBSP (without the NAL unit header byte) of the parameter sets and
// of a slice header. They return false on a malformed or unsupported structure;
// the slice header needs the parameter sets it refers to, and the NAL unit
// type and nal_ref_idc of the slice set in the header.
bool parseSps(const std::vector<uint8_t>& rbsp, H264Sps* out);
bool parsePps(const std::vector<uint8_t>& rbsp, H264Pps* out);
bool parseSliceHeader(const std::vector<uint8_t>& rbsp, const H264Sps& sps, const H264Pps& pps,
                      H264SliceHeader* out);

// The V4L2 scaling matrix for a picture using |pps| and |sps|: each list of
// the PPS, else the list of the SPS, else the default list.
void assembleScalingMatrix(const H264Sps& sps, const H264Pps& pps,
                           v4l2_ctrl_h264_scaling_matrix* out);

}  // namespace android::hardware::rockchip::media
