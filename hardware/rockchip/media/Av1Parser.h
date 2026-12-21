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
#include <memory>
#include <vector>

#include "src/buffer_pool.h"
#include "src/decoder_state.h"
#include "src/internal_frame_buffer_list.h"
#include "src/obu_parser.h"
#include "src/utils/types.h"

namespace android::hardware::rockchip::media {

// An AV1 sequence header as the stateless V4L2 controls of the driver
// describe it.
struct Av1Sequence {
    v4l2_ctrl_av1_sequence control{};
    uint32_t maxWidth = 0;
    uint32_t maxHeight = 0;
    uint8_t bitDepth = 8;
    bool monochrome = false;
    uint8_t subsamplingX = 0;
    uint8_t subsamplingY = 0;
    bool filmGrainParamsPresent = false;
};

// One frame parsed from an access unit, with the controls the hantro AV1
// decoder takes and the tile data of its bitstream buffer.
struct Av1Frame {
    v4l2_ctrl_av1_frame frame{};
    v4l2_ctrl_av1_film_grain filmGrain{};
    // One entry per tile, in bitstream order (row-major); the offsets point
    // into tileData.
    std::vector<v4l2_ctrl_av1_tile_group_entry> tileGroupEntries;
    // The tile payloads of the frame, concatenated: the bitstream buffer the
    // driver receives.
    std::vector<uint8_t> tileData;
    // A show_existing_frame header: no tiles, show reference slot
    // |frameToShow| instead of decoding.
    bool showExistingFrame = false;
    int frameToShow = -1;
    bool showFrame = false;
    bool intraFrame = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t upscaledWidth = 0;
    uint32_t orderHint = 0;
    uint8_t refreshFrameFlags = 0;
    // A new sequence header arrived in this access unit (the reference frames
    // of libgav1 were cleared).
    bool sequenceChanged = false;
    // The libgav1 buffer of the frame; commit() hands it to
    // DecoderState::UpdateReferenceFrames() once the frame is decoded.
    libgav1::RefCountedBufferPtr buffer;
};

// Parses AV1 access units with the OBU parser of libgav1 (libgav1_parser) and
// turns each frame into the stateless V4L2 controls of the AV1 decoder of the
// SoC.  Only the bitstream syntax is parsed here: the driver decodes the
// tiles.
class Av1Parser {
  public:
    Av1Parser();
    ~Av1Parser();

    // Forgets the reference frames (flush); the sequence header is kept so
    // that a stream that continues with a key frame and no new sequence
    // header parses.
    void reset();

    // Starts parsing one input buffer; the previous one must be consumed.
    // The data must stay valid until the next begin() or reset().
    void begin(const uint8_t* data, size_t size);

    // Parses the next frame of the input buffer into |frame|.  Returns false
    // at the end of the buffer or on a bitstream error (error() tells which).
    // Sequence headers and metadata without a frame are consumed.
    bool next(Av1Frame* frame);

    // Records the reference updates of a frame that decoded.
    void commit(const Av1Frame& frame);

    const Av1Sequence& sequence() const { return mSequence; }
    bool hasSequence() const { return mHasSequenceHeader; }
    bool error() const { return mError; }

    // The state of the reference frame slots before the frame parsed last is
    // applied: whether slot |slot| holds a valid reference and its order
    // hint.
    bool referenceSlotValid(int slot) const {
        return slot >= 0 && slot < static_cast<int>(mDecoderState.reference_frame.size()) &&
               mDecoderState.reference_frame[slot] != nullptr;
    }
    uint8_t referenceOrderHint(int slot) const {
        return slot >= 0 && slot < static_cast<int>(mDecoderState.reference_order_hint.size())
                       ? mDecoderState.reference_order_hint[slot]
                       : 0;
    }

  private:
    libgav1::InternalFrameBufferList mBufferList;
    libgav1::BufferPool mBufferPool;
    libgav1::DecoderState mDecoderState;
    std::unique_ptr<libgav1::ObuParser> mParser;
    libgav1::ObuSequenceHeader mSequenceHeader{};
    bool mHasSequenceHeader = false;
    Av1Sequence mSequence;
    bool mError = false;
};

}  // namespace android::hardware::rockchip::media
