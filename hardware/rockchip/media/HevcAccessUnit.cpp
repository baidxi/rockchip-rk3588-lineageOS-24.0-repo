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

#include "HevcAccessUnit.h"

#include <cstring>
#include <utility>
#include <vector>

namespace android::hardware::rockchip::media {

void HevcParameterSets::set(const HevcSps& sps) {
    const uint8_t id = sps.v4l2.seq_parameter_set_id;
    mSps[id] = sps;
    mHaveSps[id] = true;
}

void HevcParameterSets::set(const HevcPps& pps) {
    const uint8_t id = pps.v4l2.pic_parameter_set_id;
    mPps[id] = pps;
    mHavePps[id] = true;
}

void HevcParameterSets::clear() {
    mHaveSps.fill(false);
    mHavePps.fill(false);
}

// Whether a slice opens a picture: first_slice_segment_in_pic_flag, the
// first bit of its RBSP.
static bool opensPicture(const uint8_t* nal, size_t size);

HevcAccessUnitReader::HevcAccessUnitReader(const uint8_t* data, size_t size,
                                           HevcParameterSets* parameterSets)
      : mData(data), mSize(size), mParameterSets(parameterSets) {
    const uint8_t* const end = mData + mSize;
    mNalStartCode = findStartCode(mData, end);
    mNalEnd = mNalStartCode == end ? nullptr : findStartCode(nalStart(mNalStartCode), end);
    if (mNalStartCode == end) {
        mNalStartCode = nullptr;
    }
}

bool HevcAccessUnitReader::next(HevcAccessUnit* unit) {
    if (mPending) {
        *unit = std::move(*mPending);
        mPending.reset();
        return true;
    }
    while (mNalStartCode != nullptr) {
        const uint8_t* const nal = nalStart(mNalStartCode);
        const size_t nalSize = mNalEnd - nal;
        if (nalSize == 0) {
            // A start code with no NAL unit after it.
            const bool open = mUnitStart != nullptr;
            if (open) {
                finish(unit, mNalStartCode);
            }
            advance();
            if (open) {
                return true;
            }
            continue;
        }
        const bool vcl = isVcl(nal);
        // The unit ends before this NAL unit when it has slices already and
        // this one does not continue their picture.
        const bool endsUnit = mHasSlice && (!vcl || opensPicture(nal, nalSize));
        const bool last = mNalEnd == mData + mSize;
        if (endsUnit) {
            // This NAL unit opens the next unit; if it is the last one, that
            // unit is complete as well.
            finish(unit, mNalStartCode);
            take();
            if (last) {
                HevcAccessUnit next;
                finish(&next, mNalEnd);
                mPending = std::move(next);
            }
            advance();
            return true;
        }
        take();
        if (last) {
            finish(unit, mNalEnd);
            advance();
            return true;
        }
        advance();
    }
    return false;
}


// static
const uint8_t* HevcAccessUnitReader::nalStart(const uint8_t* startCode) {
    const uint8_t* p = startCode;
    while (*p != 1) {
        p++;
    }
    return p + 1;
}

// static
bool HevcAccessUnitReader::isVcl(const uint8_t* nal) {
    return (nal[0] & 0x81) == 0 && (nal[0] >> 1) < 32;
}

// The first bit of a slice segment is first_slice_segment_in_pic_flag.
static bool opensPicture(const uint8_t* nal, size_t size) {
    return size > 2 && (nal[2] & 0x80);
}

// static
const uint8_t* HevcAccessUnitReader::findStartCode(const uint8_t* from, const uint8_t* to) {
    // A start code is 0x000001 in a stream of about random bytes; searching
    // for its 0x01 keeps the scan of a whole picture's slice to a few
    // vectorized passes instead of a byte loop.
    const uint8_t* p = from;
    while (p + 3 <= to) {
        const uint8_t* const one =
                static_cast<const uint8_t*>(memchr(p + 2, 0x01, to - (p + 2)));
        if (one == nullptr) {
            break;
        }
        if (one[-1] == 0x00 && one[-2] == 0x00) {
            // The zero byte of a four byte start code belongs to it too.
            const uint8_t* start = one - 2;
            while (start > from && start[-1] == 0) {
                start--;
            }
            return start;
        }
        p = one + 1;
    }
    return to;
}

void HevcAccessUnitReader::advance() {
    const uint8_t* const end = mData + mSize;
    if (mNalEnd < end) {
        mNalStartCode = mNalEnd;
        mNalEnd = findStartCode(nalStart(mNalStartCode), end);
    } else {
        mNalStartCode = nullptr;
        mNalEnd = nullptr;
    }
}

void HevcAccessUnitReader::take() {
    const uint8_t* const nal = nalStart(mNalStartCode);
    const size_t nalSize = mNalEnd - nal;
    if (mUnitStart == nullptr) {
        mUnitStart = mNalStartCode;
    }
    const uint8_t type = (nal[0] >> 1) & 0x3f;
    if (isVcl(nal)) {
        if (!mHasSlice && type >= kHevcTrailN && type <= kHevcCra) {
            mHasSlice = true;
            mSliceNal = nal;
            mSliceNalSize = nalSize;
        }
        return;
    }
    // A malformed parameter set is left out; the slices that refer to it
    // cannot be decoded.
    const std::vector<uint8_t> rbsp = toRbsp(nal + 2, nalSize >= 2 ? nalSize - 2 : 0);
    if (type == kHevcSpsNal) {
        HevcSps sps;
        if (parseHevcSps(nal, nalSize, &sps)) {
            mParameterSets->set(sps);
        }
    } else if (type == kHevcPpsNal) {
        // The PPS names its SPS, which has to be there already.
        const uint8_t* const p = nal + 2;
        uint8_t bytes[8];
        size_t count = 0;
        for (size_t i = 0; i + 2 < nalSize && count < sizeof(bytes); i++) {
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 3) {
                i += 2;
            }
            bytes[count++] = p[i];
        }
        BitReader reader(bytes, count);
        uint32_t ppsId, spsId;
        if (reader.ue(&ppsId) && reader.ue(&spsId) && spsId < 16 && mParameterSets->sps(spsId)) {
            HevcPps pps;
            if (parseHevcPps(nal, nalSize, *mParameterSets->sps(spsId), &pps)) {
                mParameterSets->set(pps);
            }
        }
    }
}

