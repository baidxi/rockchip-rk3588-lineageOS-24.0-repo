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

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "HevcParser.h"

namespace android::hardware::rockchip::media {

// The parameter sets a stream has signalled so far, by their ids.
class HevcParameterSets {
  public:
    const HevcSps* sps(uint8_t id) const { return mHaveSps[id] ? &mSps[id] : nullptr; }
    const HevcPps* pps(uint8_t id) const { return mHavePps[id] ? &mPps[id] : nullptr; }
    void set(const HevcSps& sps);
    void set(const HevcPps& pps);
    void clear();

  private:
    std::array<HevcSps, 16> mSps{};
    std::array<HevcPps, 64> mPps{};
    std::array<bool, 16> mHaveSps{};
    std::array<bool, 64> mHavePps{};
};

// One access unit of an Annex-B byte stream.
struct HevcAccessUnit {
    // The unit from the start code of its first NAL unit: what the decoder
    // takes as it is.
    const uint8_t* data = nullptr;
    size_t size = 0;
    // The picture the unit carries, when it has slices: the header of its
    // first slice segment, and the parameter sets the slice refers to. They
    // are null for a malformed slice or one whose parameter sets have not
    // arrived.
    bool hasPicture = false;
    HevcSliceHeader slice;
    const HevcSps* sps = nullptr;
    const HevcPps* pps = nullptr;
};

// Walks the access units of one buffer of an Annex-B byte stream. A buffer
// holds whole access units: its last one ends with the buffer. A unit ends
// where the next begins, at a non-VCL NAL unit following slices or at a
// slice that opens a picture.
class HevcAccessUnitReader {
  public:
    HevcAccessUnitReader(const uint8_t* data, size_t size, HevcParameterSets* parameterSets);
    // The next access unit, or false at the end of the buffer. The parameter
    // sets the buffer carries are stored before the units that follow them
    // are returned.
    bool next(HevcAccessUnit* unit);

  private:
    static const uint8_t* findStartCode(const uint8_t* from, const uint8_t* to);
    // The NAL unit after a start code, which may have leading zero bytes.
    static const uint8_t* nalStart(const uint8_t* startCode);
    static bool isVcl(const uint8_t* nal);

    // Moves on to the NAL unit after the current one, if any.
    void advance();
    // Takes the current NAL unit into the unit being read.
    void take();
    // Completes the unit being read, which ends at |end|.
    void finish(HevcAccessUnit* unit, const uint8_t* end);

    const uint8_t* const mData;
    const size_t mSize;
    HevcParameterSets* const mParameterSets;

    // The current NAL unit: the start code it begins with and the end of its
    // bytes, or a null start code once the buffer is exhausted.
    const uint8_t* mNalStartCode;
    const uint8_t* mNalEnd;
    // A unit completed behind the one last returned.
    std::optional<HevcAccessUnit> mPending;

    // The unit being read: the start code of its first NAL unit, and its
    // first slice if it has one.
    const uint8_t* mUnitStart = nullptr;
    bool mHasSlice = false;
    const uint8_t* mSliceNal = nullptr;
    size_t mSliceNalSize = 0;
};

}  // namespace android::hardware::rockchip::media
