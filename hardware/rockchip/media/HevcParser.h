#pragma once

#include <linux/v4l2-controls.h>

#include <array>
#include <cstdint>
#include <vector>

#include "H264Parser.h"

// The extensions of the stateless H.265 controls of this kernel, which the
// rkvdec of the SoC wants: the reference picture sets of the SPS as
// signalled. The kernel headers bionic builds with, mainline's, have them
// not.
#ifndef V4L2_CID_STATELESS_HEVC_EXT_SPS_ST_RPS
#define V4L2_CID_STATELESS_HEVC_EXT_SPS_ST_RPS (V4L2_CID_CODEC_STATELESS_BASE + 408)
#define V4L2_CID_STATELESS_HEVC_EXT_SPS_LT_RPS (V4L2_CID_CODEC_STATELESS_BASE + 409)
#define V4L2_HEVC_EXT_SPS_ST_RPS_FLAG_INTER_REF_PIC_SET_PRED 0x1
#define V4L2_HEVC_EXT_SPS_LT_RPS_FLAG_USED_LT 0x1
struct v4l2_ctrl_hevc_ext_sps_st_rps {
    uint8_t delta_idx_minus1;
    uint8_t delta_rps_sign;
    uint8_t num_negative_pics;
    uint8_t num_positive_pics;
    uint32_t used_by_curr_pic;
    uint32_t use_delta_flag;
    uint16_t abs_delta_rps_minus1;
    uint16_t delta_poc_s0_minus1[16];
    uint16_t delta_poc_s1_minus1[16];
    uint16_t flags;
};
struct v4l2_ctrl_hevc_ext_sps_lt_rps {
    uint16_t lt_ref_pic_poc_lsb_sps;
    uint16_t flags;
};
#endif

namespace android::hardware::rockchip::media {

// The reader of RBSP bits (BitReader) and the removal of the emulation
// prevention bytes (toRbsp) are those of the H.264 parser.

enum HevcNalUnitType : uint8_t {
    kHevcTrailN = 0,
    kHevcTrailR = 1,
    kHevcTsaN = 2,
    kHevcTsaR = 3,
    kHevcStsaN = 4,
    kHevcStsaR = 5,
    kHevcRadlN = 6,
    kHevcRadlR = 7,
    kHevcRaslN = 8,
    kHevcRaslR = 9,
    kHevcBlaWLp = 16,
    kHevcBlaWRadl = 17,
    kHevcBlaNlp = 18,
    kHevcIdrWRadl = 19,
    kHevcIdrNlp = 20,
    kHevcCra = 21,
    kHevcVps = 32,
    kHevcSpsNal = 33,
    kHevcPpsNal = 34,
    kHevcAud = 35,
    kHevcPrefixSei = 39,
};

// The most entries a reference picture set or a reference list holds here.
constexpr uint32_t kHevcMaxRefPics = 16;
// The most short term reference picture sets a SPS may hold.
constexpr uint32_t kHevcMaxStRps = 64;

// A short term reference picture set as the specification derives it
// (7-53 to 7-57): the picture order count differences, negative ones first.
struct HevcStRps {
    uint32_t numNegativePics = 0;
    uint32_t numPositivePics = 0;
    int32_t deltaPocS0[kHevcMaxRefPics] = {};
    int32_t deltaPocS1[kHevcMaxRefPics] = {};
    bool usedByCurrPicS0[kHevcMaxRefPics] = {};
    bool usedByCurrPicS1[kHevcMaxRefPics] = {};
    uint32_t numDeltaPocs() const { return numNegativePics + numPositivePics; }
};

// The reference picture sets of the SPS, for the driver: as signalled, and
// derived for the sets a slice header predicts its own set from.
struct HevcSpsRps {
    std::vector<v4l2_ctrl_hevc_ext_sps_st_rps> signalled;
    std::vector<HevcStRps> derived;
    std::vector<v4l2_ctrl_hevc_ext_sps_lt_rps> longTerm;
};

struct HevcSps {
    v4l2_ctrl_hevc_sps v4l2{};
    // The visible rectangle of the coded picture.
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t cropLeft = 0;
    uint32_t cropTop = 0;
    uint32_t log2MaxPicOrderCntLsb = 4;
    uint32_t log2MinCbSize = 3;
    uint32_t log2CtbSize = 6;
    uint32_t maxSubLayersMinus1 = 0;
    bool scalingListEnabled = false;
    bool sampleAdaptiveOffsetEnabled = false;
    bool longTermRefPicsPresent = false;
    bool temporalMvpEnabled = false;
    // The scaling lists the SPS carries, or the default ones.
    v4l2_ctrl_hevc_scaling_matrix scaling{};

