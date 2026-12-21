/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_hw.h - minimal DRM/RKNPU ioctl wrapper for the independent rknn
 * runtime.  The UAPI mirrors drivers/rknpu/include/rknpu_ioctl.h.
 */
#ifndef RKNN_HW_H
#define RKNN_HW_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rknpu_action {
	uint32_t flags;
	uint32_t value;
};

struct rknpu_mem_create {
	uint32_t handle;
	uint32_t flags;
	uint64_t size;
	uint64_t obj_addr;
	uint64_t dma_addr;
	uint64_t sram_size;
	int32_t iommu_domain_id;
	uint32_t core_mask;
};

struct rknpu_mem_map {
	uint32_t handle;
	uint32_t reserved;
	uint64_t offset;
};

struct rknpu_mem_destroy {
	uint32_t handle;
	uint32_t reserved;
	uint64_t obj_addr;
};

struct rknpu_mem_sync {
	uint32_t flags;
	uint32_t reserved;
	uint64_t obj_addr;
	uint64_t offset;
	uint64_t size;
};

struct rknpu_task {
	uint32_t flags;
	uint32_t op_idx;
	uint32_t enable_mask;
	uint32_t int_mask;
	uint32_t int_clear;
	uint32_t int_status;
	uint32_t regcfg_amount;
	uint32_t regcfg_offset;
	uint64_t regcmd_addr;
} __attribute__((packed));

struct rknpu_subcore_task {
	uint32_t task_start;
	uint32_t task_number;
};

struct rknpu_submit {
	uint32_t flags;
	uint32_t timeout;
	uint32_t task_start;
	uint32_t task_number;
	uint32_t task_counter;
	int32_t priority;
	uint64_t task_obj_addr;
	uint32_t iommu_domain_id;
	uint32_t reserved;
	uint64_t task_base_addr;
	int64_t hw_elapse_time;
	uint32_t core_mask;
	int32_t fence_fd;
	struct rknpu_subcore_task subcore_task[5];
};

/* memory flags */
#define RKNPU_MEM_NON_CONTIGUOUS	(1u << 0)
#define RKNPU_MEM_CACHEABLE		(1u << 1)
#define RKNPU_MEM_WRITE_COMBINE		(1u << 2)
#define RKNPU_MEM_KERNEL_MAPPING	(1u << 3)

/* sync modes */
#define RKNPU_MEM_SYNC_TO_DEVICE	(1u << 0)
#define RKNPU_MEM_SYNC_FROM_DEVICE	(1u << 1)

/* job modes */
#define RKNPU_JOB_PC			(1u << 0)
#define RKNPU_JOB_NONBLOCK		(1u << 1)
#define RKNPU_JOB_PINGPONG		(1u << 2)

/* actions */
#define RKNPU_GET_HW_VERSION		0
#define RKNPU_GET_DRV_VERSION		1
#define RKNPU_GET_IOMMU_EN		18
#define RKNPU_SET_PROC_NICE		19

/* core mask */
#define RKNPU_CORE0_MASK		0x1u

struct rknn_hw_buf {
	uint32_t handle;
	uint32_t flags;
	uint64_t size;
	uint64_t obj_addr;
	uint64_t dma_addr;
	void *map;
};

/* find the rknpu DRM render node (dev may be NULL) and open it */
int rknn_hw_open(const char *dev);
void rknn_hw_close(int fd);

int rknn_hw_action(int fd, uint32_t action, uint32_t arg, uint32_t *out);

int rknn_hw_buf_alloc(int fd, struct rknn_hw_buf *b, uint32_t flags,
		      uint64_t size);
void rknn_hw_buf_free(int fd, struct rknn_hw_buf *b);
int rknn_hw_buf_sync(int fd, struct rknn_hw_buf *b, uint32_t flags,
		     uint64_t offset, uint64_t size);
int rknn_hw_submit(int fd, const struct rknpu_submit *s);

#ifdef __cplusplus
}
#endif

#endif /* RKNN_HW_H */
