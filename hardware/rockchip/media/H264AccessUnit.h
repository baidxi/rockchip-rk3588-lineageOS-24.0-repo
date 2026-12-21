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

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "H264Parser.h"

namespace android::hardware::rockchip::media {

// The parameter sets a stream has signalled so far, by their ids.
class H264ParameterSets {
  public:
    const H264Sps* sps(uint8_t id) const { return mHaveSps[id] ? &mSps[id] : nullptr; }
    const H264Pps* pps(uint8_t id) const { return mHavePps[id] ? &mPps[id] : nullptr; }
    void set(const H264Sps& sps);
    void set(const H264Pps& pps);
    void clear();

  private:
    std::array<H264Sps, 32> mSps{};
    std::array<H264Pps, 256> mPps{};
    std::array<bool, 32> mHaveSps{};
    std::array<bool, 256> mHavePps{};
};

// One access unit of an Annex-B byte stream.
struct H264AccessUnit {
    // The unit from the start code of its first NAL unit: what the decoder
    // takes as it is.
    const uint8_t* data = nullptr;
    size_t size = 0;
    // The picture the unit carries, when it has slices: the header of its
    // first slice, and the parameter sets the slice refers to.  They are null
    // for a malformed slice or one whose parameter sets have not arrived.
    bool hasPicture = false;
    H264SliceHeader slice;
    const H264Sps* sps = nullptr;
    const H264Pps* pps = nullptr;
};

// Walks the access units of one buffer of an Annex-B byte stream.  A buffer
// holds whole access units: its last one ends with the buffer.  A unit ends
// where the next begins, at a non-VCL NAL unit following slices or at a slice
// that starts a picture.
class H264AccessUnitReader {
  public:
    H264AccessUnitReader(const uint8_t* data, size_t size, H264ParameterSets* parameterSets);
    // The next access unit, or false at the end of the buffer.  The parameter
    // sets the buffer carries are stored before the units that follow them are
    // returned.
    bool next(H264AccessUnit* unit);

  private:
    // Whether the slice starts a picture, i.e. begins at macroblock 0.
    static bool startsPicture(const uint8_t* nal, size_t size);
    static const uint8_t* findStartCode(const uint8_t* from, const uint8_t* to);
    // The NAL unit after a start code, which may have leading zero bytes.
    static const uint8_t* nalStart(const uint8_t* startCode);

    // Moves on to the NAL unit after the current one, if any.
    void advance();
    // Takes the current NAL unit into the unit being read.
    void take();
    // Completes the unit being read, which ends at |end|.
    void finish(H264AccessUnit* unit, const uint8_t* end);

    const uint8_t* const mData;
    const size_t mSize;
    H264ParameterSets* const mParameterSets;

    // The current NAL unit: the start code it begins with and the end of its
    // bytes, or a null start code once the buffer is exhausted.
    const uint8_t* mNalStartCode;
    const uint8_t* mNalEnd;
    // A unit completed behind the one last returned.
    std::optional<H264AccessUnit> mPending;

    // The unit being read: the start code of its first NAL unit, and its
    // first slice if it has one.
    const uint8_t* mUnitStart = nullptr;
    bool mHasSlice = false;
    const uint8_t* mSliceNal = nullptr;
    size_t mSliceNalSize = 0;
};

}  // namespace android::hardware::rockchip::media