    HevcSpsRps rps;

    // The size the driver decodes: the coded picture, without the cropping,
    // in whole coding tree blocks.
    uint32_t codedWidth() const {
        return (v4l2.pic_width_in_luma_samples + (1u << log2CtbSize) - 1) >> log2CtbSize
               << log2CtbSize;
    }
    uint32_t codedHeight() const {
        return (v4l2.pic_height_in_luma_samples + (1u << log2CtbSize) - 1) >> log2CtbSize
               << log2CtbSize;
    }
    // Whether a picture of the NAL unit type stays in the picture buffer as a
    // reference: the "_R" types and the intra random access ones.
    static bool isReference(uint8_t nalUnitType) {
        return (nalUnitType <= kHevcRaslR && (nalUnitType & 1)) ||
               (nalUnitType >= kHevcBlaWLp && nalUnitType <= 23);
    }
};

struct HevcPps {
    v4l2_ctrl_hevc_pps v4l2{};
    // The sequence parameter set the PPS belongs to.
    uint8_t spsId = 0;
    bool dependentSliceSegmentsEnabled = false;
    bool outputFlagPresent = false;
    bool cabacInitPresent = false;
    uint32_t numRefIdxL0DefaultActiveMinus1 = 0;
    uint32_t numRefIdxL1DefaultActiveMinus1 = 0;
    bool weightedPred = false;
    bool weightedBipred = false;
    bool deblockingFilterOverrideEnabled = false;
    bool ppsDeblockingFilterDisabled = false;
    bool listsModificationPresent = false;
    bool sliceSegmentHeaderExtensionPresent = false;
    uint32_t log2ParallelMergeLevelMinus2 = 0;
    // The scaling lists the PPS carries, when it carries any.
    bool hasScalingList = false;
    v4l2_ctrl_hevc_scaling_matrix scaling{};
};

// The slice segment header as far as the decoded picture buffer and the
// driver's controls need it (7.3.6.1), parsed up to slice_qp_delta.
struct HevcSliceHeader {
    uint8_t nalUnitType = 0;
    uint8_t nuhTemporalIdPlus1 = 1;
    bool firstSliceSegmentInPic = true;
    bool noOutputOfPriorPics = false;
    uint8_t ppsId = 0;
    bool dependentSliceSegment = false;
    uint32_t sliceSegmentAddr = 0;
    uint8_t sliceType = V4L2_HEVC_SLICE_TYPE_I;
    bool picOutputFlag = true;
    uint16_t picOrderCntLsb = 0;

    // The short term reference picture set of the picture: taken from the
    // SPS, or signalled in the slice header, where it may be predicted from
    // one of the SPS (inter_ref_pic_set_prediction_flag).
    bool stRpsFromSps = false;
    uint8_t stRpsIdx = 0;
    // The entries of the reference picture sets the picture refers to, short
    // and long term: NumPicTotalCurr.
    uint32_t numPicTotalCurr = 0;
    bool interRefPicSetPredictionFlag = false;
    uint8_t deltaIdxMinus1 = 0;
    bool deltaRpsSign = false;
    uint32_t absDeltaRpsMinus1 = 0;
    // For a predicted set: one bit for each entry of the reference set and
    // the extra one.
    uint32_t usedByCurrPicFlags = 0;
    uint32_t useDeltaFlags = 0;
    // For a set signalled in the slice.
    HevcStRps stRps;

    // The long term references the picture names.
    struct LongTerm {
        uint16_t pocLsbLt = 0;
        bool usedByCurrPicLt = false;
        bool deltaPocMsbPresentFlag = false;
        uint32_t deltaPocMsbCycleLt = 0;
    };
    std::array<LongTerm, kHevcMaxRefPics> longTerm{};
    uint32_t numLongTerm = 0;

