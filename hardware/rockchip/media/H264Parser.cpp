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

#include "H264Parser.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace android::hardware::rockchip::media {

bool BitReader::u(unsigned bits, uint32_t* out) {
    if (bits > 32 || mPos + bits > mSize * 8) {
        mOverflow = true;
        return false;
    }
    uint32_t value = 0;
    for (unsigned i = 0; i < bits; i++) {
        const size_t bit = mPos + i;
        value = (value << 1) | ((mRbsp[bit / 8] >> (7 - bit % 8)) & 1);
    }
    mPos += bits;
    *out = value;
    return true;
}

bool BitReader::ue(uint32_t* out) {
    unsigned leadingZeros = 0;
    for (;;) {
        if (mPos >= mSize * 8 || leadingZeros >= 32) {
            mOverflow = true;
            return false;
        }
        uint32_t bit;
        u(1, &bit);
        if (bit) {
            break;
        }
        leadingZeros++;
    }
    uint32_t suffix = 0;
    if (leadingZeros > 0) {
        u(leadingZeros, &suffix);
    }
    if (mOverflow) {
        return false;
    }
    *out = (1u << leadingZeros) - 1 + suffix;
    return true;
}

bool BitReader::se(int32_t* out) {
    uint32_t codeNum;
    if (!ue(&codeNum)) {
        return false;
    }
    // 0, 1, -1, 2, -2, 3, -3, ...: odd code numbers are positive.
    *out = (codeNum & 1) ? static_cast<int32_t>((codeNum + 1) / 2)
                         : -static_cast<int32_t>(codeNum / 2);
    return true;
}

bool BitReader::moreRbspData() const {
    if (mSize == 0) {
        return false;
    }
    // The stop bit is the last set bit of the RBSP.
    size_t lastByte = mSize;
    while (lastByte > 0 && mRbsp[lastByte - 1] == 0) {
        lastByte--;
    }
    if (lastByte == 0) {
        return false;
    }
    uint8_t byte = mRbsp[lastByte - 1];
    unsigned bit = 7;
    while (!(byte & (1u << bit))) {
        bit--;
    }
    // |bit| counts from the most significant bit, as the positions do.
    return mPos < (lastByte - 1) * 8 + (7 - bit);
}

std::vector<uint8_t> toRbsp(const uint8_t* nal, size_t size) {
    // An emulation prevention byte is a 0x03 that follows two 0x00 bytes; it
    // is dropped and the bytes around it are copied as they are.  A picture's
    // slice is most of the access unit, so the 0x03s are searched for with
    // memchr and the runs between them are copied whole.
    std::vector<uint8_t> rbsp;
    rbsp.reserve(size);
    size_t copied = 0;
    size_t from = 0;
    while (from < size) {
        const uint8_t* const found =
                static_cast<const uint8_t*>(memchr(nal + from, 0x03, size - from));
        if (found == nullptr) {
            break;
        }
        const size_t index = static_cast<size_t>(found - nal);
        from = index + 1;
        if (index >= 2 && nal[index - 1] == 0x00 && nal[index - 2] == 0x00) {
            rbsp.insert(rbsp.end(), nal + copied, nal + index);
            copied = index + 1;
        }
    }
    rbsp.insert(rbsp.end(), nal + copied, nal + size);
    return rbsp;
}

