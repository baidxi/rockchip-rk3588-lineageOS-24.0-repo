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

#include "H264AccessUnit.h"

#include <cstring>
#include <utility>
#include <vector>

namespace android::hardware::rockchip::media {

void H264ParameterSets::set(const H264Sps& sps) {
    const uint8_t id = static_cast<uint8_t>(sps.v4l2.seq_parameter_set_id);
    mSps[id] = sps;
    mHaveSps[id] = true;
}

void H264ParameterSets::set(const H264Pps& pps) {
    const uint8_t id = static_cast<uint8_t>(pps.v4l2.pic_parameter_set_id);
    mPps[id] = pps;
    mHavePps[id] = true;
}

void H264ParameterSets::clear() {
    mHaveSps.fill(false);
    mHavePps.fill(false);
}

H264AccessUnitReader::H264AccessUnitReader(const uint8_t* data, size_t size,
                                           H264ParameterSets* parameterSets)
      : mData(data), mSize(size), mParameterSets(parameterSets) {
    const uint8_t* const end = mData + mSize;
    mNalStartCode = findStartCode(mData, end);
    mNalEnd = mNalStartCode == end ? nullptr : findStartCode(nalStart(mNalStartCode), end);
    if (mNalStartCode == end) {
        mNalStartCode = nullptr;
    }
}

bool H264AccessUnitReader::next(H264AccessUnit* unit) {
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
        const unsigned type = nal[0] & 0x1f;
        const bool slice = type >= kNalSlice && type <= kNalSliceIdr;
        // The unit ends before this NAL unit when it has slices already and
        // this one does not continue their picture.
        const bool endsUnit = mHasSlice && (!slice || startsPicture(nal, nalSize));
        const bool last = mNalEnd == mData + mSize;
        if (endsUnit) {
            // This NAL unit opens the next unit; if it is the last one, that
            // unit is complete as well.
            finish(unit, mNalStartCode);
            take();
            if (last) {
                H264AccessUnit next;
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
const uint8_t* H264AccessUnitReader::nalStart(const uint8_t* startCode) {
    const uint8_t* p = startCode;
    while (*p != 1) {
        p++;
    }
    return p + 1;
}

// static
bool H264AccessUnitReader::startsPicture(const uint8_t* nal, size_t size) {
    // first_mb_in_slice is the first code of the slice header, within a few
    // bytes of the NAL unit header byte.
    uint8_t rbsp[8];
    size_t rbspSize = 0;
    for (size_t i = 1; i < size && rbspSize < sizeof(rbsp); i++) {
        if (i + 2 < size && nal[i] == 0 && nal[i + 1] == 0 && nal[i + 2] == 3) {
            i += 2;
        }
        rbsp[rbspSize++] = nal[i];
    }
    BitReader reader(rbsp, rbspSize);
    uint32_t firstMacroblock;
    return reader.ue(&firstMacroblock) && firstMacroblock == 0;
}

// static
const uint8_t* H264AccessUnitReader::findStartCode(const uint8_t* from, const uint8_t* to) {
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

void H264AccessUnitReader::advance() {
    const uint8_t* const end = mData + mSize;
    if (mNalEnd < end) {
        mNalStartCode = mNalEnd;
        mNalEnd = findStartCode(nalStart(mNalStartCode), end);
    } else {
        mNalStartCode = nullptr;
        mNalEnd = nullptr;
    }
}

void H264AccessUnitReader::take() {
    const uint8_t* const nal = nalStart(mNalStartCode);
    const size_t nalSize = mNalEnd - nal;
    if (mUnitStart == nullptr) {
        mUnitStart = mNalStartCode;
    }

    const unsigned type = nal[0] & 0x1f;
    if (type >= kNalSlice && type <= kNalSliceIdr) {
        if (!mHasSlice) {
            mHasSlice = true;
            mSliceNal = nal;
            mSliceNalSize = nalSize;
        }
        return;
    }

    // A malformed parameter set is left out; the slices that refer to it
    // cannot be decoded.
    const std::vector<uint8_t> rbsp = toRbsp(nal + 1, nalSize - 1);
    if (type == kNalSps) {
        H264Sps sps;
        if (parseSps(rbsp, &sps)) {
            mParameterSets->set(sps);
        }
    } else if (type == kNalPps) {
        H264Pps pps;
        if (parsePps(rbsp, &pps)) {
            mParameterSets->set(pps);
        }
    }
}

void H264AccessUnitReader::finish(H264AccessUnit* unit, const uint8_t* end) {
    *unit = H264AccessUnit{};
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

    // The parameter sets of the slice are named by its first three codes.
    const std::vector<uint8_t> rbsp = toRbsp(sliceNal + 1, sliceNalSize - 1);
    BitReader reader(rbsp.data(), rbsp.size());
    uint32_t firstMacroblock, sliceType, ppsId;
    if (!reader.ue(&firstMacroblock) || !reader.ue(&sliceType) || !reader.ue(&ppsId) ||
        ppsId > 255) {
        return;
    }
    const H264Pps* pps = mParameterSets->pps(static_cast<uint8_t>(ppsId));
    if (pps == nullptr) {
        return;
    }
    const H264Sps* sps = mParameterSets->sps(static_cast<uint8_t>(pps->v4l2.seq_parameter_set_id));
    if (sps == nullptr) {
        return;
    }
    H264SliceHeader header;
    header.nalUnitType = sliceNal[0] & 0x1f;
    header.nalRefIdc = (sliceNal[0] >> 5) & 3;
    if (!parseSliceHeader(rbsp, *sps, *pps, &header)) {
        return;
    }
    unit->slice = std::move(header);
    unit->sps = sps;
    unit->pps = pps;
}

}  // namespace android::hardware::rockchip::media
