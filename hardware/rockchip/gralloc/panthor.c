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

/*
 * minigbm backend for the panthor kernel driver (Mali CSF, the G610 of the
 * RK3588). The driver only has a render node, so buffers live on the GPU and
 * reach the display as dma-bufs imported by rockchip-drm.
 */

#ifdef DRV_PANTHOR

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <xf86drm.h>

#ifdef __ANDROID__
#include <cutils/properties.h>
#endif

#include "external/panthor_drm.h"

#include "drv_helpers.h"
#include "drv_priv.h"
#include "util.h"

/*
 * The AFBC layout the VOP2 cluster windows decode (and rotate, 90/270
 * degrees, which is the only hardware rotation path of the display
 * controller) and that Panfrost writes when the image is a render target.
 * 16x16 superblocks, sparse payload, YTR colour transform for RGB.
 */
#define PANTHOR_AFBC_MODIFIER                                                                      \
	DRM_FORMAT_MOD_ARM_AFBC(AFBC_FORMAT_MOD_BLOCK_SIZE_16x16 | AFBC_FORMAT_MOD_SPARSE |        \
				AFBC_FORMAT_MOD_YTR)

/* 4 byte per pixel RGB formats that the GPU compresses to AFBC and the VOP2
 * scans out in that layout; the layout below assumes four bytes a pixel.
 */
static bool panthor_afbc_format_supported(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_XRGB8888:
		return true;
	default:
		return false;
	}
}

/*
 * Who gets AFBC: only buffers the GPU renders and the display scans out (and
 * textures the GPU reads).  The CPU, the camera and the video codec hardware
 * expect linear memory, so those uses, and protected buffers, stay linear.
 * vendor.gralloc.afbc=0 forces linear buffers (a switch for testing).
 */
static bool panthor_should_use_afbc(uint32_t width, uint32_t height, uint32_t format,
				    uint64_t use_flags)
{
	const uint64_t linear_only = BO_USE_LINEAR | BO_USE_SW_READ_OFTEN | BO_USE_SW_READ_RARELY |
				     BO_USE_SW_WRITE_OFTEN | BO_USE_SW_WRITE_RARELY |
				     BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE |
				     BO_USE_HW_VIDEO_DECODER | BO_USE_HW_VIDEO_ENCODER |
				     BO_USE_PROTECTED | BO_USE_CURSOR | BO_USE_RENDERSCRIPT |
				     BO_USE_GPU_DATA_BUFFER | BO_USE_SENSOR_DIRECT_DATA |
				     BO_USE_FRONT_RENDERING;
#ifdef __ANDROID__
	char value[PROPERTY_VALUE_MAX] = { 0 };

	if (property_get("vendor.gralloc.afbc", value, "1") <= 0 || strcmp(value, "0") == 0)
		return false;
#endif
	if (use_flags & linear_only)
		return false;
	if ((use_flags & (BO_USE_RENDERING | BO_USE_TEXTURE)) == 0)
		return false;
	/* Only buffers the composer scans out are compressed.  The VOP2's
	 * AFBC windows are also the only ones that rotate, and the client
	 * target that the GPU renders for the client-composed layers has to
	 * be scanned by a plain (Esmart) window so that it does not take a
	 * rotating window away from the layers: HW_COMPOSER is the usage bit
	 * that becomes BO_USE_SCANOUT and the client target does not have it.
	 */
	if ((use_flags & BO_USE_SCANOUT) == 0)
		return false;
	if (!panthor_afbc_format_supported(format))
		return false;
	/* At least one superblock, and the VOP2's AFBC window/line buffer is
	 * limited to 2048 pixels of source width on this generation.
	 */
	if (width < 16 || height < 16 || width > 2048)
		return false;
	return true;
}

static void panthor_afbc_layout(struct bo *bo, uint32_t width, uint32_t height, uint64_t modifier)
{
	const uint32_t pixel_size = 4;
	const uint32_t block_width = 16;
	const uint32_t block_height = 16;
	const uint32_t header_block_size = 16;
	const uint32_t body_block_size = block_width * block_height * pixel_size;
	const uint32_t width_in_blocks = DIV_ROUND_UP(width, block_width);
	const uint32_t height_in_blocks = DIV_ROUND_UP(height, block_height);
	const uint32_t total_blocks = width_in_blocks * height_in_blocks;
	const uint32_t header_plane_size = total_blocks * header_block_size;
	const uint32_t body_plane_offset = ALIGN(header_plane_size, 1024);
	const uint32_t body_plane_size = total_blocks * body_block_size;

	bo->meta.strides[0] = width_in_blocks * block_width * pixel_size;
	bo->meta.sizes[0] = body_plane_offset + body_plane_size;
	bo->meta.offsets[0] = 0;
	bo->meta.total_size = bo->meta.sizes[0];
	bo->meta.format_modifier = modifier;
}

/*
 * In linear layout the VOP2 scans out the 8 and 10 bit RGB formats, the 24
 * bit RGB ones, RGB565 and NV12/NV21.
 */
static const uint32_t render_target_formats[] = { DRM_FORMAT_ABGR8888, DRM_FORMAT_ARGB8888,
	                                           DRM_FORMAT_XBGR8888, DRM_FORMAT_XRGB8888,
	                                           DRM_FORMAT_ABGR2101010,
	                                           DRM_FORMAT_XBGR2101010, DRM_FORMAT_BGR888,
	                                           DRM_FORMAT_RGB565,   DRM_FORMAT_BGR565 };