namespace {

// Default_8x8_Inter of the specification, in zigzag order; every other
// default list is flat.
constexpr std::array<uint8_t, kH264List8x8> kDefault8x8Inter = {
        16, 16, 16, 16, 17, 18, 21, 24,  //
        16, 16, 16, 16, 17, 19, 22, 25,  //
        16, 16, 17, 18, 20, 22, 25, 29,  //
        16, 16, 18, 21, 23, 25, 29, 34,  //
        17, 17, 20, 24, 25, 29, 34, 37,  //
        18, 18, 22, 27, 30, 34, 39, 42,  //
        20, 21, 25, 29, 34, 39, 42, 46,  //
        22, 24, 28, 32, 37, 42, 46, 49,  //
};

// scaling_list() of the specification, which fills |list|. A list whose
// first scale is zero takes its default and signals nothing more.
bool parseScalingList(BitReader* br, size_t size, bool inter8x8, uint8_t* list) {
    int32_t lastScale = 8, nextScale = 8;
    for (size_t j = 0; j < size; j++) {
        if (nextScale != 0) {
            int32_t deltaScale;
            if (!br->se(&deltaScale)) {
                return false;
            }
            nextScale = (lastScale + deltaScale + 256) % 256;
            if (j == 0 && nextScale == 0) {
                if (inter8x8) {
                    std::copy(kDefault8x8Inter.begin(), kDefault8x8Inter.end(), list);
                } else {
                    std::fill(list, list + size, 16);
                }
                return true;
            }
        }
        list[j] = nextScale != 0 ? nextScale : lastScale;
        lastScale = list[j];
    }
    return true;
}

// Reads |count| scaling list presence flags, 6 or 8: the six 4x4 lists and
// the two 8x8 luma ones. The absent lists stay empty.
bool parseScalingLists(BitReader* br, size_t count, H264ScalingLists* out) {
    for (size_t i = 0; i < count; i++) {
        uint32_t present;
        if (!br->u(1, &present)) {
            return false;
        }
        if (!present) {
            continue;
        }
        if (i < 6) {
            out->l4[i].resize(kH264List4x4);
            if (!parseScalingList(br, kH264List4x4, false, out->l4[i].data())) {
                return false;
            }
        } else {
            out->l8[i - 6].resize(kH264List8x8);
            if (!parseScalingList(br, kH264List8x8, i == 7, out->l8[i - 6].data())) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

bool parseSps(const std::vector<uint8_t>& rbsp, H264Sps* out) {
    BitReader br(rbsp.data(), rbsp.size());
    v4l2_ctrl_h264_sps& s = out->v4l2 = {};
    uint32_t profileIdc, constraints, levelIdc, spsId;

    if (!br.u(8, &profileIdc) || !br.u(8, &constraints) || !br.u(8, &levelIdc) || !br.ue(&spsId) ||
        spsId > 31) {
        return false;
    }
    s.profile_idc = profileIdc;
    // constraint_set0_flag is the most significant of the six flags.
    s.constraint_set_flags = constraints >> 2;
    s.level_idc = levelIdc;
    s.seq_parameter_set_id = spsId;

    switch (profileIdc) {
        case 100:
        case 110:
        case 122:
        case 244:
        case 44:
        case 83:
        case 86:
        case 118:
        case 128:
        case 138:
        case 139:
        case 134:
        case 135: {
            uint32_t chromaFormatIdc, bitDepthLuma, bitDepthChroma;
            uint32_t qpPrime, scalingMatrixPresent;
            if (!br.ue(&chromaFormatIdc) || chromaFormatIdc > 3) {
                return false;
            }
            s.chroma_format_idc = chromaFormatIdc;
            if (chromaFormatIdc == 3) {
                uint32_t separateColourPlane;
                if (!br.u(1, &separateColourPlane)) {
                    return false;
                }
                out->separateColourPlane = separateColourPlane;
            }
            if (!br.ue(&bitDepthLuma) || bitDepthLuma > 6 || !br.ue(&bitDepthChroma) ||
                bitDepthChroma > 6 || !br.u(1, &qpPrime) || !br.u(1, &scalingMatrixPresent)) {
                return false;
            }
            s.bit_depth_luma_minus8 = bitDepthLuma;
            s.bit_depth_chroma_minus8 = bitDepthChroma;
            if (qpPrime) {
                s.flags |= V4L2_H264_SPS_FLAG_QPPRIME_Y_ZERO_TRANSFORM_BYPASS;
            }
            if (scalingMatrixPresent && !parseScalingLists(&br, 8, &out->scaling)) {
                return false;
            }
            break;
        }
        case 66:
        case 77:
        case 88:
            s.chroma_format_idc = 1;
            break;
        default:
            // Profiles beyond Baseline, Main and High are not decoded.
            return false;
    }

    uint32_t log2MaxFrameNumMinus4, pocType, maxNumRefFrames;
    if (!br.ue(&log2MaxFrameNumMinus4) || log2MaxFrameNumMinus4 > 12 || !br.ue(&pocType) ||
        pocType > 2) {
        return false;
    }
    s.log2_max_frame_num_minus4 = log2MaxFrameNumMinus4;
    s.pic_order_cnt_type = pocType;
    out->log2MaxFrameNum = log2MaxFrameNumMinus4 + 4;

    switch (pocType) {
        case 0: {
            uint32_t log2MaxPocLsbMinus4;
            if (!br.ue(&log2MaxPocLsbMinus4) || log2MaxPocLsbMinus4 > 12) {
                return false;
            }
            s.log2_max_pic_order_cnt_lsb_minus4 = log2MaxPocLsbMinus4;
            out->log2MaxPicOrderCntLsb = log2MaxPocLsbMinus4 + 4;
            break;
        }
        case 1: {
            uint32_t deltaAlwaysZero, cycle;
            if (!br.u(1, &deltaAlwaysZero) || !br.se(&s.offset_for_non_ref_pic) ||
                !br.se(&s.offset_for_top_to_bottom_field) || !br.ue(&cycle) || cycle > 255) {
                return false;
            }
            s.num_ref_frames_in_pic_order_cnt_cycle = cycle;
            if (deltaAlwaysZero) {
                s.flags |= V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO;
            }
            for (uint32_t i = 0; i < cycle; i++) {
                if (!br.se(&s.offset_for_ref_frame[i])) {
                    return false;
                }
            }
            break;
        }
        default:
            break;
    }

    uint32_t gapsAllowed, widthInMbsMinus1, heightInMapUnitsMinus1, frameMbsOnly, direct8x8, cropping;
    if (!br.ue(&maxNumRefFrames) || maxNumRefFrames > 16 || !br.u(1, &gapsAllowed) ||
        !br.ue(&widthInMbsMinus1) || widthInMbsMinus1 > 65535 ||
        !br.ue(&heightInMapUnitsMinus1) || heightInMapUnitsMinus1 > 65535 ||
        !br.u(1, &frameMbsOnly)) {
        return false;
    }
    s.max_num_ref_frames = maxNumRefFrames;
    if (gapsAllowed) {
        s.flags |= V4L2_H264_SPS_FLAG_GAPS_IN_FRAME_NUM_VALUE_ALLOWED;
    }
    s.pic_width_in_mbs_minus1 = widthInMbsMinus1;
    s.pic_height_in_map_units_minus1 = heightInMapUnitsMinus1;
    if (frameMbsOnly) {
        s.flags |= V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY;
    } else {
        uint32_t mbAdaptive;
        if (!br.u(1, &mbAdaptive)) {
            return false;
        }
        if (mbAdaptive) {
            s.flags |= V4L2_H264_SPS_FLAG_MB_ADAPTIVE_FRAME_FIELD;
        }
    }
    if (!br.u(1, &direct8x8) || !br.u(1, &cropping)) {
        return false;
    }
    if (direct8x8) {
        s.flags |= V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE;
    }

    // Cropping is counted in units of 4x4 samples: single ones for monochrome
    // and 4:4:4, pairs horizontally for 4:2:0 and 4:2:2, and in height the
    // frame-only flag halves the count for everything but 4:2:2.
    const uint32_t chromaArrayType = out->separateColourPlane ? 0 : s.chroma_format_idc;
    const uint32_t cropUnitX = chromaArrayType == 0 || chromaArrayType == 3 ? 1 : 2;
    const uint32_t cropUnitY = chromaArrayType == 0   ? 2 - frameMbsOnly
                              : chromaArrayType == 1 ? 2 * (2 - frameMbsOnly)
                              : chromaArrayType == 2 ? 2 - frameMbsOnly
                                                     : 2 - frameMbsOnly;
    out->width = (widthInMbsMinus1 + 1) * 16;
    out->height = (2 - frameMbsOnly) * (heightInMapUnitsMinus1 + 1) * 16;
    if (cropping) {
        uint32_t left, right, top, bottom;
        if (!br.ue(&left) || !br.ue(&right) || !br.ue(&top) || !br.ue(&bottom)) {
            return false;
        }
        if ((left + right) * cropUnitX >= out->width ||
            (top + bottom) * cropUnitY >= out->height) {
            return false;
        }
        out->width -= (left + right) * cropUnitX;
        out->height -= (top + bottom) * cropUnitY;
        out->cropLeft = left * cropUnitX;
        out->cropTop = top * cropUnitY;
    }
    // The VUI parameters that follow are not used.
    return !br.overflow();
}

bool parsePps(const std::vector<uint8_t>& rbsp, H264Pps* out) {
    BitReader br(rbsp.data(), rbsp.size());
    v4l2_ctrl_h264_pps& p = out->v4l2 = {};
    uint32_t ppsId, spsId;

    if (!br.ue(&ppsId) || ppsId > 255 || !br.ue(&spsId) || spsId > 31) {
        return false;
    }
    p.pic_parameter_set_id = ppsId;
    p.seq_parameter_set_id = spsId;

    uint32_t entropyCodingMode, picOrderPresent, numSliceGroups;
    if (!br.u(1, &entropyCodingMode) || !br.u(1, &picOrderPresent) || !br.ue(&numSliceGroups) ||
        numSliceGroups > 7) {
        return false;
    }
    out->bottomFieldPicOrderInFramePresent = picOrderPresent;
    p.num_slice_groups_minus1 = numSliceGroups;
    if (entropyCodingMode) {
        p.flags |= V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE;
    }
    if (picOrderPresent) {
        p.flags |= V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT;
    }
    if (numSliceGroups > 0) {
        // Only the number of groups reaches the hardware; the layout that
        // follows is skipped.
        uint32_t mapType;
        if (!br.ue(&mapType) || mapType > 6) {
            return false;
        }
        uint32_t value;
        switch (mapType) {
            case 0:
            case 2:
                for (uint32_t i = 0; i <= numSliceGroups; i++) {
                    if (!br.ue(&value)) {
                        return false;
                    }
                }
                break;
            case 3:
            case 4:
            case 5:
                for (uint32_t i = 0; i < numSliceGroups; i++) {
                    if (!br.ue(&value) || !br.ue(&value)) {
                        return false;
                    }
                }
                break;
            case 6:
                if (!br.ue(&value) || value == 0 || value > 16) {
                    return false;
                }
                break;
            default:
                break;
        }
    }

    uint32_t weightedPred, weightedBipredIdc, deblockingControlPresent;
    uint32_t constrainedIntra, redundantPicCntPresent;
    int32_t picInitQpMinus26, picInitQsMinus26, chromaQpIndexOffset;
    if (!br.ue(&out->numRefIdxL0DefaultActiveMinus1) ||
        out->numRefIdxL0DefaultActiveMinus1 > 31 ||
        !br.ue(&out->numRefIdxL1DefaultActiveMinus1) ||
        out->numRefIdxL1DefaultActiveMinus1 > 31 || !br.u(1, &weightedPred) ||
        !br.u(2, &weightedBipredIdc) || !br.se(&picInitQpMinus26) ||
        !br.se(&picInitQsMinus26) || !br.se(&chromaQpIndexOffset) ||
        picInitQpMinus26 < -26 || picInitQpMinus26 > 25 ||
        !br.u(1, &deblockingControlPresent) || !br.u(1, &constrainedIntra) ||
        !br.u(1, &redundantPicCntPresent)) {
        return false;
    }
    p.pic_init_qp_minus26 = picInitQpMinus26;
    p.pic_init_qs_minus26 = picInitQsMinus26;
    p.chroma_qp_index_offset = chromaQpIndexOffset;
    p.num_ref_idx_l0_default_active_minus1 = out->numRefIdxL0DefaultActiveMinus1;
    p.num_ref_idx_l1_default_active_minus1 = out->numRefIdxL1DefaultActiveMinus1;
    out->weightedPred = weightedPred;
    out->weightedBipredIdc = weightedBipredIdc;
    p.weighted_bipred_idc = weightedBipredIdc;
    out->deblockingFilterControlPresent = deblockingControlPresent;
    out->redundantPicCntPresent = redundantPicCntPresent;
    if (weightedPred) {
        p.flags |= V4L2_H264_PPS_FLAG_WEIGHTED_PRED;
    }
    if (deblockingControlPresent) {
        p.flags |= V4L2_H264_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT;
    }
    if (constrainedIntra) {
        p.flags |= V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED;
    }
    if (redundantPicCntPresent) {
        p.flags |= V4L2_H264_PPS_FLAG_REDUNDANT_PIC_CNT_PRESENT;
    }

    if (br.moreRbspData()) {
        uint32_t transform8x8, scalingMatrixPresent;
        if (!br.u(1, &transform8x8) || !br.u(1, &scalingMatrixPresent)) {
            return false;
        }
        if (transform8x8) {
            p.flags |= V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE;
        }
        if (scalingMatrixPresent) {
            p.flags |= V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT;
            if (!parseScalingLists(&br, transform8x8 ? 8 : 6, &out->scaling)) {
                return false;
            }
        }
    }
    if (br.moreRbspData()) {
        int32_t secondChromaQpIndexOffset;
        if (!br.se(&secondChromaQpIndexOffset)) {
            return false;
        }
        p.second_chroma_qp_index_offset = secondChromaQpIndexOffset;
    }
    return !br.overflow();
}

bool parseSliceHeader(const std::vector<uint8_t>& rbsp, const H264Sps& sps, const H264Pps& pps,
                      H264SliceHeader* out) {
    BitReader br(rbsp.data(), rbsp.size());
    uint32_t firstMbInSlice, sliceType, ppsId, frameNum;

    if (!br.ue(&firstMbInSlice) || !br.ue(&sliceType) || !br.ue(&ppsId) ||
        ppsId != pps.v4l2.pic_parameter_set_id) {
        return false;
    }
    out->firstMbInSlice = firstMbInSlice;
    out->sliceType = sliceType % 5;

    if (sps.separateColourPlane) {
        uint32_t colourPlaneId;
        if (!br.u(2, &colourPlaneId)) {
            return false;
        }
    }
    if (!br.u(sps.log2MaxFrameNum, &frameNum)) {
        return false;
    }
    out->frameNum = frameNum;

    out->fieldPic = false;
    out->bottomField = false;
    if (!(sps.v4l2.flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY)) {
        uint32_t fieldPic, bottomField = 0;
        if (!br.u(1, &fieldPic) || (fieldPic && !br.u(1, &bottomField))) {
            return false;
        }
        out->fieldPic = fieldPic;
        out->bottomField = bottomField;
    }
    if (out->nalUnitType == kNalSliceIdr) {
        uint32_t idrPicId;
        if (!br.ue(&idrPicId) || idrPicId > 65535) {
            return false;
        }
        out->idrPicId = idrPicId;
    }

    out->picOrderCntLsb = 0;
    out->deltaPicOrderCntBottom = 0;
    out->deltaPicOrderCnt[0] = out->deltaPicOrderCnt[1] = 0;
    switch (sps.v4l2.pic_order_cnt_type) {
        case 0:
            if (!br.u(sps.log2MaxPicOrderCntLsb, &out->picOrderCntLsb)) {
                return false;
            }
            if (pps.bottomFieldPicOrderInFramePresent && !out->fieldPic &&
                !br.se(&out->deltaPicOrderCntBottom)) {
                return false;
            }
            break;
        case 1:
            if (!(sps.v4l2.flags & V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO)) {
                if (!br.se(&out->deltaPicOrderCnt[0])) {
                    return false;
                }
                if (pps.bottomFieldPicOrderInFramePresent && !out->fieldPic &&
                    !br.se(&out->deltaPicOrderCnt[1])) {
                    return false;
                }
            }
            break;
        default:
            break;
    }

    const bool isBSlice = out->sliceType == V4L2_H264_SLICE_TYPE_B;
    const bool isISlice = out->sliceType == V4L2_H264_SLICE_TYPE_I ||
                          out->sliceType == V4L2_H264_SLICE_TYPE_SI;
    const bool isSxSlice = out->sliceType == V4L2_H264_SLICE_TYPE_SP ||
                           out->sliceType == V4L2_H264_SLICE_TYPE_SI;

    if (pps.redundantPicCntPresent) {
        uint32_t redundantPicCnt;
        if (!br.ue(&redundantPicCnt)) {
            return false;
        }
    }
    if (isBSlice) {
        uint32_t directSpatial;
        if (!br.u(1, &directSpatial)) {
            return false;
        }
    }
    uint32_t numRefIdxL0 = pps.numRefIdxL0DefaultActiveMinus1 + 1;
    uint32_t numRefIdxL1 = pps.numRefIdxL1DefaultActiveMinus1 + 1;
    if (!isISlice) {
        uint32_t override;
        if (!br.u(1, &override)) {
            return false;
        }
        if (override) {
            uint32_t l0Minus1, l1Minus1;
            if (!br.ue(&l0Minus1) || l0Minus1 > 31 ||
                (isBSlice && (!br.ue(&l1Minus1) || l1Minus1 > 31))) {
                return false;
            }
            numRefIdxL0 = l0Minus1 + 1;
            numRefIdxL1 = isBSlice ? l1Minus1 + 1 : 0;
        }
    }

    // ref_pic_list_modification()
    for (int list = 0; list < (isBSlice ? 2 : isISlice ? 0 : 1); list++) {
        uint32_t modificationFlag;
        if (!br.u(1, &modificationFlag)) {
            return false;
        }
        if (modificationFlag) {
            uint32_t idc;
            do {
                if (!br.ue(&idc)) {
                    return false;
                }
                if (idc <= 2 && !br.ue(&idc)) {
                    return false;
                }
            } while (idc != 3);
        }
    }

    // pred_weight_table()
    if ((pps.weightedPred && !isISlice && !isBSlice) ||
        (pps.weightedBipredIdc == 1 && isBSlice)) {
        uint32_t value;
        if (!br.ue(&value)) {
            return false;
        }
        if (sps.v4l2.chroma_format_idc != 0 && !br.ue(&value)) {
            return false;
        }
        for (int list = 0; list < (isBSlice ? 2 : 1); list++) {
            const uint32_t numRef = list == 0 ? numRefIdxL0 : numRefIdxL1;
            for (uint32_t i = 0; i < numRef; i++) {
                uint32_t lumaWeightFlag;
                int32_t delta;
                if (!br.u(1, &lumaWeightFlag)) {
                    return false;
                }
                if (lumaWeightFlag && !br.se(&delta)) {
                    return false;
                }
                if (sps.v4l2.chroma_format_idc != 0) {
                    uint32_t chromaWeightFlag;
                    if (!br.u(1, &chromaWeightFlag)) {
                        return false;
                    }
                    if (chromaWeightFlag && (!br.se(&delta) || !br.se(&delta))) {
                        return false;
                    }
                }
            }
        }
    }

    // dec_ref_pic_marking()
    out->noOutputOfPriorPics = false;
    out->longTermReferenceFlag = false;
    out->adaptiveMarking = false;
    out->mmco.clear();
    if (out->nalRefIdc != 0) {
        if (out->nalUnitType == kNalSliceIdr) {
            uint32_t noOutputOfPriorPics, longTermReferenceFlag;
            if (!br.u(1, &noOutputOfPriorPics) || !br.u(1, &longTermReferenceFlag)) {
                return false;
            }
            out->noOutputOfPriorPics = noOutputOfPriorPics;
            out->longTermReferenceFlag = longTermReferenceFlag;
        } else {
            uint32_t adaptive;
            if (!br.u(1, &adaptive)) {
                return false;
            }
            out->adaptiveMarking = adaptive;
            if (adaptive) {
                for (;;) {
                    H264Mmco mmco;
                    uint32_t op;
                    if (!br.ue(&op) || op > 6) {
                        return false;
                    }
                    mmco.op = op;
                    if (mmco.op == 0) {
                        break;
                    }
                    if ((mmco.op == 1 || mmco.op == 3) &&
                        !br.ue(&mmco.differenceOfPicNumsMinus1)) {
                        return false;
                    }
                    if (mmco.op == 2 && !br.ue(&mmco.longTermPicNum)) {
                        return false;
                    }
                    if ((mmco.op == 3 || mmco.op == 6) && !br.ue(&mmco.longTermFrameIdx)) {
                        return false;
                    }
                    if (mmco.op == 4 && !br.ue(&mmco.maxLongTermFrameIdxPlus1)) {
                        return false;
                    }
                    out->mmco.push_back(mmco);
                }
            }
        }
    }

    if (pps.v4l2.flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE && !isISlice) {
        uint32_t cabacInitIdc;
        if (!br.ue(&cabacInitIdc)) {
            return false;
        }
    }
    int32_t delta;
    if (!br.se(&delta)) {
        return false;
    }
    if (isSxSlice) {
        if (out->sliceType == V4L2_H264_SLICE_TYPE_SP) {
            uint32_t spForSwitch;
            if (!br.u(1, &spForSwitch)) {
                return false;
            }
        }
        if (!br.se(&delta)) {
            return false;
        }
    }
    if (pps.deblockingFilterControlPresent) {
        uint32_t disableDeblockingFilterIdc;
        if (!br.ue(&disableDeblockingFilterIdc)) {
            return false;
        }
        if (disableDeblockingFilterIdc != 1 && (!br.se(&delta) || !br.se(&delta))) {
            return false;
        }
    }
    // slice_group_change_cycle() closes the header when there are slice
    // groups; it is not read, the decoder does not handle slice groups.
    return !br.overflow();
}

namespace {

// Zigzag scans of a 4x4 and an 8x8 block: the raster position of the j-th
// coefficient in signalled order.
constexpr std::array<uint8_t, kH264List4x4> kZigzag4x4 = {
        0, 1, 4, 8,   //
        5, 2, 3, 6,   //
        9, 12, 13, 10,  //
        7, 11, 14, 15,  //
};
constexpr std::array<uint8_t, kH264List8x8> kZigzag8x8 = {
        0, 1, 8, 16, 9, 2, 3, 10,    //
        17, 24, 32, 25, 18, 11, 4, 5,   //
        12, 19, 26, 33, 40, 48, 41, 34,  //
        27, 20, 13, 6, 7, 14, 21, 28,    //
        35, 42, 49, 56, 57, 50, 43, 36,  //
        29, 22, 15, 23, 30, 37, 44, 51,  //
        58, 59, 52, 45, 38, 31, 39, 46,  //
        53, 60, 61, 54, 47, 55, 62, 63,  //
};

// The list of the PPS when it has it, else the list of the SPS, else null.
const uint8_t* pick(const std::vector<uint8_t>& fromPps, const std::vector<uint8_t>& fromSps) {
    if (!fromPps.empty()) return fromPps.data();
    if (!fromSps.empty()) return fromSps.data();
    return nullptr;
}

}  // namespace

void assembleScalingMatrix(const H264Sps& sps, const H264Pps& pps,
                           v4l2_ctrl_h264_scaling_matrix* out) {
    *out = {};
    // The 4x4 lists go to the raster order the V4L2 control wants; the
    // default list is flat.
    std::array<std::array<uint8_t, kH264List4x4>, 6> raster4;
    for (size_t list = 0; list < 6; list++) {
        const uint8_t* list4 = pick(pps.scaling.l4[list], sps.scaling.l4[list]);
        for (size_t j = 0; j < kH264List4x4; j++) {
            const uint8_t value = list4 ? list4[j] : 16;
            raster4[list][kZigzag4x4[j]] = value;
        }
        std::copy(raster4[list].begin(), raster4[list].end(), out->scaling_list_4x4[list]);
    }
    // The 8x8 lists are ordered intra Y, inter Y, intra Cb, inter Cb, intra
    // Cr, inter Cr. Luma takes the 8x8 lists of the stream (flat and the
    // default inter table when absent), chroma falls back to the 4x4 lists
    // and repeats each of them over the four 4x4 blocks of the 8x8 one.
    const uint8_t* intraY = pick(pps.scaling.l8[0], sps.scaling.l8[0]);
    const uint8_t* interY = pick(pps.scaling.l8[1], sps.scaling.l8[1]);
    for (size_t j = 0; j < kH264List8x8; j++) {
        const size_t raster = kZigzag8x8[j];
        out->scaling_list_8x8[0][raster] = intraY ? intraY[j] : 16;
        out->scaling_list_8x8[1][raster] = interY ? interY[j] : kDefault8x8Inter[j];
        for (size_t list = 2; list < 6; list++) {
            // Intra and inter of Cb, then of Cr: the 4x4 list of the same
            // kind, i.e. list 1, 4, 2, 5.
            const size_t l4 = list < 4 ? list - 1 : list - 3;
            const size_t sub = (raster / 8 % 4) * 4 + raster % 8 % 4;
            out->scaling_list_8x8[list][raster] = raster4[l4][sub];
        }
    }
}

}  // namespace android::hardware::rockchip::media