void HevcAccessUnitReader::finish(HevcAccessUnit* unit, const uint8_t* end) {
    *unit = HevcAccessUnit{};
    if (mUnitStart == nullptr) {
        return;
    }
    unit->data = mUnitStart;
    unit->size = end - mUnitStart;
    unit->hasPicture = mHasSlice;
    const uint8_t* const sliceNal = mSliceNal;
    const size_t sliceNalSize = mSliceNalSize;
    mUnitStart = nullptr;
    mHasSlice = false;
    mSliceNal = nullptr;
    mSliceNalSize = 0;
    if (!unit->hasPicture) {
        return;
    }
    // The parameter sets of the slice are named by its first codes: the
    // PPS, and through it the SPS.
    uint8_t bytes[8];
    size_t count = 0;
    for (size_t i = 2; i + 2 < sliceNalSize && count < sizeof(bytes); i++) {
        if (sliceNal[i] == 0 && sliceNal[i + 1] == 0 && sliceNal[i + 2] == 3) {
            i += 2;
        }
        bytes[count++] = sliceNal[i];
    }
    BitReader reader(bytes, count);
    uint32_t ppsId;
    bool ok = reader.u(1, &ppsId) && ppsId == 1;  // first_slice_segment_in_pic_flag
    if (sliceNal[0] >> 1 >= kHevcBlaWLp) {
        ok = ok && reader.u(1, &ppsId);           // no_output_of_prior_pics_flag
    }
    ok = ok && reader.ue(&ppsId) && ppsId < 64;
    const HevcPps* pps = ok ? mParameterSets->pps(ppsId) : nullptr;
    if (pps == nullptr) {
        return;
    }
    const HevcSps* sps = mParameterSets->sps(pps->spsId);
    if (sps == nullptr) {
        return;
    }
    HevcSliceHeader header;
    if (!parseHevcSliceHeader(sliceNal, sliceNalSize, *sps, *pps, &header)) {
        return;
    }
    unit->slice = std::move(header);
    unit->sps = sps;
    unit->pps = pps;
}

}  // namespace android::hardware::rockchip::media