static const uint32_t texture_only_formats[] = {
	DRM_FORMAT_ABGR16161616F, DRM_FORMAT_XBGR16161616F, DRM_FORMAT_NV12,      DRM_FORMAT_NV21,
	DRM_FORMAT_YVU420_ANDROID, DRM_FORMAT_R8,           DRM_FORMAT_R16,       DRM_FORMAT_GR1616,
	DRM_FORMAT_DEPTH16,	 DRM_FORMAT_DEPTH24,	 DRM_FORMAT_DEPTH24_STENCIL8,
	DRM_FORMAT_DEPTH32,	 DRM_FORMAT_DEPTH32_STENCIL8
};

// No plane shows these: shader and argument buffers, camera and codec data.
static const uint32_t gpu_data_buffer_formats[] = { DRM_FORMAT_R8, DRM_FORMAT_R16,
	                                             DRM_FORMAT_GR1616 };

static int panthor_init(struct driver *drv)
{
	size_t i;

	drv_add_combinations(drv, render_target_formats, ARRAY_SIZE(render_target_formats),
			     &LINEAR_METADATA, BO_USE_RENDER_MASK | BO_USE_SCANOUT);
	drv_add_combinations(drv, texture_only_formats, ARRAY_SIZE(texture_only_formats),
			     &LINEAR_METADATA, BO_USE_TEXTURE_MASK);

	for (i = 0; i < ARRAY_SIZE(gpu_data_buffer_formats); i++) {
		drv_modify_combination(drv, gpu_data_buffer_formats[i], &LINEAR_METADATA,
				       BO_USE_GPU_DATA_BUFFER | BO_USE_SENSOR_DIRECT_DATA |
					   BO_USE_HW_VIDEO_ENCODER | BO_USE_HW_VIDEO_DECODER |
					   BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE);
	}

	drv_modify_combination(drv, DRM_FORMAT_NV12, &LINEAR_METADATA,
			       BO_USE_SCANOUT | BO_USE_HW_VIDEO_DECODER |
				   BO_USE_HW_VIDEO_ENCODER | BO_USE_CAMERA_READ |
				   BO_USE_CAMERA_WRITE);

	return drv_modify_linear_combinations(drv);
}

static int panthor_bo_create_for_modifier(struct bo *bo, uint32_t width, uint32_t height,
					  uint32_t format, uint64_t modifier)
{
	int ret;
	uint32_t stride;
	struct drm_panthor_bo_create bo_create = { 0 };

	if (modifier == DRM_FORMAT_MOD_LINEAR) {
		/* The GPU and the CPU share the buffer: keep rows on cache lines. */
		stride = ALIGN(drv_stride_from_format(format, width, 0), 64);
		drv_bo_from_format(bo, stride, 1, height, format);
	} else if (modifier == PANTHOR_AFBC_MODIFIER) {
		panthor_afbc_layout(bo, width, height, modifier);
	} else {
		return -EINVAL;
	}

	bo_create.size = bo->meta.total_size;
	ret = drmIoctl(bo->drv->fd, DRM_IOCTL_PANTHOR_BO_CREATE, &bo_create);
	if (ret) {
		drv_loge("DRM_IOCTL_PANTHOR_BO_CREATE failed (size=%zu)\n", bo->meta.total_size);
		return -errno;
	}

	bo->handle.u32 = bo_create.handle;

	return 0;
}

static int panthor_bo_create(struct bo *bo, uint32_t width, uint32_t height, uint32_t format,
			     uint64_t use_flags)
{
	struct combination *combo;
	uint64_t modifier;

	combo = drv_get_combination(bo->drv, format, use_flags);
	if (!combo)
		return -EINVAL;

	modifier = combo->metadata.modifier;
	if (panthor_should_use_afbc(width, height, format, use_flags))
		modifier = PANTHOR_AFBC_MODIFIER;

	return panthor_bo_create_for_modifier(bo, width, height, format, modifier);
}

static int panthor_bo_create_with_modifiers(struct bo *bo, uint32_t width, uint32_t height,
					    uint32_t format, const uint64_t *modifiers,
					    uint32_t count)
{
	uint64_t modifier;
	static const uint64_t modifier_order[] = {
		PANTHOR_AFBC_MODIFIER,
		DRM_FORMAT_MOD_LINEAR,
	};

	modifier = drv_pick_modifier(modifiers, count, modifier_order, ARRAY_SIZE(modifier_order));

	return panthor_bo_create_for_modifier(bo, width, height, format, modifier);
}

static void *panthor_bo_map(struct bo *bo, struct vma *vma, uint32_t map_flags)
{
	int ret;
	struct drm_panthor_bo_mmap_offset bo_map = { 0 };

	bo_map.handle = bo->handle.u32;
	ret = drmIoctl(bo->drv->fd, DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET, &bo_map);
	if (ret) {
		drv_loge("DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET failed\n");
		return MAP_FAILED;
	}

	vma->length = bo->meta.total_size;
	return mmap(NULL, bo->meta.total_size, drv_get_prot(map_flags), MAP_SHARED, bo->drv->fd,
		    bo_map.offset);
}

const struct backend backend_panthor = {
	.name = "panthor",
	.init = panthor_init,
	.bo_create = panthor_bo_create,
	.bo_create_with_modifiers = panthor_bo_create_with_modifiers,
	.bo_import = drv_prime_bo_import,
	.bo_export = drv_prime_bo_export,
	.bo_destroy = drv_gem_bo_destroy,
	.bo_map = panthor_bo_map,
	.bo_unmap = drv_bo_munmap,
	.resolve_format_and_use_flags = drv_resolve_format_and_use_flags_helper,
};

#endif
