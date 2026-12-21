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

#define LOG_TAG "Av1Parser"
// #define LOG_NDEBUG 0

#include "Av1Parser.h"

#include <log/log.h>

#include <algorithm>
#include <cstring>
#include <new>

namespace android::hardware::rockchip::media {

namespace {

// The sequence header as the V4L2 stateless AV1 sequence control describes
// it.
Av1Sequence makeSequence(const libgav1::ObuSequenceHeader& s) {
    Av1Sequence out;
    uint32_t flags = 0;
    if (s.still_picture) flags |= V4L2_AV1_SEQUENCE_FLAG_STILL_PICTURE;
    if (s.use_128x128_superblock) flags |= V4L2_AV1_SEQUENCE_FLAG_USE_128X128_SUPERBLOCK;
    if (s.enable_filter_intra) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_FILTER_INTRA;
    if (s.enable_intra_edge_filter) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_INTRA_EDGE_FILTER;
    if (s.enable_interintra_compound) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_INTERINTRA_COMPOUND;
    if (s.enable_masked_compound) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_MASKED_COMPOUND;
    if (s.enable_warped_motion) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_WARPED_MOTION;
    if (s.enable_dual_filter) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_DUAL_FILTER;
    if (s.enable_order_hint) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_ORDER_HINT;
    if (s.enable_jnt_comp) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_JNT_COMP;
    if (s.enable_ref_frame_mvs) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_REF_FRAME_MVS;
    if (s.enable_superres) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_SUPERRES;
    if (s.enable_cdef) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_CDEF;
    if (s.enable_restoration) flags |= V4L2_AV1_SEQUENCE_FLAG_ENABLE_RESTORATION;
    if (s.color_config.is_monochrome) flags |= V4L2_AV1_SEQUENCE_FLAG_MONO_CHROME;
    if (s.color_config.color_range == libgav1::kColorRangeFull) {
        flags |= V4L2_AV1_SEQUENCE_FLAG_COLOR_RANGE;
    }
    if (s.color_config.subsampling_x) flags |= V4L2_AV1_SEQUENCE_FLAG_SUBSAMPLING_X;
    if (s.color_config.subsampling_y) flags |= V4L2_AV1_SEQUENCE_FLAG_SUBSAMPLING_Y;
    if (s.film_grain_params_present) flags |= V4L2_AV1_SEQUENCE_FLAG_FILM_GRAIN_PARAMS_PRESENT;
    if (s.color_config.separate_uv_delta_q) {
        flags |= V4L2_AV1_SEQUENCE_FLAG_SEPARATE_UV_DELTA_Q;
    }

    out.control.flags = flags;
    out.control.seq_profile = static_cast<uint8_t>(s.profile);
    out.control.order_hint_bits = static_cast<uint8_t>(s.order_hint_bits);
    out.control.bit_depth = static_cast<uint8_t>(s.color_config.bitdepth);
    out.control.max_frame_width_minus_1 =
            static_cast<uint16_t>(std::clamp(s.max_frame_width - 1, 0, 65535));
    out.control.max_frame_height_minus_1 =
            static_cast<uint16_t>(std::clamp(s.max_frame_height - 1, 0, 65535));
    out.maxWidth = static_cast<uint32_t>(std::max(s.max_frame_width, 0));
    out.maxHeight = static_cast<uint32_t>(std::max(s.max_frame_height, 0));
    out.bitDepth = static_cast<uint8_t>(s.color_config.bitdepth);
    out.monochrome = s.color_config.is_monochrome;
    out.subsamplingX = static_cast<uint8_t>(s.color_config.subsampling_x);
    out.subsamplingY = static_cast<uint8_t>(s.color_config.subsampling_y);
    out.filmGrainParamsPresent = s.film_grain_params_present;
    return out;
}

uint32_t frameFlags(const libgav1::ObuFrameHeader& f) {
    uint32_t flags = 0;
    if (f.show_frame) flags |= V4L2_AV1_FRAME_FLAG_SHOW_FRAME;
    if (f.showable_frame) flags |= V4L2_AV1_FRAME_FLAG_SHOWABLE_FRAME;
    if (f.error_resilient_mode) flags |= V4L2_AV1_FRAME_FLAG_ERROR_RESILIENT_MODE;
    if (!f.enable_cdf_update) flags |= V4L2_AV1_FRAME_FLAG_DISABLE_CDF_UPDATE;
    if (f.allow_screen_content_tools) flags |= V4L2_AV1_FRAME_FLAG_ALLOW_SCREEN_CONTENT_TOOLS;
    if (f.force_integer_mv) flags |= V4L2_AV1_FRAME_FLAG_FORCE_INTEGER_MV;
    if (f.allow_intrabc) flags |= V4L2_AV1_FRAME_FLAG_ALLOW_INTRABC;
    if (f.use_superres) flags |= V4L2_AV1_FRAME_FLAG_USE_SUPERRES;
    if (f.allow_high_precision_mv) flags |= V4L2_AV1_FRAME_FLAG_ALLOW_HIGH_PRECISION_MV;
    if (f.is_motion_mode_switchable) flags |= V4L2_AV1_FRAME_FLAG_IS_MOTION_MODE_SWITCHABLE;
    if (f.use_ref_frame_mvs) flags |= V4L2_AV1_FRAME_FLAG_USE_REF_FRAME_MVS;
    if (!f.enable_frame_end_update_cdf) {
        flags |= V4L2_AV1_FRAME_FLAG_DISABLE_FRAME_END_UPDATE_CDF;
    }
    if (f.allow_warped_motion) flags |= V4L2_AV1_FRAME_FLAG_ALLOW_WARPED_MOTION;
    if (f.reference_mode_select) flags |= V4L2_AV1_FRAME_FLAG_REFERENCE_SELECT;
    if (f.reduced_tx_set) flags |= V4L2_AV1_FRAME_FLAG_REDUCED_TX_SET;
    if (f.skip_mode_present) {
        flags |= V4L2_AV1_FRAME_FLAG_SKIP_MODE_PRESENT | V4L2_AV1_FRAME_FLAG_SKIP_MODE_ALLOWED;
    }
    if (f.frame_size_override_flag) flags |= V4L2_AV1_FRAME_FLAG_FRAME_SIZE_OVERRIDE;
    if (f.frame_refs_short_signaling) flags |= V4L2_AV1_FRAME_FLAG_FRAME_REFS_SHORT_SIGNALING;
    return flags;
}

v4l2_av1_frame_restoration_type restorationType(libgav1::LoopRestorationType type) {
    switch (type) {
        case libgav1::kLoopRestorationTypeWiener:
            return V4L2_AV1_FRAME_RESTORE_WIENER;
        case libgav1::kLoopRestorationTypeSgrProj:
            return V4L2_AV1_FRAME_RESTORE_SGRPROJ;
        case libgav1::kLoopRestorationTypeSwitchable:
            return V4L2_AV1_FRAME_RESTORE_SWITCHABLE;
        case libgav1::kLoopRestorationTypeNone:
        default:
            return V4L2_AV1_FRAME_RESTORE_NONE;
    }
}

// The frame header OBU as the V4L2 stateless AV1 frame control describes it.
// The reference timestamps are filled in by the decoder, which owns the frame
// buffers.
void fillFrame(const libgav1::ObuFrameHeader& f, const Av1Sequence& seq,
               v4l2_ctrl_av1_frame* out) {
    const int coeffShift = seq.bitDepth - 8;

    out->flags = frameFlags(f);
    out->frame_type = static_cast<v4l2_av1_frame_type>(f.frame_type);
    out->order_hint = f.order_hint;
    out->upscaled_width = static_cast<uint32_t>(std::max(f.upscaled_width, 0));
    out->interpolation_filter =
            static_cast<v4l2_av1_interpolation_filter>(f.interpolation_filter);
    out->tx_mode = static_cast<v4l2_av1_tx_mode>(f.tx_mode);
    out->frame_width_minus_1 = static_cast<uint32_t>(std::max(f.width - 1, 0));
    out->frame_height_minus_1 = static_cast<uint32_t>(std::max(f.height - 1, 0));
    out->render_width_minus_1 = static_cast<uint16_t>(std::clamp(f.render_width - 1, 0, 65535));
    out->render_height_minus_1 = static_cast<uint16_t>(std::clamp(f.render_height - 1, 0, 65535));
    out->current_frame_id = f.current_frame_id;
    for (int i = 0; i < libgav1::kMaxOperatingPoints && i < V4L2_AV1_MAX_OPERATING_POINTS; i++) {
        out->buffer_removal_time[i] = f.buffer_removal_time[i];
    }
    for (int i = 0; i < V4L2_AV1_REFS_PER_FRAME; i++) {
        const int8_t index = f.reference_frame_index[i];
        out->ref_frame_idx[i] = index >= 0 ? index : 0;
    }
    out->refresh_frame_flags = f.refresh_frame_flags;
    out->primary_ref_frame = static_cast<uint8_t>(std::clamp<int>(f.primary_reference_frame, 0,
                                                                 V4L2_AV1_REFS_PER_FRAME));
    out->skip_mode_frame[0] = static_cast<uint8_t>(f.skip_mode_frame[0]);
    out->skip_mode_frame[1] = static_cast<uint8_t>(f.skip_mode_frame[1]);

    // Segmentation.
    const libgav1::Segmentation& seg = f.segmentation;
    v4l2_av1_segmentation& vseg = out->segmentation;
    vseg.flags = 0;
    if (seg.enabled) vseg.flags |= V4L2_AV1_SEGMENTATION_FLAG_ENABLED;
    if (seg.update_map) vseg.flags |= V4L2_AV1_SEGMENTATION_FLAG_UPDATE_MAP;
    if (seg.temporal_update) vseg.flags |= V4L2_AV1_SEGMENTATION_FLAG_TEMPORAL_UPDATE;
    if (seg.update_data) vseg.flags |= V4L2_AV1_SEGMENTATION_FLAG_UPDATE_DATA;
    if (seg.segment_id_pre_skip) vseg.flags |= V4L2_AV1_SEGMENTATION_FLAG_SEG_ID_PRE_SKIP;
    vseg.last_active_seg_id = static_cast<uint8_t>(std::max<int>(seg.last_active_segment_id, 0));
    for (int i = 0; i < V4L2_AV1_MAX_SEGMENTS; i++) {
        uint8_t enabled = 0;
        for (int j = 0; j < V4L2_AV1_SEG_LVL_MAX; j++) {
            if (seg.feature_enabled[i][j]) enabled |= V4L2_AV1_SEGMENT_FEATURE_ENABLED(j);
            vseg.feature_data[i][j] = seg.feature_data[i][j];
        }
        vseg.feature_enabled[i] = enabled;
    }

    // Loop filter.
    const libgav1::LoopFilter& lf = f.loop_filter;
    v4l2_av1_loop_filter& vlf = out->loop_filter;
    vlf.flags = 0;
    if (lf.delta_enabled) vlf.flags |= V4L2_AV1_LOOP_FILTER_FLAG_DELTA_ENABLED;
    if (lf.delta_update) vlf.flags |= V4L2_AV1_LOOP_FILTER_FLAG_DELTA_UPDATE;
    if (f.delta_lf.present) vlf.flags |= V4L2_AV1_LOOP_FILTER_FLAG_DELTA_LF_PRESENT;
    if (f.delta_lf.multi) vlf.flags |= V4L2_AV1_LOOP_FILTER_FLAG_DELTA_LF_MULTI;
    for (int i = 0; i < libgav1::kFrameLfCount && i < 4; i++) {
        vlf.level[i] = static_cast<uint8_t>(std::max<int8_t>(lf.level[i], 0));
    }
    vlf.sharpness = static_cast<uint8_t>(std::max<int8_t>(lf.sharpness, 0));
    for (int i = 0; i < V4L2_AV1_TOTAL_REFS_PER_FRAME; i++) vlf.ref_deltas[i] = lf.ref_deltas[i];
    for (int i = 0; i < 2; i++) vlf.mode_deltas[i] = lf.mode_deltas[i];
    vlf.delta_lf_res = f.delta_lf.scale;

    // Quantization.
    const libgav1::QuantizerParameters& q = f.quantizer;
    v4l2_av1_quantization& vq = out->quantization;
    vq.flags = 0;
    if (seq.subsamplingX && seq.subsamplingY && !seq.monochrome &&
        (q.delta_dc[1] != q.delta_dc[2] || q.delta_ac[1] != q.delta_ac[2])) {
        vq.flags |= V4L2_AV1_QUANTIZATION_FLAG_DIFF_UV_DELTA;
    }
    if (q.use_matrix) vq.flags |= V4L2_AV1_QUANTIZATION_FLAG_USING_QMATRIX;
    if (f.delta_q.present) vq.flags |= V4L2_AV1_QUANTIZATION_FLAG_DELTA_Q_PRESENT;
    vq.base_q_idx = q.base_index;
    vq.delta_q_y_dc = q.delta_dc[0];
    vq.delta_q_u_dc = q.delta_dc[1];
    vq.delta_q_u_ac = q.delta_ac[1];
    vq.delta_q_v_dc = q.delta_dc[2];
    vq.delta_q_v_ac = q.delta_ac[2];
    vq.qm_y = static_cast<uint8_t>(std::clamp<int>(q.matrix_level[0], 0, 255));
    vq.qm_u = static_cast<uint8_t>(std::clamp<int>(q.matrix_level[1], 0, 255));
    vq.qm_v = static_cast<uint8_t>(std::clamp<int>(q.matrix_level[2], 0, 255));
    vq.delta_q_res = f.delta_q.scale;

    // CDEF.
    const libgav1::Cdef& cdef = f.cdef;
    v4l2_av1_cdef& vc = out->cdef;
    vc.damping_minus_3 = static_cast<uint8_t>(
            std::clamp<int>(cdef.damping - 3 - coeffShift, 0, 3));
    vc.bits = cdef.bits;
    const int cdefStrengths = std::min<int>(1 << cdef.bits, V4L2_AV1_CDEF_MAX);
    for (int i = 0; i < cdefStrengths; i++) {
        vc.y_pri_strength[i] = static_cast<uint8_t>(cdef.y_primary_strength[i] >> coeffShift);
        vc.y_sec_strength[i] = static_cast<uint8_t>(cdef.y_secondary_strength[i] >>
                                                           coeffShift);
        vc.uv_pri_strength[i] = static_cast<uint8_t>(cdef.uv_primary_strength[i] >> coeffShift);
        vc.uv_sec_strength[i] = static_cast<uint8_t>(cdef.uv_secondary_strength[i] >>
                                                           coeffShift);
    }

    // Loop restoration.
    const libgav1::LoopRestoration& lr = f.loop_restoration;
    v4l2_av1_loop_restoration& vlr = out->loop_restoration;
    vlr.flags = 0;
    bool usesLr = false;
    bool usesChroma = false;
    for (int i = 0; i < V4L2_AV1_NUM_PLANES_MAX; i++) {
        const v4l2_av1_frame_restoration_type type = restorationType(lr.type[i]);
        vlr.frame_restoration_type[i] = type;
        if (type != V4L2_AV1_FRAME_RESTORE_NONE) {
            usesLr = true;
            if (i > 0) usesChroma = true;
        }
        if (lr.unit_size_log2[i] > 0) {
            vlr.loop_restoration_size[i] = 1u << lr.unit_size_log2[i];
        }
    }
    if (usesLr) {
        vlr.flags |= V4L2_AV1_LOOP_RESTORATION_FLAG_USES_LR;
        vlr.lr_unit_shift = static_cast<uint8_t>(std::max(lr.unit_size_log2[0] - 6, 0));
        vlr.lr_uv_shift = static_cast<uint8_t>(
                std::max(lr.unit_size_log2[0] - lr.unit_size_log2[1], 0));
    }
    if (usesChroma) vlr.flags |= V4L2_AV1_LOOP_RESTORATION_FLAG_USES_CHROMA_LR;

    // Global motion.  The syntax bits is_global, is_rot_zoom and
    // is_translation are what the flags hold.
    for (int ref = 0; ref < V4L2_AV1_TOTAL_REFS_PER_FRAME; ref++) {
        const libgav1::GlobalMotion& gm = f.global_motion[ref];
        v4l2_av1_global_motion& vgm = out->global_motion;
        vgm.type[ref] = static_cast<v4l2_av1_warp_model>(gm.type);
        uint8_t gmFlags = 0;
        if (gm.type != libgav1::kGlobalMotionTransformationTypeIdentity) {
            gmFlags |= V4L2_AV1_GLOBAL_MOTION_FLAG_IS_GLOBAL;
        }
        if (gm.type == libgav1::kGlobalMotionTransformationTypeRotZoom) {
            gmFlags |= V4L2_AV1_GLOBAL_MOTION_FLAG_IS_ROT_ZOOM;
        }
        if (gm.type == libgav1::kGlobalMotionTransformationTypeTranslation) {
            gmFlags |= V4L2_AV1_GLOBAL_MOTION_FLAG_IS_TRANSLATION;
        }
        vgm.flags[ref] = gmFlags;
        for (int i = 0; i < 6; i++) vgm.params[ref][i] = gm.params[i];
    }

    // Tile info.
    const libgav1::TileInfo& ti = f.tile_info;
    v4l2_av1_tile_info& vt = out->tile_info;
    vt.flags = ti.uniform_spacing ? V4L2_AV1_TILE_INFO_FLAG_UNIFORM_TILE_SPACING : 0;
    vt.context_update_tile_id = static_cast<uint8_t>(ti.context_update_id);
    vt.tile_cols = static_cast<uint8_t>(std::min(ti.tile_columns, V4L2_AV1_MAX_TILE_COLS));
    vt.tile_rows = static_cast<uint8_t>(std::min(ti.tile_rows, V4L2_AV1_MAX_TILE_ROWS));
    vt.tile_size_bytes = ti.tile_size_bytes;
    const int sbShift = (seq.control.flags & V4L2_AV1_SEQUENCE_FLAG_USE_128X128_SUPERBLOCK) ? 5 : 4;
    const int cols = vt.tile_cols;
    const int rows = vt.tile_rows;
    for (int i = 0; i <= cols; i++) vt.mi_col_starts[i] = ti.tile_column_start[i];
    for (int i = 0; i <= rows; i++) vt.mi_row_starts[i] = ti.tile_row_start[i];
    for (int i = 0; i < cols; i++) {
        const int start = ti.tile_column_start[i] >> sbShift;
        const int end = (i + 1 == cols) ? ti.sb_columns : (ti.tile_column_start[i + 1] >> sbShift);
        vt.width_in_sbs_minus_1[i] = static_cast<uint32_t>(std::max(end - start - 1, 0));
    }
    for (int i = 0; i < rows; i++) {
        const int start = ti.tile_row_start[i] >> sbShift;
        const int end = (i + 1 == rows) ? ti.sb_rows : (ti.tile_row_start[i + 1] >> sbShift);
        vt.height_in_sbs_minus_1[i] = static_cast<uint32_t>(std::max(end - start - 1, 0));
    }
}

// The film grain parameters as the V4L2 stateless AV1 film grain control
// describes them: the syntax values with the biases of the control added
// again.
void fillFilmGrain(const libgav1::FilmGrainParams& fg, v4l2_ctrl_av1_film_grain* out) {
    *out = {};
    if (!fg.apply_grain) {
        // libgav1 leaves the parameters behind apply_grain zeroed; the
        // control's validator wants them inside their ranges (and the
        // driver ignores everything while the grain is off).
        return;
    }
    uint8_t flags = V4L2_AV1_FILM_GRAIN_FLAG_APPLY_GRAIN;
    if (fg.update_grain) flags |= V4L2_AV1_FILM_GRAIN_FLAG_UPDATE_GRAIN;
    if (fg.chroma_scaling_from_luma) flags |= V4L2_AV1_FILM_GRAIN_FLAG_CHROMA_SCALING_FROM_LUMA;
    if (fg.overlap_flag) flags |= V4L2_AV1_FILM_GRAIN_FLAG_OVERLAP;
    if (fg.clip_to_restricted_range) flags |= V4L2_AV1_FILM_GRAIN_FLAG_CLIP_TO_RESTRICTED_RANGE;
    out->flags = flags;
    out->grain_seed = fg.grain_seed;
    out->film_grain_params_ref_idx =
            static_cast<uint8_t>(fg.update_grain ? 0 : std::clamp(fg.reference_index, 0, 7));
    out->num_y_points = fg.num_y_points;
    out->num_cb_points = fg.num_u_points;
    out->num_cr_points = fg.num_v_points;
    for (int i = 0; i < V4L2_AV1_MAX_NUM_Y_POINTS && i < 14; i++) {
        out->point_y_value[i] = fg.point_y_value[i];
        out->point_y_scaling[i] = fg.point_y_scaling[i];
    }
    for (int i = 0; i < V4L2_AV1_MAX_NUM_CB_POINTS && i < 10; i++) {
        out->point_cb_value[i] = fg.point_u_value[i];
        out->point_cb_scaling[i] = fg.point_u_scaling[i];
        out->point_cr_value[i] = fg.point_v_value[i];
        out->point_cr_scaling[i] = fg.point_v_scaling[i];
    }
    out->grain_scaling_minus_8 =
            static_cast<uint8_t>(std::clamp<int>(fg.chroma_scaling - 8, 0, 3));
    out->ar_coeff_lag = static_cast<uint8_t>(std::clamp<int>(fg.auto_regression_coeff_lag, 0, 3));
    for (int i = 0; i < V4L2_AV1_AR_COEFFS_SIZE; i++) {
        if (i < 24) {
            out->ar_coeffs_y_plus_128[i] =
                    static_cast<uint8_t>(fg.auto_regression_coeff_y[i] + 128);
        }
        out->ar_coeffs_cb_plus_128[i] =
                static_cast<uint8_t>(fg.auto_regression_coeff_u[i] + 128);
        out->ar_coeffs_cr_plus_128[i] =
                static_cast<uint8_t>(fg.auto_regression_coeff_v[i] + 128);
    }
    out->ar_coeff_shift_minus_6 =
            static_cast<uint8_t>(std::clamp<int>(fg.auto_regression_shift - 6, 0, 3));
    out->grain_scale_shift = static_cast<uint8_t>(std::clamp<int>(fg.grain_scale_shift, 0, 3));
    out->cb_mult = static_cast<uint8_t>(fg.u_multiplier + 128);
    out->cb_luma_mult = static_cast<uint8_t>(fg.u_luma_multiplier + 128);
    out->cb_offset = static_cast<uint16_t>(fg.u_offset + 256);
    out->cr_mult = static_cast<uint8_t>(fg.v_multiplier + 128);
    out->cr_luma_mult = static_cast<uint8_t>(fg.v_luma_multiplier + 128);
    out->cr_offset = static_cast<uint16_t>(fg.v_offset + 256);
}

}  // namespace

Av1Parser::Av1Parser()
      : mBufferPool(libgav1::OnInternalFrameBufferSizeChanged,
                    libgav1::GetInternalFrameBuffer,
                    libgav1::ReleaseInternalFrameBuffer, &mBufferList) {}

Av1Parser::~Av1Parser() = default;

void Av1Parser::reset() {
    mParser.reset();
    mDecoderState.ClearReferenceFrames();
    mError = false;
}

void Av1Parser::begin(const uint8_t* data, size_t size) {
    mParser.reset();
    mError = false;
    // libgav1's Allocable deletes the plain operator new; its objects are
    // created with the nothrow one.
    libgav1::ObuParser* parser =
            new (std::nothrow) libgav1::ObuParser(data, size, /*operating_point=*/0, &mBufferPool,
                                                  &mDecoderState);
    if (!parser) {
        mError = true;
        return;
    }
    mParser.reset(parser);
    if (mHasSequenceHeader) mParser->set_sequence_header(mSequenceHeader);
}

bool Av1Parser::next(Av1Frame* frame) {
    if (mError || !mParser) return false;
    while (mParser->HasData()) {
        libgav1::RefCountedBufferPtr current;
        const libgav1::StatusCode status = mParser->ParseOneFrame(&current);
        if (status != libgav1::kStatusOk) {
            ALOGW("AV1: ParseOneFrame failed with status %d", static_cast<int>(status));
            mError = true;
            return false;
        }
        const bool changed = mParser->sequence_header_changed();
        if (changed || !mHasSequenceHeader) {
            mSequenceHeader = mParser->sequence_header();
            mHasSequenceHeader = true;
            mSequence = makeSequence(mSequenceHeader);
        }
        if (!current) {
            // Only a sequence header, metadata or a temporal delimiter: no
            // frame to decode.
            continue;
        }

        const libgav1::ObuFrameHeader& header = mParser->frame_header();
        *frame = Av1Frame{};
        frame->sequenceChanged = changed;
        frame->showExistingFrame = header.show_existing_frame;
        frame->frameToShow = header.frame_to_show;
        frame->showFrame = header.show_frame;
        frame->intraFrame =
                header.frame_type == libgav1::kFrameKey ||
                header.frame_type == libgav1::kFrameIntraOnly;
        // A show_existing_frame carries no size of its own: the frame shown is
        // the reference buffer, whose dimensions libgav1 already knows.
        const libgav1::RefCountedBuffer* geometry = current.get();
        frame->width = static_cast<uint32_t>(std::max(geometry->frame_width(), 0));
        frame->height = static_cast<uint32_t>(std::max(geometry->frame_height(), 0));
        frame->upscaledWidth = static_cast<uint32_t>(std::max(geometry->upscaled_width(), 0));
        frame->buffer = std::move(current);
        frame->orderHint = header.order_hint;
        frame->refreshFrameFlags = header.refresh_frame_flags;

        fillFrame(header, mSequence, &frame->frame);
        fillFilmGrain(header.film_grain_params, &frame->filmGrain);
        for (int i = 0; i < V4L2_AV1_REFS_PER_FRAME; i++) {
            const int index = frame->frame.ref_frame_idx[i];
            frame->frame.order_hints[i + 1] =
                    referenceSlotValid(index) ? referenceOrderHint(index) : 0;
        }

        if (!frame->showExistingFrame) {
            const libgav1::Vector<libgav1::TileBuffer>& tiles = mParser->tile_buffers();
            size_t total = 0;
            for (const libgav1::TileBuffer& tile : tiles) total += tile.size;
            frame->tileData.resize(total);
            frame->tileGroupEntries.resize(tiles.size());
            uint32_t offset = 0;
            const uint32_t tileCols = frame->frame.tile_info.tile_cols;
            for (size_t i = 0; i < tiles.size(); i++) {
                const libgav1::TileBuffer& tile = tiles[i];
                if (tile.size > 0) {
                    memcpy(frame->tileData.data() + offset, tile.data, tile.size);
                }
                v4l2_ctrl_av1_tile_group_entry& entry = frame->tileGroupEntries[i];
                entry.tile_offset = offset;
                entry.tile_size = static_cast<uint32_t>(tile.size);
                entry.tile_row = tileCols != 0 ? static_cast<uint32_t>(i / tileCols) : 0;
                entry.tile_col = tileCols != 0 ? static_cast<uint32_t>(i % tileCols) : 0;
                offset += static_cast<uint32_t>(tile.size);
            }
        }
        return true;
    }
    return false;
}

void Av1Parser::commit(const Av1Frame& frame) {
    if (!frame.buffer) return;
    mDecoderState.UpdateReferenceFrames(frame.buffer, frame.refreshFrameFlags);
}

}  // namespace android::hardware::rockchip::media
