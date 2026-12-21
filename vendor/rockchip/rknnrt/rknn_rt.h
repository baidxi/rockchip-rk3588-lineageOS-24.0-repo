/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_rt.h - independent RKNN runtime core.
 */
#ifndef RKNN_RT_H
#define RKNN_RT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rknn_rt;

struct rknn_rt_tensor_info {
	char name[256];
	uint32_t n_dims;
	uint32_t dims[16];
	uint32_t n_elems;
	uint32_t size;
	float scale;
	int32_t zp;
	uint32_t qnt;   /* 0 none, 1 affine asymmetric */
	uint32_t dtype; /* rknn_tensor_type value */
};

struct rknn_rt_range {
	char name[256];
	uint32_t n_dims;
	uint32_t shape_number;
	uint32_t dims[512][16];
};

/* Open the model and the rknpu DRM device, allocate the buffers and build
 * the task/regcmd tables.  dri_dev may be NULL to auto-detect. */
struct rknn_rt *rknn_rt_create(const char *model_path, const char *dri_dev);
struct rknn_rt *rknn_rt_create_mem(const uint8_t *model_data, size_t model_len,
				   const char *dri_dev);
void rknn_rt_destroy(struct rknn_rt *rt);

int rknn_rt_num_inputs(struct rknn_rt *rt);
int rknn_rt_num_outputs(struct rknn_rt *rt);

/* Model I/O metadata: is_output 0 = input, 1 = output; index selects the
 * tensor.  Input dims are in the user-facing layout (NHWC for the input). */
int rknn_rt_tensor_info(struct rknn_rt *rt, int is_output, int index,
			struct rknn_rt_tensor_info *info);

/* Raw pointer into the mapped input tensor buffer (model int8 layout). */
int8_t *rknn_rt_input_raw(struct rknn_rt *rt, int index);

/* Non-zero when the input bytes are handed to the NPU unconverted (the
 * CNA CVT block of the op that consumes the graph input does the uint8 ->
 * int8 conversion with the model's mean/std and input quantization). */
int rknn_rt_raw_input(struct rknn_rt *rt);

int rknn_rt_set_input_u8(struct rknn_rt *rt, const uint8_t *data, size_t len);
int rknn_rt_run(struct rknn_rt *rt);

/* Outputs: int8 quantized or float dequantized, in the logical output
 * layout (blocked C1HWC2 sources are converted).  For float16 outputs
 * (v6) the i8 pointer returns the raw float16 bytes. */
const int8_t *rknn_rt_output_i8(struct rknn_rt *rt, int index, uint32_t *n);
const float *rknn_rt_output_f32(struct rknn_rt *rt, int index, uint32_t *n);
uint32_t rknn_rt_output_raw_bytes(struct rknn_rt *rt, int index);

/* Runtime feature probing. */
int rknn_rt_fd(struct rknn_rt *rt);
int rknn_rt_is_dynamic(struct rknn_rt *rt);
int rknn_rt_is_v6(struct rknn_rt *rt);
int rknn_rt_is_run_capable(struct rknn_rt *rt);
uint64_t rknn_rt_weight_size(struct rknn_rt *rt);
uint64_t rknn_rt_workspace_size(struct rknn_rt *rt);

/* NPU core mask (rknn_core_mask): 0 AUTO, 1 core 0, 2 core 1, 4 core 2,
 * 3 cores 0+1, 7 cores 0+1+2.  v6 dynamic models use the multi-core
 * schedules for 3 and 7; v2 models still run on core 0. */
int rknn_rt_set_core_mask(struct rknn_rt *rt, uint32_t mask);

/* Dynamic shape models: input shape range and selecting the graph that
 * matches the requested input shapes. */
int rknn_rt_dynamic_range(struct rknn_rt *rt, int input_index,
			  struct rknn_rt_range *out);
int rknn_rt_set_input_shapes(struct rknn_rt *rt, int n_inputs,
			     const uint32_t dims[][16],
			     const uint32_t *n_dims);

/* Memory overrides for rknn_set_weight_mem / rknn_set_internal_mem.
 * hwbuf (optional, opaque) is the runtime's own allocation handle of the
 * memory, used to sync it when it was allocated by rknn_create_mem(). */
int rknn_rt_set_weight_mem(struct rknn_rt *rt, void *virt_addr,
			   uint64_t dma_addr, uint64_t size,
			   const void *hwbuf);
int rknn_rt_set_internal_mem(struct rknn_rt *rt, void *virt_addr,
			     uint64_t dma_addr, uint64_t size,
			     const void *hwbuf);

void rknn_rt_dump_summary(struct rknn_rt *rt);

#ifdef __cplusplus
}
#endif

#endif /* RKNN_RT_H */