    bool sliceTemporalMvpEnabledFlag = false;
    bool sliceSaoLumaFlag = false;
    bool sliceSaoChromaFlag = false;
    bool numRefIdxActiveOverrideFlag = false;
    uint8_t numRefIdxL0ActiveMinus1 = 0;
    uint8_t numRefIdxL1ActiveMinus1 = 0;
    bool refPicListModificationL0Flag = false;
    bool refPicListModificationL1Flag = false;
    uint8_t listEntryL0[kHevcMaxRefPics] = {};
    uint8_t listEntryL1[kHevcMaxRefPics] = {};
    bool mvdL1ZeroFlag = false;
    bool cabacInitFlag = false;
    bool collocatedFromL0Flag = true;
    uint8_t collocatedRefIdx = 0;
    // pred_weight_table()
    bool hasPredWeightTable = false;
    uint8_t lumaLog2WeightDenom = 0;
    int8_t deltaChromaLog2WeightDenom = 0;
    struct PredWeight {
        bool lumaWeightLxFlag = false;
        bool chromaWeightLxFlag = false;
        int8_t deltaLumaWeightLx = 0;
        int8_t lumaOffsetLx = 0;
        int8_t deltaChromaWeightLx[2] = {};
        int8_t chromaOffsetLx[2] = {};
    };
    std::array<PredWeight, kHevcMaxRefPics> l0{}, l1{};
    uint8_t fiveMinusMaxNumMergeCand = 0;
    int8_t sliceQpDelta = 0;

    // The size of the header in bits, from the first bit after the NAL unit
    // header up to and including slice_qp_delta, and the offset of the slice
    // segment data in the NAL unit, where the emulation prevention bytes
    // count.
    uint32_t headerBitSize = 0;
    uint32_t dataByteOffset = 0;

    bool isReference() const { return HevcSps::isReference(nalUnitType); }
    bool isIdr() const { return nalUnitType == kHevcIdrWRadl || nalUnitType == kHevcIdrNlp; }
    bool isIrap() const {
        return nalUnitType >= kHevcBlaWLp && nalUnitType <= kHevcCra;
    }
    bool isRasl() const { return nalUnitType == kHevcRaslN || nalUnitType == kHevcRaslR; }
};

// Parse the NAL units of a SPS and of a PPS (the two header bytes included),
// and the slice segment header of a NAL unit (7.3.6.1) up to slice_qp_delta.
// They return false for a malformed unit or one the decoder cannot take:
// a stream with sub-layers, range extensions, a separate colour plane, or a
// picture that is not 4:2:0.
bool parseHevcSps(const uint8_t* nal, size_t size, HevcSps* out);
bool parseHevcPps(const uint8_t* nal, size_t size, const HevcSps& sps, HevcPps* out);
bool parseHevcSliceHeader(const uint8_t* nal, size_t size, const HevcSps& sps, const HevcPps& pps,
                          HevcSliceHeader* out);

// 7-61 to 7-66: the short term reference picture set a slice header
// predicts from |ref|, shifted by deltaRps, with the used_by_curr_pic_flag
// and use_delta_flag bits of the slice header (bit n for entry n, the last
// bit for the shift itself).
void predictStRps(const HevcStRps& ref, int32_t deltaRps, uint32_t usedByCurrPic,
                  uint32_t useDeltaFlag, HevcStRps* out);

// The reference picture set the slice header names, derived: the one of the
// SPS, the one it carries, or the one it predicts from a set of the SPS
// (7-60 to 7-66). Returns false when the stream is inconsistent.
bool deriveSliceRps(const HevcSps& sps, const HevcSliceHeader& slice, HevcStRps* out);

// The V4L2 scaling matrix of a picture: the lists of its PPS, else those of
// its SPS, else the default lists.
void assembleHevcScalingMatrix(const HevcSps& sps, const HevcPps& pps,
                               v4l2_ctrl_hevc_scaling_matrix* out);

}  // namespace android::hardware::rockchip::media
