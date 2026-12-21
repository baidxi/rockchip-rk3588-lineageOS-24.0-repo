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

#define LOG_TAG "grallocinfo"

#include <grallocinfo/grallocinfo.h>

#include <ui/GraphicBufferMapper.h>
#include <ui/GraphicTypes.h>

#include <errno.h>
#include <vector>

// The graphics buffers of this device come from minigbm's allocator, and only
// its mapper knows their DRM format and plane layout: the native handle does
// not carry them.  This library answers that question for the Mesa EGL
// driver, which is built with the NDK and so cannot call the C++ API of
// libui itself.

using android::GraphicBufferMapper;
using android::OK;
using android::ui::ChromaSiting;
using android::ui::Dataspace;
using android::ui::PlaneLayout;

int grallocinfo_get(const native_handle* handle, grallocinfo_buffer* out) {
    if (handle == nullptr || out == nullptr) {
        return -EINVAL;
    }

    GraphicBufferMapper& mapper = GraphicBufferMapper::get();

    uint32_t fourcc = 0;
    uint64_t modifier = 0;
    if (mapper.getPixelFormatFourCC(handle, &fourcc) != OK ||
        mapper.getPixelFormatModifier(handle, &modifier) != OK) {
        return -EINVAL;
    }

    std::vector<PlaneLayout> layouts;
    if (mapper.getPlaneLayouts(handle, &layouts) != OK) {
        return -EINVAL;
    }
    if (layouts.empty() || layouts.size() > GRALLOCINFO_MAX_PLANES) {
        return -EINVAL;
    }

    *out = {};
    out->fourcc = fourcc;
    out->modifier = modifier;
    out->num_planes = layouts.size();
    for (size_t i = 0; i < layouts.size(); i++) {
        out->offsets[i] = layouts[i].offsetInBytes;
        out->strides[i] = layouts[i].strideInBytes;
    }

    out->chroma_siting = GRALLOCINFO_CHROMA_SITED_INTERSTITIAL;
    out->dataspace = 0;

    // The color information is optional.
    ChromaSiting chroma_siting;
    if (mapper.getChromaSiting(handle, &chroma_siting) == OK) {
        out->chroma_siting = static_cast<int32_t>(chroma_siting);
    }
    Dataspace dataspace;
    if (mapper.getDataspace(handle, &dataspace) == OK) {
        out->dataspace = static_cast<int32_t>(dataspace);
    }

    return 0;
}
