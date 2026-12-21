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

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct native_handle;

#define GRALLOCINFO_MAX_PLANES 4

/* Values of android.hardware.graphics.common.ChromaSiting. */
enum grallocinfo_chroma_siting {
    GRALLOCINFO_CHROMA_SITED_NONE = 0,
    GRALLOCINFO_CHROMA_SITED_UNKNOWN = 1,
    GRALLOCINFO_CHROMA_SITED_INTERSTITIAL = 2,
    GRALLOCINFO_CHROMA_COSITED_HORIZONTAL = 3,
    GRALLOCINFO_CHROMA_COSITED_VERTICAL = 4,
    GRALLOCINFO_CHROMA_COSITED_BOTH = 5,
};

/* What a GPU driver needs to import a gralloc buffer as a texture, taken from
 * the mapper's metadata of the buffer. */
struct grallocinfo_buffer {
    /* DRM format and modifier of the buffer. */
    uint32_t fourcc;
    uint64_t modifier;

    /* Planes, in bytes from the start of their dma-buf.  A plane that starts
     * at offset 0 after the first one lives in the next dma-buf of the
     * native handle. */
    uint32_t num_planes;
    uint32_t strides[GRALLOCINFO_MAX_PLANES];
    uint32_t offsets[GRALLOCINFO_MAX_PLANES];

    /* android.hardware.graphics.common.ChromaSiting and V1_2.Dataspace.
     * When the mapper has no color information for the buffer the values are
     * GRALLOCINFO_CHROMA_SITED_INTERSTITIAL and 0 (unknown). */
    int32_t chroma_siting;
    int32_t dataspace;
};

/* Describes a gralloc buffer.  Returns 0, or a negative errno when the mapper
 * cannot describe it. */
int grallocinfo_get(const struct native_handle* handle, struct grallocinfo_buffer* out);

#ifdef __cplusplus
}
#endif
