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

#define LOG_TAG "HevcParser"

#include "HevcParser.h"

#include <algorithm>
#include <cstring>

namespace android::hardware::rockchip::media {

namespace {

// Whether the NAL unit is one of layer 0 and of the given type.
bool checkNalHeader(const uint8_t* nal, size_t size, uint8_t type) {
    return size >= 3 && !(nal[0] & 0x80) && ((nal[0] >> 1) & 0x3f) == type &&
           (((nal[0] & 1) << 5) | (nal[1] >> 3)) == 0 && (nal[1] & 7) != 0;
}

// profile_tier_level(1, maxNumSubLayersMinus1): the decoder keeps the profile
// only, and takes Main and Main 10.
bool parseProfileTierLevel(BitReader* r, uint32_t maxSubLayersMinus1) {
    uint32_t profileSpace, tierFlag, profile, v;
    if (!r->u(2, &profileSpace) || !r->u(1, &tierFlag) || !r->u(5, &profile) ||
        profileSpace != 0) {
        return false;
    }
    // Only Main and Main 10 are taken.
    if (profile != 1 && profile != 2) return false;
    // The compatibility flags, the four source flags, the 44 reserved bits
    // and the level.
    if (!r->u(32, &v) || !r->u(16, &v) || !r->u(16, &v) || !r->u(16, &v) || !r->u(8, &v)) {
        return false;
    }
    bool profilePresent[7] = {}, levelPresent[7] = {};
    for (uint32_t i = 0; i < maxSubLayersMinus1; i++) {
        if (!r->u(1, &v)) return false;
        profilePresent[i] = v;
        if (!r->u(1, &v)) return false;
        levelPresent[i] = v;
    }
    if (maxSubLayersMinus1 > 0) {
        for (uint32_t i = maxSubLayersMinus1; i < 8; i++) {
            if (!r->u(2, &v)) return false;
        }
    }
    for (uint32_t i = 0; i < maxSubLayersMinus1; i++) {
        if (profilePresent[i] &&
            (!r->u(8, &v) || !r->u(32, &v) || !r->u(16, &v) || !r->u(16, &v) ||
             !r->u(16, &v))) {
            return false;
        }
        if (levelPresent[i] && !r->u(8, &v)) {
            return false;
        }
    }
    return true;
}

// The flags of a predicted short term reference picture set (7-55 and
// 7-56): used_by_curr_pic_flag for every entry of the reference set and for
// the shift, and use_delta_flag for each one that is not used. The reference
// set has |numDeltaPocs| entries.
bool parsePredictionFlags(BitReader* r, uint32_t numDeltaPocs, uint32_t* usedByCurrPic,
                          uint32_t* useDeltaFlag) {
    *usedByCurrPic = 0;
    *useDeltaFlag = 0xffffffff;
    for (uint32_t j = 0; j <= numDeltaPocs && j < 32; j++) {
        uint32_t used = 1, useDelta = 1;
        if (!r->u(1, &used)) {
            return false;
        }
        if (!used && !r->u(1, &useDelta)) {
            return false;
        }
        *usedByCurrPic |= used << j;
        *useDeltaFlag &= ~(1u << j);
        *useDeltaFlag |= useDelta << j;
    }
    return true;
}

// st_ref_pic_set(idx) of a SPS (7.3.6.2): as signalled for the driver, and
// derived.
bool parseSpsStRps(BitReader* r, uint32_t idx, HevcSpsRps* rps) {
    v4l2_ctrl_hevc_ext_sps_st_rps raw{};
    HevcStRps derived;
    uint32_t interPrediction = 0, value, numNegative, numPositive;
    if (idx != 0 && !r->u(1, &interPrediction)) {
        return false;
    }
    if (interPrediction) {
        // In a SPS the reference set is the one before.
        raw.flags |= V4L2_HEVC_EXT_SPS_ST_RPS_FLAG_INTER_REF_PIC_SET_PRED;
        uint32_t sign, absMinus1, used, useDelta;
        if (!r->u(1, &sign) || !r->ue(&absMinus1) || absMinus1 > 0xffff ||
            !parsePredictionFlags(r, rps->derived[idx - 1].numDeltaPocs(), &used, &useDelta)) {
            return false;
        }
        raw.delta_rps_sign = sign;
        raw.abs_delta_rps_minus1 = absMinus1;
        raw.used_by_curr_pic = used;
        raw.use_delta_flag = useDelta;
        const int32_t deltaRps = (1 - 2 * static_cast<int32_t>(sign)) * (absMinus1 + 1);
        predictStRps(rps->derived[idx - 1], deltaRps, used, useDelta, &derived);
    } else {
        if (!r->ue(&numNegative) || !r->ue(&numPositive) || numNegative > kHevcMaxRefPics ||
            numPositive > kHevcMaxRefPics) {
            return false;
        }
        raw.num_negative_pics = numNegative;
        raw.num_positive_pics = numPositive;
        derived.numNegativePics = numNegative;
        derived.numPositivePics = numPositive;
        for (uint32_t i = 0; i < numNegative; i++) {
            uint32_t used;
            if (!r->ue(&value) || value > 0xffff || !r->u(1, &used)) {
                return false;
            }
            raw.delta_poc_s0_minus1[i] = value;
            raw.used_by_curr_pic |= used << i;
            // 7-67 and 7-69
            derived.deltaPocS0[i] =
                    i == 0 ? -static_cast<int32_t>(value + 1)
                           : derived.deltaPocS0[i - 1] - static_cast<int32_t>(value + 1);
            derived.usedByCurrPicS0[i] = used;
        }
        for (uint32_t i = 0; i < numPositive; i++) {
            uint32_t used;
            if (!r->ue(&value) || value > 0xffff || !r->u(1, &used)) {
                return false;
            }
            raw.delta_poc_s1_minus1[i] = value;
            raw.used_by_curr_pic |= used << (numNegative + i);
            // 7-68 and 7-70
            derived.deltaPocS1[i] =
                    i == 0 ? static_cast<int32_t>(value + 1)
                           : derived.deltaPocS1[i - 1] + static_cast<int32_t>(value + 1);
            derived.usedByCurrPicS1[i] = used;
        }
    }
    rps->signalled.push_back(raw);
    rps->derived.push_back(derived);
    return true;
}

// The default scaling list of the 32x32 luma blocks of an intra picture, in
// raster order of their 4x4 blocks; every other default list is flat (16).
const uint8_t kDefault32Intra[8][8] = {
        {16, 16, 16, 16, 16, 16, 16, 16}, {16, 16, 16, 16, 17, 17, 17, 17},
        {16, 16, 16, 16, 18, 18, 18, 18}, {16, 16, 16, 16, 21, 21, 21, 21},
        {16, 16, 16, 16, 24, 24, 24, 24}, {16, 16, 16, 16, 19, 19, 19, 19},
        {16, 16, 16, 16, 22, 22, 22, 22}, {16, 16, 16, 16, 25, 25, 25, 25},
};

// The up-right diagonal scans: the index of the coefficient at [y][x].
const uint8_t kDiagScan4[4][4] = {
        {0, 1, 5, 6}, {2, 4, 7, 12}, {3, 8, 11, 13}, {9, 10, 14, 15},
};
const uint8_t kDiagScan8[8][8] = {
        {0, 1, 5, 6, 14, 15, 27, 28},     {2, 4, 7, 13, 16, 26, 29, 42},
        {3, 8, 12, 17, 25, 30, 41, 43},   {9, 11, 18, 24, 31, 40, 44, 53},
        {10, 19, 23, 32, 39, 45, 52, 54}, {20, 22, 33, 38, 46, 51, 55, 60},
        {21, 34, 37, 47, 50, 56, 59, 61}, {35, 36, 48, 49, 57, 58, 62, 63},
};

// The default scaling lists for the driver: flat, but for the luma 32x32
// blocks of intra pictures.
void defaultScalingLists(v4l2_ctrl_hevc_scaling_matrix* out) {
    memset(out, 16, sizeof(*out));
    for (uint32_t y = 0; y < 8; y++) {
        for (uint32_t x = 0; x < 8; x++) {
            out->scaling_list_32x32[0][y * 8 + x] = kDefault32Intra[y][x];
        }
    }
}

// The default lists in the order the syntax elements come in: up-right
// diagonals; 16 coefficients for the 4x4 lists, 64 for the others.
std::vector<uint8_t> defaultScalingList(uint32_t sizeId, uint32_t matrixId) {
    std::vector<uint8_t> list(sizeId == 0 ? 16 : 64, 16);
    if (sizeId == 3 && matrixId == 0) {
        for (uint32_t y = 0; y < 8; y++) {
            for (uint32_t x = 0; x < 8; x++) {
                list[kDiagScan8[y][x]] = kDefault32Intra[y][x];
            }
        }
    }
    return list;
}

// scaling_list_data() (7.3.11): the lists for the driver.
bool parseScalingListData(BitReader* r, v4l2_ctrl_hevc_scaling_matrix* out) {
    std::vector<uint8_t> lists[4][6];
    for (uint32_t sizeId = 0; sizeId < 4; sizeId++) {
        for (uint32_t matrixId = 0; matrixId < 6; matrixId += (sizeId == 3) ? 3 : 1) {
            uint32_t codedAsDifferences;
            lists[sizeId][matrixId] = defaultScalingList(sizeId, matrixId);
            if (!r->u(1, &codedAsDifferences)) {
                return false;
            }
            if (!codedAsDifferences) {
                // Taken from a list coded before it.
                uint32_t delta;
                if (!r->ue(&delta) || delta > matrixId) {
                    return false;
                }
                lists[sizeId][matrixId] = lists[sizeId][matrixId - delta];
                continue;
            }
            // Differences to the list as it stands, coefficient by
            // coefficient: the default one, except for the chroma list of
            // 32x32, which starts from the flat one (7-38 to 7-44).
            std::vector<uint8_t>& list = lists[sizeId][matrixId];
            for (size_t i = 0; i < list.size(); i++) {
                int32_t difference;
                const uint8_t prediction =
                        (i == 0 || (sizeId == 3 && matrixId == 3))
                                ? defaultScalingList(sizeId, matrixId)[i]
                                : list[i];
                if (!r->se(&difference)) {
                    return false;
                }
                list[i] = static_cast<uint8_t>(difference + prediction + 256);
            }
        }
    }
    memset(out, 0, sizeof(*out));
    for (uint32_t m = 0; m < 6; m++) {
        for (uint32_t y = 0; y < 4; y++) {
            for (uint32_t x = 0; x < 4; x++) {
                out->scaling_list_4x4[m][y * 4 + x] = lists[0][m][kDiagScan4[y][x]];
            }
        }
        for (uint32_t y = 0; y < 8; y++) {
            for (uint32_t x = 0; x < 8; x++) {
                out->scaling_list_8x8[m][y * 8 + x] = lists[1][m][kDiagScan8[y][x]];
                out->scaling_list_16x16[m][y * 8 + x] = lists[2][m][kDiagScan8[y][x]];
            }
        }
        out->scaling_list_dc_coef_16x16[m] = lists[2][m][0];
    }
    for (uint32_t n = 0; n < 2; n++) {
        for (uint32_t y = 0; y < 8; y++) {
            for (uint32_t x = 0; x < 8; x++) {
                out->scaling_list_32x32[n][y * 8 + x] = lists[3][n * 3][kDiagScan8[y][x]];
            }
        }
        out->scaling_list_dc_coef_32x32[n] = lists[3][n * 3][0];
    }
    return true;
}

// st_ref_pic_set(idx = num_short_term_ref_pic_sets) of a slice header
// (7.3.6.2), kept as signalled for deriveSliceRps().
bool parseSliceStRps(BitReader* r, const HevcSps& sps, HevcSliceHeader* sh) {
    const uint32_t idx = sps.v4l2.num_short_term_ref_pic_sets;
    uint32_t value, used, useDelta;
    if (idx != 0 && !r->u(1, &value)) {
        return false;
    }
    sh->interRefPicSetPredictionFlag = idx != 0 && value;
    if (sh->interRefPicSetPredictionFlag) {
        uint32_t sign, absMinus1;
        // delta_idx_minus1 is signalled for the set of a slice header.
        if (!r->ue(&value) || value >= idx) {
            return false;
        }
        sh->deltaIdxMinus1 = value;
        if (!r->u(1, &sign) || !r->ue(&absMinus1) || absMinus1 > 0xffff) {
            return false;
        }
        sh->deltaRpsSign = sign;
        sh->absDeltaRpsMinus1 = absMinus1;
        const uint32_t refIdx = idx - (sh->deltaIdxMinus1 + 1);
        return parsePredictionFlags(r, sps.rps.derived[refIdx].numDeltaPocs(), &used, &useDelta) &&
               (sh->usedByCurrPicFlags = used, sh->useDeltaFlags = useDelta, true);
    }
    HevcStRps& set = sh->stRps;
    set = HevcStRps{};
    if (!r->ue(&set.numNegativePics) || !r->ue(&set.numPositivePics) ||
        set.numNegativePics > kHevcMaxRefPics || set.numPositivePics > kHevcMaxRefPics) {
        return false;
    }
    for (uint32_t i = 0; i < set.numNegativePics; i++) {
        if (!r->ue(&value) || value > 0xffff || !r->u(1, &used)) {
            return false;
        }
        set.deltaPocS0[i] = i == 0 ? -static_cast<int32_t>(value + 1)
                                  : set.deltaPocS0[i - 1] - static_cast<int32_t>(value + 1);
        set.usedByCurrPicS0[i] = used;
    }
    for (uint32_t i = 0; i < set.numPositivePics; i++) {
        if (!r->ue(&value) || value > 0xffff || !r->u(1, &used)) {
            return false;
        }
        set.deltaPocS1[i] = i == 0 ? static_cast<int32_t>(value + 1)
                                  : set.deltaPocS1[i - 1] + static_cast<int32_t>(value + 1);
        set.usedByCurrPicS1[i] = used;
    }
    return true;
}

// pred_weight_table(): for the slice params of the driver.
bool parsePredWeightTable(BitReader* r, const HevcSps& sps, uint8_t sliceType, uint32_t l0,
                          uint32_t l1, HevcSliceHeader* sh) {
    uint32_t lumaDenom;
    int32_t deltaChromaDenom;
    if (!r->ue(&lumaDenom) || lumaDenom > 7 || !r->se(&deltaChromaDenom)) {
        return false;
    }
    sh->hasPredWeightTable = true;
    sh->lumaLog2WeightDenom = lumaDenom;
    sh->deltaChromaLog2WeightDenom = deltaChromaDenom;
    const bool chroma = sps.v4l2.chroma_format_idc != 0;
    for (uint32_t list = 0; list < 2; list++) {
        if (list == 1 && sliceType != V4L2_HEVC_SLICE_TYPE_B) {
            break;
        }
        HevcSliceHeader::PredWeight* const weights = list == 0 ? sh->l0.data() : sh->l1.data();
        const uint32_t count = std::min<uint32_t>((list == 0 ? l0 : l1) + 1, kHevcMaxRefPics);
        for (uint32_t i = 0; i < count; i++) {
            uint32_t flag;
            if (!r->u(1, &flag)) return false;
            weights[i].lumaWeightLxFlag = flag;
        }
        if (chroma) {
            for (uint32_t i = 0; i < count; i++) {
                uint32_t flag;
                if (!r->u(1, &flag)) return false;
                weights[i].chromaWeightLxFlag = flag;
            }
        }
        for (uint32_t i = 0; i < count; i++) {
            int32_t value;
            if (weights[i].lumaWeightLxFlag) {
                if (!r->se(&value)) return false;
                weights[i].deltaLumaWeightLx = value;
                if (!r->se(&value)) return false;
                weights[i].lumaOffsetLx = value;
            }
            if (weights[i].chromaWeightLxFlag) {
                for (uint32_t j = 0; j < 2; j++) {
                    if (!r->se(&value)) return false;
                    weights[i].deltaChromaWeightLx[j] = value;
                    if (!r->se(&value)) return false;
                    weights[i].chromaOffsetLx[j] = value;
                }
            }
        }
    }
    return true;
}

}  // namespace

// 7-61 to 7-66: the set |ref| shifted by deltaRps, without the entries
// use_delta_flag leaves out.
void predictStRps(const HevcStRps& ref, int32_t deltaRps, uint32_t usedByCurrPic,
                  uint32_t useDeltaFlag, HevcStRps* out) {
    *out = HevcStRps{};
    const uint32_t numRef = ref.numDeltaPocs();
    uint32_t i = 0;
    // The negative side: the positive pictures of the reference set, the
    // shift itself, then its negative pictures.
    for (uint32_t k = ref.numPositivePics; k > 0 && i < kHevcMaxRefPics; k--) {
        const uint32_t n = ref.numNegativePics + k - 1;
        const int32_t dPoc = ref.deltaPocS1[k - 1] + deltaRps;
        if (dPoc < 0 && (useDeltaFlag & (1u << n))) {
            out->deltaPocS0[i] = dPoc;
            out->usedByCurrPicS0[i++] = (usedByCurrPic >> n) & 1;
        }
    }
    if (deltaRps < 0 && (useDeltaFlag & (1u << numRef)) && i < kHevcMaxRefPics) {
        out->deltaPocS0[i] = deltaRps;
        out->usedByCurrPicS0[i++] = (usedByCurrPic >> numRef) & 1;
    }
    for (uint32_t j = 0; j < ref.numNegativePics && i < kHevcMaxRefPics; j++) {
        const int32_t dPoc = ref.deltaPocS0[j] + deltaRps;
        if (dPoc < 0 && (useDeltaFlag & (1u << j))) {
            out->deltaPocS0[i] = dPoc;
            out->usedByCurrPicS0[i++] = (usedByCurrPic >> j) & 1;
        }
    }
    out->numNegativePics = i;
    // The positive side: the negative pictures of the reference set, the
    // shift itself, then its positive pictures.
    i = 0;
    for (uint32_t k = ref.numNegativePics; k > 0 && i < kHevcMaxRefPics; k--) {
        const int32_t dPoc = ref.deltaPocS0[k - 1] + deltaRps;
        if (dPoc > 0 && (useDeltaFlag & (1u << (k - 1)))) {
            out->deltaPocS1[i] = dPoc;
            out->usedByCurrPicS1[i++] = (usedByCurrPic >> (k - 1)) & 1;
        }
    }
    if (deltaRps > 0 && (useDeltaFlag & (1u << numRef)) && i < kHevcMaxRefPics) {
        out->deltaPocS1[i] = deltaRps;
        out->usedByCurrPicS1[i++] = (usedByCurrPic >> numRef) & 1;
    }
    for (uint32_t j = 0; j < ref.numPositivePics && i < kHevcMaxRefPics; j++) {
        const uint32_t n = ref.numNegativePics + j;
        const int32_t dPoc = ref.deltaPocS1[j] + deltaRps;
        if (dPoc > 0 && (useDeltaFlag & (1u << n))) {
            out->deltaPocS1[i] = dPoc;
            out->usedByCurrPicS1[i++] = (usedByCurrPic >> n) & 1;
        }
    }
    out->numPositivePics = i;
}

bool parseHevcSps(const uint8_t* nal, size_t size, HevcSps* out) {
    if (!checkNalHeader(nal, size, kHevcSpsNal)) {
        return false;
    }
    const std::vector<uint8_t> rbsp = toRbsp(nal + 2, size - 2);
    BitReader r(rbsp.data(), rbsp.size());
    HevcSps sps;
    uint32_t vpsId, maxSubLayersMinus1, nesting, spsId, chromaFormatIdc, value;

    if (!r.u(4, &vpsId) || !r.u(3, &maxSubLayersMinus1) || maxSubLayersMinus1 > 6 ||
        !r.u(1, &nesting) || !parseProfileTierLevel(&r, maxSubLayersMinus1)) {
        return false;
    }
    if (!r.ue(&spsId) || spsId > 15 || !r.ue(&chromaFormatIdc)) {
        return false;
    }
    // Only 4:2:0 is decoded.
    if (chromaFormatIdc != 1) return false;
    uint32_t width, height;
    if (!r.ue(&width) || !r.ue(&height) || width == 0 || height == 0 || width > 8192 ||
        height > 8192) {
        return false;
    }
    sps.v4l2.pic_width_in_luma_samples = width;
    sps.v4l2.pic_height_in_luma_samples = height;
    uint32_t crop[4] = {}, conformanceWindow;
    if (!r.u(1, &conformanceWindow) ||
        (conformanceWindow &&
         (!r.ue(&crop[0]) || !r.ue(&crop[1]) || !r.ue(&crop[2]) || !r.ue(&crop[3])))) {
        return false;
    }
    // 4:2:0 crops in units of two samples.
    if ((crop[0] + crop[1]) * 2 >= width || (crop[2] + crop[3]) * 2 >= height) {
        return false;
    }
    sps.cropLeft = crop[0] * 2;
    sps.cropTop = crop[2] * 2;
    sps.width = width - (crop[0] + crop[1]) * 2;
    sps.height = height - (crop[2] + crop[3]) * 2;

    uint32_t lumaMinus8, chromaMinus8, log2MaxPocMinus4;
    if (!r.ue(&lumaMinus8) || !r.ue(&chromaMinus8) || lumaMinus8 != chromaMinus8 ||
        (lumaMinus8 != 0 && lumaMinus8 != 2) || !r.ue(&log2MaxPocMinus4) ||
        log2MaxPocMinus4 > 12) {
        return false;
    }
    sps.v4l2.bit_depth_luma_minus8 = lumaMinus8;
    sps.v4l2.bit_depth_chroma_minus8 = chromaMinus8;
    sps.v4l2.log2_max_pic_order_cnt_lsb_minus4 = log2MaxPocMinus4;
    sps.log2MaxPicOrderCntLsb = log2MaxPocMinus4 + 4;

    uint32_t orderingInfoPresent;
    if (!r.u(1, &orderingInfoPresent)) {
        return false;
    }
    // Only the values of the first sub-layer are kept.
    for (uint32_t i = orderingInfoPresent ? 0 : maxSubLayersMinus1; i <= maxSubLayersMinus1;
         i++) {
        uint32_t bufferingMinus1, reorder, latency;
        if (!r.ue(&bufferingMinus1) || !r.ue(&reorder) || !r.ue(&latency)) {
            return false;
        }
        if (i == 0) {
            sps.v4l2.sps_max_dec_pic_buffering_minus1 = std::min<uint32_t>(bufferingMinus1, 16);
            sps.v4l2.sps_max_num_reorder_pics = std::min<uint32_t>(reorder, 16);
            sps.v4l2.sps_max_latency_increase_plus1 = std::min<uint32_t>(latency, 255);
        }
    }
    uint32_t log2MinCbMinus3, log2DiffCb, log2MinTbMinus2, log2DiffTb, depthInter, depthIntra;
    if (!r.ue(&log2MinCbMinus3) || log2MinCbMinus3 > 3 || !r.ue(&log2DiffCb) ||
        log2MinCbMinus3 + log2DiffCb > 3 || !r.ue(&log2MinTbMinus2) || log2MinTbMinus2 > 3 ||
        !r.ue(&log2DiffTb) || log2MinTbMinus2 + log2DiffTb > 5 || !r.ue(&depthInter) ||
        !r.ue(&depthIntra)) {
        return false;
    }
    sps.v4l2.log2_min_luma_coding_block_size_minus3 = log2MinCbMinus3;
    sps.v4l2.log2_diff_max_min_luma_coding_block_size = log2DiffCb;
    sps.v4l2.log2_min_luma_transform_block_size_minus2 = log2MinTbMinus2;
    sps.v4l2.log2_diff_max_min_luma_transform_block_size = log2DiffTb;
    sps.v4l2.max_transform_hierarchy_depth_inter = depthInter;
    sps.v4l2.max_transform_hierarchy_depth_intra = depthIntra;
    sps.log2MinCbSize = log2MinCbMinus3 + 3;
    sps.log2CtbSize = sps.log2MinCbSize + log2DiffCb;

    uint32_t scalingListPresent = 0;
    if (!r.u(1, &value)) {
        return false;
    }
    sps.scalingListEnabled = value;
    if (sps.scalingListEnabled) {
        sps.v4l2.flags |= V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED;
        if (!r.u(1, &scalingListPresent)) {
            return false;
        }
        if (scalingListPresent) {
            if (!parseScalingListData(&r, &sps.scaling)) return false;
        }
    }
    if (!scalingListPresent) {
        defaultScalingLists(&sps.scaling);
    }
    uint32_t amp, sampleAdaptiveOffset, pcm;
    if (!r.u(1, &amp) || !r.u(1, &sampleAdaptiveOffset) || !r.u(1, &pcm)) {
        return false;
    }
    sps.v4l2.flags |= amp ? V4L2_HEVC_SPS_FLAG_AMP_ENABLED : 0;
    sps.v4l2.flags |= sampleAdaptiveOffset ? V4L2_HEVC_SPS_FLAG_SAMPLE_ADAPTIVE_OFFSET : 0;
    sps.sampleAdaptiveOffsetEnabled = sampleAdaptiveOffset;
    if (pcm) {
        sps.v4l2.flags |= V4L2_HEVC_SPS_FLAG_PCM_ENABLED;
        if (!r.u(4, &value)) return false;
        sps.v4l2.pcm_sample_bit_depth_luma_minus1 = value;
        if (!r.u(4, &value)) return false;
        sps.v4l2.pcm_sample_bit_depth_chroma_minus1 = value;
        if (!r.ue(&value)) return false;
        sps.v4l2.log2_min_pcm_luma_coding_block_size_minus3 = value;
        if (!r.ue(&value)) return false;
        sps.v4l2.log2_diff_max_min_pcm_luma_coding_block_size = value;
        if (!r.u(1, &value)) return false;
        sps.v4l2.flags |= value ? V4L2_HEVC_SPS_FLAG_PCM_LOOP_FILTER_DISABLED : 0;
    }
    if (!r.ue(&value) || value > kHevcMaxStRps) {
        return false;
    }
    sps.v4l2.num_short_term_ref_pic_sets = value;
    for (uint32_t i = 0; i < value; i++) {
        if (!parseSpsStRps(&r, i, &sps.rps)) {
            return false;
        }
    }
    if (!r.u(1, &value)) {
        return false;
    }
    sps.longTermRefPicsPresent = value;
    if (sps.longTermRefPicsPresent) {
        sps.v4l2.flags |= V4L2_HEVC_SPS_FLAG_LONG_TERM_REF_PICS_PRESENT;
        if (!r.ue(&value) || value > kHevcMaxRefPics) {
            return false;
        }
        sps.v4l2.num_long_term_ref_pics_sps = value;
        for (uint32_t i = 0; i < value; i++) {
            v4l2_ctrl_hevc_ext_sps_lt_rps lt{};
            uint32_t pocLsb, used;
            if (!r.u(sps.log2MaxPicOrderCntLsb, &pocLsb) || !r.u(1, &used)) {
                return false;
            }
            lt.lt_ref_pic_poc_lsb_sps = pocLsb;
            lt.flags = used ? V4L2_HEVC_EXT_SPS_LT_RPS_FLAG_USED_LT : 0;
            sps.rps.longTerm.push_back(lt);
        }
    }
    if (!r.u(1, &value)) {
        return false;
    }
    sps.temporalMvpEnabled = value;
    if (!r.u(1, &value)) {
        return false;
    }
    sps.v4l2.flags |= sps.temporalMvpEnabled ? V4L2_HEVC_SPS_FLAG_SPS_TEMPORAL_MVP_ENABLED : 0;
    sps.v4l2.flags |= value ? V4L2_HEVC_SPS_FLAG_STRONG_INTRA_SMOOTHING_ENABLED : 0;
    // The VUI, the multi-layer and the range extension flags, and the rest
    // of the set are not read: the decoder has what it needs, and the
    // profiles it takes have no extensions.

    sps.v4l2.video_parameter_set_id = vpsId;
    sps.v4l2.seq_parameter_set_id = spsId;
    sps.v4l2.chroma_format_idc = chromaFormatIdc;
    sps.v4l2.sps_max_sub_layers_minus1 = maxSubLayersMinus1;
    sps.maxSubLayersMinus1 = maxSubLayersMinus1;
    *out = sps;
    return true;
}

bool parseHevcPps(const uint8_t* nal, size_t size, const HevcSps& sps, HevcPps* out) {
    if (!checkNalHeader(nal, size, kHevcPpsNal)) {
        return false;
    }
    const std::vector<uint8_t> rbsp = toRbsp(nal + 2, size - 2);
    BitReader r(rbsp.data(), rbsp.size());
    HevcPps pps;
    uint32_t spsId, value;
    int32_t signedValue;
    if (!r.ue(&value) || value > 63 || !r.ue(&spsId) || spsId != sps.v4l2.seq_parameter_set_id) {
        return false;
    }
    pps.v4l2.pic_parameter_set_id = value;
    pps.spsId = spsId;

    uint32_t dependent, outputFlag, signHiding, cabacInit;
    uint32_t extraBits;
    if (!r.u(1, &dependent) || !r.u(1, &outputFlag) || !r.u(3, &extraBits) ||
        extraBits != 0 || !r.u(1, &signHiding) || !r.u(1, &cabacInit)) {
        return false;
    }
    pps.v4l2.num_extra_slice_header_bits = extraBits;
    pps.v4l2.flags |= dependent ? V4L2_HEVC_PPS_FLAG_DEPENDENT_SLICE_SEGMENT_ENABLED : 0;
    pps.v4l2.flags |= outputFlag ? V4L2_HEVC_PPS_FLAG_OUTPUT_FLAG_PRESENT : 0;
    pps.v4l2.flags |= signHiding ? V4L2_HEVC_PPS_FLAG_SIGN_DATA_HIDING_ENABLED : 0;
    pps.v4l2.flags |= cabacInit ? V4L2_HEVC_PPS_FLAG_CABAC_INIT_PRESENT : 0;
    pps.dependentSliceSegmentsEnabled = dependent;
    pps.outputFlagPresent = outputFlag;
    pps.cabacInitPresent = cabacInit;

    uint32_t l0Minus1, l1Minus1;
    if (!r.ue(&l0Minus1) || l0Minus1 > 15 || !r.ue(&l1Minus1) || l1Minus1 > 15 ||
        !r.se(&signedValue)) {
        return false;
    }
    pps.v4l2.num_ref_idx_l0_default_active_minus1 = l0Minus1;
    pps.v4l2.num_ref_idx_l1_default_active_minus1 = l1Minus1;
    pps.numRefIdxL0DefaultActiveMinus1 = l0Minus1;
    pps.numRefIdxL1DefaultActiveMinus1 = l1Minus1;
    pps.v4l2.init_qp_minus26 = signedValue;

    uint32_t constrained, transformSkip, cuQpDelta;
    if (!r.u(1, &constrained) || !r.u(1, &transformSkip) || !r.u(1, &cuQpDelta)) {
        return false;
    }
    pps.v4l2.flags |= constrained ? V4L2_HEVC_PPS_FLAG_CONSTRAINED_INTRA_PRED : 0;
    pps.v4l2.flags |= transformSkip ? V4L2_HEVC_PPS_FLAG_TRANSFORM_SKIP_ENABLED : 0;
    pps.v4l2.flags |= cuQpDelta ? V4L2_HEVC_PPS_FLAG_CU_QP_DELTA_ENABLED : 0;
    if (cuQpDelta && !r.ue(&value)) {
        return false;
    }
    pps.v4l2.diff_cu_qp_delta_depth = value;

    int32_t cbOffset, crOffset;
    uint32_t sliceChromaOffsets, weightedPred, weightedBipred;
    if (!r.se(&cbOffset) || !r.se(&crOffset) || !r.u(1, &sliceChromaOffsets) ||
        !r.u(1, &weightedPred) || !r.u(1, &weightedBipred)) {
        return false;
    }
    pps.weightedPred = weightedPred;
    pps.weightedBipred = weightedBipred;
    pps.v4l2.pps_cb_qp_offset = cbOffset;
    pps.v4l2.pps_cr_qp_offset = crOffset;
    pps.v4l2.flags |= sliceChromaOffsets ? V4L2_HEVC_PPS_FLAG_PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT
                                         : 0;
    pps.v4l2.flags |= pps.weightedPred ? V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED : 0;
    pps.v4l2.flags |= pps.weightedBipred ? V4L2_HEVC_PPS_FLAG_WEIGHTED_BIPRED : 0;

    uint32_t transquantBypass, tiles, entropySync;
    if (!r.u(1, &transquantBypass) || !r.u(1, &tiles) || !r.u(1, &entropySync)) {
        return false;
    }
    pps.v4l2.flags |= transquantBypass ? V4L2_HEVC_PPS_FLAG_TRANSQUANT_BYPASS_ENABLED : 0;
    pps.v4l2.flags |= tiles ? V4L2_HEVC_PPS_FLAG_TILES_ENABLED : 0;
    pps.v4l2.flags |= entropySync ? V4L2_HEVC_PPS_FLAG_ENTROPY_CODING_SYNC_ENABLED : 0;
    if (tiles) {
        uint32_t uniform;
        if (!r.ue(&value) || value >= 20) return false;
        pps.v4l2.num_tile_columns_minus1 = value;
        if (!r.ue(&value) || value >= 22) return false;
        pps.v4l2.num_tile_rows_minus1 = value;
        if (!r.u(1, &uniform)) {
            return false;
        }
        pps.v4l2.flags |= uniform ? V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING : 0;
        if (!uniform) {
            for (uint32_t i = 0; i < pps.v4l2.num_tile_columns_minus1; i++) {
                if (!r.ue(&value) || value > 255) return false;
                pps.v4l2.column_width_minus1[i] = value;
            }
            for (uint32_t i = 0; i < pps.v4l2.num_tile_rows_minus1; i++) {
                if (!r.ue(&value) || value > 255) return false;
                pps.v4l2.row_height_minus1[i] = value;
            }
        }
        if (!r.u(1, &value)) {
            return false;
        }
        pps.v4l2.flags |= value ? V4L2_HEVC_PPS_FLAG_LOOP_FILTER_ACROSS_TILES_ENABLED : 0;
    }

    uint32_t loopFilterAcrossSlices, deblockingControlPresent;
    if (!r.u(1, &loopFilterAcrossSlices) || !r.u(1, &deblockingControlPresent)) {
        return false;
    }
    pps.v4l2.flags |=
            loopFilterAcrossSlices ? V4L2_HEVC_PPS_FLAG_PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED : 0;
    pps.v4l2.flags |=
            deblockingControlPresent ? V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT : 0;
    if (deblockingControlPresent) {
        uint32_t overrideEnabled, disabled;
        if (!r.u(1, &overrideEnabled) || !r.u(1, &disabled)) {
            return false;
        }
        pps.v4l2.flags |=
                overrideEnabled ? V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_OVERRIDE_ENABLED : 0;
        pps.v4l2.flags |= disabled ? V4L2_HEVC_PPS_FLAG_PPS_DISABLE_DEBLOCKING_FILTER : 0;
        pps.deblockingFilterOverrideEnabled = overrideEnabled;
        pps.ppsDeblockingFilterDisabled = disabled;
        int32_t beta = 0, tc = 0;
        if (!disabled && (!r.se(&beta) || !r.se(&tc))) {
            return false;
        }
        pps.v4l2.pps_beta_offset_div2 = beta;
        pps.v4l2.pps_tc_offset_div2 = tc;
    }

    uint32_t scalingListPresent;
    if (!r.u(1, &scalingListPresent)) {
        return false;
    }
    if (scalingListPresent && !parseScalingListData(&r, &pps.scaling)) {
        return false;
    }
    pps.hasScalingList = scalingListPresent;
    uint32_t extensionPresent, listsModification, headerExtension;
    if (!r.u(1, &listsModification) || !r.ue(&pps.log2ParallelMergeLevelMinus2) ||
        pps.log2ParallelMergeLevelMinus2 > 6 || !r.u(1, &headerExtension) ||
        !r.u(1, &extensionPresent) || extensionPresent) {
        // The profiles taken have no extension.
        return false;
    }
    pps.v4l2.log2_parallel_merge_level_minus2 = pps.log2ParallelMergeLevelMinus2;
    pps.listsModificationPresent = listsModification;
    pps.sliceSegmentHeaderExtensionPresent = headerExtension;
    pps.v4l2.flags |= pps.listsModificationPresent ? V4L2_HEVC_PPS_FLAG_LISTS_MODIFICATION_PRESENT
                                                  : 0;
    pps.v4l2.flags |= pps.sliceSegmentHeaderExtensionPresent
                              ? V4L2_HEVC_PPS_FLAG_SLICE_SEGMENT_HEADER_EXTENSION_PRESENT
                              : 0;
    *out = pps;
    return true;
}

bool parseHevcSliceHeader(const uint8_t* nal, size_t size, const HevcSps& sps, const HevcPps& pps,
                          HevcSliceHeader* out) {
    if (size < 3 || !checkNalHeader(nal, size, (nal[0] >> 1) & 0x3f)) {
        return false;
    }
    const uint8_t type = (nal[0] >> 1) & 0x3f;
    const std::vector<uint8_t> rbsp = toRbsp(nal + 2, size - 2);
    BitReader r(rbsp.data(), rbsp.size());
    HevcSliceHeader sh;
    uint32_t value;
    int32_t signedValue;
    sh.nalUnitType = type;
    sh.nuhTemporalIdPlus1 = nal[1] & 7;
    if (!r.u(1, &value)) {
        return false;
    }
    sh.firstSliceSegmentInPic = value;
    if (sh.isIrap()) {
        if (!r.u(1, &value)) return false;
        sh.noOutputOfPriorPics = value;
    }
    if (!r.ue(&value) || value != pps.v4l2.pic_parameter_set_id) {
        return false;
    }
    sh.ppsId = value;
    if (!sh.firstSliceSegmentInPic) {
        // The decoder takes whole pictures: a picture that is cut into
        // slices is left out.
        return false;
    }
    if (!r.ue(&value) || value > 2) {
        return false;
    }
    sh.sliceType = value;
    if (pps.outputFlagPresent && !r.u(1, &value)) {
        return false;
    }
    sh.picOutputFlag = pps.outputFlagPresent ? value : true;
    if (!sh.isIdr()) {
        if (!r.u(sps.log2MaxPicOrderCntLsb, &value)) {
            return false;
        }
        sh.picOrderCntLsb = value;
        // short_term_ref_pic_set_sps_flag is signalled whether the SPS has
        // sets or not.
        const uint32_t numSets = sps.v4l2.num_short_term_ref_pic_sets;
        if (!r.u(1, &value)) return false;
        sh.stRpsFromSps = value;
        if (sh.stRpsFromSps) {
            if (numSets > 1 && (!r.ue(&value) || value >= numSets)) {
                return false;
            }
            sh.stRpsIdx = numSets > 1 ? value : 0;
        } else if (!parseSliceStRps(&r, sps, &sh)) {
            return false;
        }
        if (sps.longTermRefPicsPresent) {
            uint32_t numLongTermSps = 0, numLongTermPics;
            if (sps.v4l2.num_long_term_ref_pics_sps > 0 && !r.ue(&numLongTermSps)) {
                return false;
            }
            if (!r.ue(&numLongTermPics) ||
                numLongTermSps > sps.v4l2.num_long_term_ref_pics_sps ||
                numLongTermSps + numLongTermPics > kHevcMaxRefPics) {
                return false;
            }
            sh.numLongTerm = numLongTermSps + numLongTermPics;
            for (uint32_t i = 0; i < sh.numLongTerm; i++) {
                HevcSliceHeader::LongTerm& lt = sh.longTerm[i];
                if (i < numLongTermSps) {
                    if (!r.ue(&value) || value >= sps.v4l2.num_long_term_ref_pics_sps) {
                        return false;
                    }
                    lt.pocLsbLt = sps.rps.longTerm[value].lt_ref_pic_poc_lsb_sps;
                    lt.usedByCurrPicLt =
                            sps.rps.longTerm[value].flags & V4L2_HEVC_EXT_SPS_LT_RPS_FLAG_USED_LT;
                } else {
                    uint32_t used;
                    if (!r.u(sps.log2MaxPicOrderCntLsb, &value) || !r.u(1, &used)) {
                        return false;
                    }
                    lt.pocLsbLt = value;
                    lt.usedByCurrPicLt = used;
                }
            }
            for (uint32_t i = 0; i < sh.numLongTerm && sps.temporalMvpEnabled; i++) {
                if (!r.u(1, &value)) return false;
                sh.longTerm[i].deltaPocMsbPresentFlag = value;
            }
            for (uint32_t i = 0; i < sh.numLongTerm; i++) {
                if (!sh.longTerm[i].deltaPocMsbPresentFlag) continue;
                if (!r.ue(&value) || value > 0xffff) return false;
                sh.longTerm[i].deltaPocMsbCycleLt = value;
            }
        }
    }
    uint32_t temporalMvp = 0;
    if (sps.temporalMvpEnabled && !r.u(1, &temporalMvp)) {
        return false;
    }
    sh.sliceTemporalMvpEnabledFlag = temporalMvp;
    if (sps.sampleAdaptiveOffsetEnabled) {
        uint32_t saoLuma, saoChroma;
        if (!r.u(1, &saoLuma) || !r.u(1, &saoChroma)) {
            return false;
        }
        sh.sliceSaoLumaFlag = saoLuma;
        sh.sliceSaoChromaFlag = saoChroma;
    }
    // NumPicTotalCurr decides whether the reference lists may be modified.
    HevcStRps set;
    if (!deriveSliceRps(sps, sh, &set)) {
        return false;
    }
    sh.numPicTotalCurr = 0;
    for (uint32_t i = 0; i < set.numNegativePics; i++) {
        sh.numPicTotalCurr += set.usedByCurrPicS0[i];
    }
    for (uint32_t i = 0; i < set.numPositivePics; i++) {
        sh.numPicTotalCurr += set.usedByCurrPicS1[i];
    }
    for (uint32_t i = 0; i < sh.numLongTerm; i++) {
        sh.numPicTotalCurr += sh.longTerm[i].usedByCurrPicLt;
    }
    if (sh.sliceType != V4L2_HEVC_SLICE_TYPE_I) {
        if (!r.u(1, &value)) return false;
        sh.numRefIdxActiveOverrideFlag = value;
        sh.numRefIdxL0ActiveMinus1 = pps.numRefIdxL0DefaultActiveMinus1;
        sh.numRefIdxL1ActiveMinus1 = pps.numRefIdxL1DefaultActiveMinus1;
        if (sh.numRefIdxActiveOverrideFlag) {
            if (!r.ue(&value) || value > 15) return false;
            sh.numRefIdxL0ActiveMinus1 = value;
            if (sh.sliceType == V4L2_HEVC_SLICE_TYPE_B) {
                if (!r.ue(&value) || value > 15) return false;
                sh.numRefIdxL1ActiveMinus1 = value;
            }
        }
        if (pps.listsModificationPresent && sh.numPicTotalCurr > 1) {
            if (!r.u(1, &value)) return false;
            sh.refPicListModificationL0Flag = value;
            if (sh.refPicListModificationL0Flag) {
                for (uint32_t i = 0; i <= sh.numRefIdxL0ActiveMinus1; i++) {
                    if (!r.ue(&value) || value >= sh.numPicTotalCurr) return false;
                    sh.listEntryL0[i] = value;
                }
            }
            if (sh.sliceType == V4L2_HEVC_SLICE_TYPE_B) {
                if (!r.u(1, &value)) return false;
                sh.refPicListModificationL1Flag = value;
                if (sh.refPicListModificationL1Flag) {
                    for (uint32_t i = 0; i <= sh.numRefIdxL1ActiveMinus1; i++) {
                        if (!r.ue(&value) || value >= sh.numPicTotalCurr) return false;
                        sh.listEntryL1[i] = value;
                    }
                }
            }
        }
        if (sh.sliceType == V4L2_HEVC_SLICE_TYPE_B) {
            if (!r.u(1, &value)) return false;
            sh.mvdL1ZeroFlag = value;
        }
        if (pps.cabacInitPresent) {
            if (!r.u(1, &value)) return false;
            sh.cabacInitFlag = value;
        }
        if (sh.sliceTemporalMvpEnabledFlag) {
            if (sh.sliceType == V4L2_HEVC_SLICE_TYPE_B) {
                if (!r.u(1, &value)) return false;
                sh.collocatedFromL0Flag = value;
            }
            // The collocated picture is named when its list holds more than
            // one picture.
            const uint32_t max =
                    sh.collocatedFromL0Flag || sh.sliceType != V4L2_HEVC_SLICE_TYPE_B
                            ? sh.numRefIdxL0ActiveMinus1
                            : sh.numRefIdxL1ActiveMinus1;
            if (max > 0) {
                if (!r.ue(&value) || value > max) return false;
                sh.collocatedRefIdx = value;
            }
        }
        if ((sh.sliceType == V4L2_HEVC_SLICE_TYPE_P && pps.weightedPred) ||
            (sh.sliceType == V4L2_HEVC_SLICE_TYPE_B && pps.weightedBipred)) {
            if (!parsePredWeightTable(&r, sps, sh.sliceType, sh.numRefIdxL0ActiveMinus1,
                                      sh.numRefIdxL1ActiveMinus1, &sh)) {
                return false;
            }
        }
        if (!r.ue(&value) || value > 4) {
            return false;
        }
        sh.fiveMinusMaxNumMergeCand = value;
    }
    if (!r.se(&signedValue)) {
        return false;
    }
    sh.sliceQpDelta = signedValue;
    sh.headerBitSize = r.bitPos();
    // The slice segment data starts at the next byte of the RBSP; in the NAL
    // unit the emulation prevention bytes count.
    size_t bytes = (sh.headerBitSize + 7) / 8;
    sh.dataByteOffset = 2 + bytes;
    for (size_t i = 2; i + 2 < size && bytes > 0; i++) {
        if (nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3) {
            sh.dataByteOffset++;
            continue;
        }
        bytes--;
    }
    *out = sh;
    return true;
}

bool deriveSliceRps(const HevcSps& sps, const HevcSliceHeader& sh, HevcStRps* out) {
    if (sh.isIdr()) {
        *out = HevcStRps{};
        return true;
    }
    if (sh.stRpsFromSps) {
        if (sh.stRpsIdx >= sps.rps.derived.size()) {
            return false;
        }
        *out = sps.rps.derived[sh.stRpsIdx];
        return true;
    }
    if (!sh.interRefPicSetPredictionFlag) {
        *out = sh.stRps;
        return true;
    }
    // Predicted from the set deltaIdxMinus1 + 1 before the one the slice
    // would have been given in the SPS.
    const uint32_t numSets = sps.v4l2.num_short_term_ref_pic_sets;
    const uint32_t refIdx = numSets - (sh.deltaIdxMinus1 + 1);
    if (refIdx >= numSets) {
        return false;
    }
    const int32_t deltaRps =
            (1 - 2 * static_cast<int32_t>(sh.deltaRpsSign)) * (sh.absDeltaRpsMinus1 + 1);
    predictStRps(sps.rps.derived[refIdx], deltaRps, sh.usedByCurrPicFlags, sh.useDeltaFlags, out);
    return true;
}

void assembleHevcScalingMatrix(const HevcSps& sps, const HevcPps& pps,
                               v4l2_ctrl_hevc_scaling_matrix* out) {
    *out = pps.hasScalingList ? pps.scaling : sps.scaling;
}

}  // namespace android::hardware::rockchip::media
