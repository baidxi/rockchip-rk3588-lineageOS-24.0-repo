/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_rt.c - independent RKNN runtime: loads a .rknn model, lays out the
 * tensors in a workspace, turns the per-op register templates into rknpu
 * task regcmd arrays, submits them and runs the CPU tail (softmax and the
 * NC1HWC2 -> logical output conversion).
 *
 * The register template mechanism and the patch rules are described in
 * plans/rknn-reverse.md sections 16 and 17.
 */
#include "rknn_rt.h"
#include "rknn_model.h"
#include "rknn_hw.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RKNN_REGS_PER_TASK 128 /* 0x400 bytes per task slot */
#define RKNN_PC_DATA_EXTRA_AMOUNT 4
#define RKNN_TASK_REGCMD_STRIDE 0x400
#define RKNN_MAX_IO 8

/* register offsets in the per-task template */
#define REG_CNA_CONV_CON3 0x1014
#define REG_CNA_DATA_SIZE0 0x1020
#define REG_CNA_CVT_CON0 0x104c
#define REG_CNA_CVT_CON1 0x1050 /* scale0 | offset0 */
#define REG_CNA_CVT_CON2 0x1054 /* scale1 | offset1 */
#define REG_CNA_CVT_CON3 0x1058 /* scale2 | offset2 */
#define REG_CNA_CVT_CON4 0x105c /* scale3 | offset3 */
#define REG_CNA_FEATURE_ADDR 0x1070
#define REG_CNA_DMA_CON1 0x107c
#define REG_CNA_DMA_CON2 0x1080
#define REG_CNA_DCOMP_ADDR0 0x1110
#define REG_CNA_PER_CHANNEL_CVT 0x1180
#define REG_DPU_DST_BASE_ADDR 0x4020
#define REG_DPU_RDMA_SRC_BASE_ADDR 0x5018
#define REG_DPU_RDMA_BS_BASE_ADDR 0x5020
#define REG_DPU_RDMA_BN_BASE_ADDR 0x502c
#define REG_DPU_RDMA_EW_BASE_ADDR 0x5038
#define REG_PPU_DST_BASE_ADDR 0x6070
#define REG_PPU_RDMA_SRC_BASE_ADDR 0x701c

/* regcmd block ids (offset range -> block) */
static uint16_t reg_block(uint32_t off)
{
	switch (off >> 12) {
	case 0x0:
	case 0x1:
	case 0x2:
		return 0x0201; /* CNA */
	case 0x3:
		return 0x0801; /* CORE */
	case 0x4:
		return 0x1001; /* DPU */
	case 0x5:
		return 0x2001; /* DPU_RDMA */
	case 0x6:
		return 0x4001; /* PPU */
	case 0x7:
		return 0x8001; /* PPU_RDMA */
	default:
		return 0;
	}
}

/*
 * v2 tensor storage layout (see plans/rknn-reverse.md):
 *  - blocked tensors (shape5 rank 5, last dim 16, spatial larger than 1x1)
 *    are stored as N x C1 x plane with plane = align64(H * W * 16); the
 *    element of logical channel c at (h, w) lives at
 *    (c / 16) * plane + (h * W + w) * 16 + (c % 16);
 *  - 1x1 blocked tensors and plain tensors are linear: a tensor with a
 *    rank-5 shape5 whose last dim is the channels (e.g. the graph input)
 *    is NHWC, everything else is in the logical NCHW order.
 */
struct v2_layout {
	uint32_t order; /* 0 linear NCHW, 1 blocked, 2 linear NHWC */
	uint32_t C, H, W;
	uint32_t C1, plane;
	uint32_t elems; /* logical elements */
	uint32_t bytes; /* storage bytes */
};

static uint64_t align64(uint64_t v)
{
	return (v + 63) & ~63ull;
}

/* logical element count of a tensor: shape4 (NCHW) when present */
static uint64_t tensor_logical_elems(const struct rknn_tensor *t)
{
	const uint32_t *d;
	uint32_t n;
	uint64_t e = 1;

	if (t->n_shape4) {
		d = t->shape4;
		n = t->n_shape4;
	} else if (t->n_shape5) {
		d = t->shape5;
		n = t->n_shape5;
	} else {
		return 0;
	}
	for (uint32_t i = 0; i < n; i++)
		e *= d[i];
	return e;
}

/* v2 tensor storage layout; see the struct comment above.  is_input marks
 * the graph input, whose rank-5 shape is the user's NHWC image (the only
 * linear tensor stored NHWC); a rank-5 shape that is not blocked otherwise
 * is just a 5D NCHW tensor (flat). */
static void v2_layout_of(const struct rknn_tensor *t, int is_input,
			 struct v2_layout *L)
{
	uint64_t elems = tensor_logical_elems(t);

	memset(L, 0, sizeof(*L));
	L->elems = (uint32_t)elems;
	if (t->n_shape5 == 5 && t->shape5[4] == 16) {
		uint32_t N = t->shape5[0], C1 = t->shape5[1];
		uint32_t H = t->shape5[2], W = t->shape5[3];

		if (H == 1 && W == 1) {
			/* 1x1 spatial: channels contiguous, no plane padding */
			uint64_t bytes;

			L->order = 0;
			L->C = (t->n_shape4 >= 4) ? t->shape4[1] : C1 * 16;
			L->H = 1;
			L->W = 1;
			if (!L->elems)
				L->elems = L->C;
			bytes = elems > (uint64_t)C1 * 16 ? elems :
							   (uint64_t)C1 * 16;
			L->bytes = (uint32_t)align64(bytes);
			return;
		}
		L->order = 1;
		L->C1 = C1;
		L->H = H;
		L->W = W;
		L->plane = (uint32_t)align64((uint64_t)H * W * 16);
		L->C = (t->n_shape4 >= 4) ? t->shape4[1] : C1 * 16;
		if (!L->C)
			L->C = C1 * 16;
		if ((uint64_t)L->C * H * W > L->elems)
			L->elems = L->C * H * W;
		L->bytes = (uint32_t)align64((uint64_t)N * C1 * L->plane);
		return;
	}
	/* linear storage */
	if (is_input && t->n_shape5 == 5) {
		/* NHWC input image (channels last) */
		L->order = 2;
		L->C = t->shape5[4];
		L->H = t->shape5[2];
		L->W = t->shape5[3];
		if (!elems)
			elems = (uint64_t)t->shape5[0] * t->shape5[1] *
				L->C * L->H * L->W;
	} else if (t->n_shape4 >= 4) {
		L->order = 0;
		L->C = t->shape4[1];
		L->H = t->shape4[2];
		L->W = t->shape4[3];
	} else if (t->n_shape4 == 2) {
		L->order = 0;
		L->C = t->shape4[1];
		L->H = 1;
		L->W = 1;
	} else if (t->n_shape5 >= 4) {
		L->order = 0;
		L->C = t->shape5[1];
		L->H = t->shape5[2];
		L->W = t->shape5[3];
	} else {
		L->order = 0;
		L->C = (uint32_t)elems;
		L->H = 1;
		L->W = 1;
	}
	if (!L->C)
		L->C = 1;
	if (!L->H)
		L->H = 1;
	if (!L->W)
		L->W = 1;
	L->elems = (uint32_t)elems;
	L->bytes = (uint32_t)align64(elems);
}

static inline int8_t v2_elem_get(const uint8_t *base, const struct v2_layout *L,
				 uint32_t c, uint32_t h, uint32_t w)
{
	uint64_t idx;

	if (L->order == 1)
		idx = (uint64_t)(c >> 4) * L->plane +
		      ((uint64_t)h * L->W + w) * 16 + (c & 15);
	else if (L->order == 2)
		idx = ((uint64_t)h * L->W + w) * L->C + c;
	else
		idx = ((uint64_t)c * L->H + h) * L->W + w;
	return (int8_t)base[idx];
}

static inline void v2_elem_set(uint8_t *base, const struct v2_layout *L,
			       uint32_t c, uint32_t h, uint32_t w, int8_t v)
{
	uint64_t idx;

	if (L->order == 1)
		idx = (uint64_t)(c >> 4) * L->plane +
		      ((uint64_t)h * L->W + w) * 16 + (c & 15);
	else if (L->order == 2)
		idx = ((uint64_t)h * L->W + w) * L->C + c;
	else
		idx = ((uint64_t)c * L->H + h) * L->W + w;
	base[idx] = (uint8_t)v;
}

static int op_type_is(const struct rknn_op *op, const char *t);
static int op_is_cpu(const struct rknn_op *op)
{
	const char *ty = op->type;

	if (!ty)
		return 0;
	if (strcmp(ty, "Split") == 0 || strcmp(ty, "Concat") == 0 ||
	    strcmp(ty, "AveragePool") == 0 || strcmp(ty, "MaxPool") == 0 ||
	    strcmp(ty, "Reshape") == 0 || strstr(ty, "Softmax"))
		return 1;
	return 0;
}

static int op_is_skipped(const struct rknn_op *op)
{
	return op_type_is(op, "InputOperator") ||
	       op_type_is(op, "OutputOperator");
}

static uint64_t tensor_elems(const struct rknn_tensor *t)
{
	uint64_t n = 1;

	if (t->n_shape5) {
		for (uint32_t i = 0; i < t->n_shape5; i++)
			n *= t->shape5[i];
	} else if (t->n_shape4) {
		for (uint32_t i = 0; i < t->n_shape4; i++)
			n *= t->shape4[i];
	} else {
		return 0;
	}
	return n;
}

/* logical shape of a tensor (NCHW shape4 when present, else shape5) */
static int tensor_shape4_dims(const struct rknn_tensor *t, uint32_t dims[16],
			      uint32_t *n_dims)
{
	if (t->n_shape4) {
		uint32_t n = t->n_shape4 < 16 ? t->n_shape4 : 16;

		for (uint32_t i = 0; i < n; i++)
			dims[i] = t->shape4[i];
		*n_dims = n;
		return 0;
	}
	if (t->n_shape5) {
		uint32_t n = t->n_shape5 < 16 ? t->n_shape5 : 16;

		for (uint32_t i = 0; i < n; i++)
			dims[i] = t->shape5[i];
		*n_dims = n;
		return 0;
	}
	return -1;
}

/* user-facing (NHWC) shape of an input tensor from its NCHW shape4 */
static int tensor_nhwc_dims(const struct rknn_tensor *t, uint32_t dims[16],
			    uint32_t *n_dims)
{
	if (t->n_shape4 >= 4) {
		dims[0] = t->shape4[0];
		dims[1] = t->shape4[2];
		dims[2] = t->shape4[3];
		dims[3] = t->shape4[1];
		*n_dims = 4;
		return 0;
	}
	if (t->n_shape5 >= 5) {
		dims[0] = t->shape5[0];
		dims[1] = t->shape5[2];
		dims[2] = t->shape5[3];
		dims[3] = t->shape5[4];
		*n_dims = 4;
		return 0;
	}
	return tensor_shape4_dims(t, dims, n_dims);
}

/* infer the element type of a tensor from its byte size and element count */
static uint32_t tensor_dtype_of(const struct rknn_tensor *t, uint32_t n_elems)
{
	if (n_elems && t->size == (uint64_t)n_elems * 4)
		return 0; /* RKNN_TENSOR_FLOAT32 */
	if (n_elems && t->size == (uint64_t)n_elems * 2)
		return 1; /* RKNN_TENSOR_FLOAT16 */
	return 2; /* RKNN_TENSOR_INT8 */
}

static int dims_match(const uint32_t *a, uint32_t na, const uint32_t *b,
		      uint32_t nb)
{
	if (!a || !b || na != nb)
		return 0;
	for (uint32_t i = 0; i < na; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

struct v2_step {
	uint32_t kind; /* 0 = NPU task segment, 1 = CPU op */
	uint32_t task_start, task_count;
	uint32_t op;
};

struct rknn_rt {
	int fd;
	struct rknn_model m;

	uint64_t *blob_off; /* [n_blobs] offset in the weight buffer */
	int64_t *tensor_off; /* [n_tensors] workspace offset, -1 if none */
	uint64_t *tensor_addr; /* [n_tensors] dma address */
	uint32_t *tensor_size; /* [n_tensors] bytes */

	struct rknn_hw_buf weights;
	struct rknn_hw_buf workspace;
	struct rknn_hw_buf regcmd;
	struct rknn_hw_buf tasks;

	uint32_t n_tasks;
	uint64_t workspace_size;
	uint64_t weight_size;

	int n_inputs;
	int input_tensors[RKNN_MAX_IO];
	int n_outputs;
	int output_tensors[RKNN_MAX_IO]; /* logical tensor of each OutputOperator */
	int output_src[RKNN_MAX_IO]; /* storage tensor (or -1 for softmax) */
	int output_softmax[RKNN_MAX_IO]; /* softmax input tensor (or -1) */
	uint32_t out_n[RKNN_MAX_IO];
	int8_t *out_i8[RKNN_MAX_IO];
	float *out_f32[RKNN_MAX_IO];

	int n_softmax;
	struct {
		int in;
		int out;
	} softmax[RKNN_MAX_IO];

	unsigned runs_done;

	/* dynamic-shape (v6 multi-graph) / metadata-only state */
	int is_dynamic;
	int cur_graph;
	int run_capable;

	/* external weight / internal memory overrides */
	int weights_ext;
	uint64_t weights_ext_dma;
	void *weights_ext_virt;
	uint64_t weights_ext_size;
	int workspace_ext;
	uint64_t workspace_ext_dma;
	void *workspace_ext_virt;
	uint64_t workspace_ext_size;
	/* runtime allocation handles of external buffers (for device sync) */
	struct rknn_hw_buf weights_ext_buf;
	int weights_ext_sync;
	struct rknn_hw_buf workspace_ext_buf;
	int workspace_ext_sync;

	/* v6 (multi-graph dynamic) execution state */
	int is_v6;
	uint32_t max_tensors;
	uint32_t v6_softmax_in[RKNN_MAX_IO];
	uint32_t v6_softmax_out[RKNN_MAX_IO];
	int n_v6_softmax;
	uint32_t out_bytes[RKNN_MAX_IO];
	int out_f16[RKNN_MAX_IO];
	/* v6 task blob layout: schedule 0 is the single-core plan, 1/2 are
	 * core 0/1 of the 2-core plan, 3/4/5 are core 0/1/2 of the 3-core
	 * plan (see plans/rknn-reverse.md §19.1).  The actual per-op task
	 * counts are derived from the task blob (ConvSigmoid has two tasks
	 * per f10 count), kept in v6_counts [schedule][op]. */
	uint32_t v6_sched_base[6];
	uint32_t v6_sched_total[6];
	uint32_t *v6_counts;
	uint32_t v6_counts_ops;
	uint32_t core_mask; /* rknn_core_mask requested, 0 = AUTO */

	/* v2 execution plan: per-tensor layout, NPU segments / CPU ops */
	struct v2_layout *v2t;
	struct v2_step *v2steps;
	uint32_t n_v2steps;
	uint8_t *v2seg_end; /* [n_tasks], 1 = last task of an NPU segment */
	int raw_input; /* input bytes go unconverted to the NPU CVT block */
	int in_cvt_ok[RKNN_MAX_IO];
	uint32_t in_cvt_con0[RKNN_MAX_IO];
	uint32_t in_cvt_scale[RKNN_MAX_IO][4];
	uint32_t in_cvt_mask[RKNN_MAX_IO];
	uint32_t in_cvt_c[RKNN_MAX_IO]; /* channels with CVT parameters (1..4) */
};

static uint32_t read_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
	return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static void write_le64(uint8_t *p, uint64_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
	p[4] = (uint8_t)(v >> 32);
	p[5] = (uint8_t)(v >> 40);
	p[6] = (uint8_t)(v >> 48);
	p[7] = (uint8_t)(v >> 56);
}

static const uint8_t *blob_data(struct rknn_rt *rt, uint32_t idx,
				uint32_t *len)
{
	if (idx >= rt->m.n_blobs)
		return NULL;
	if (len)
		*len = rt->m.blobs[idx].len;
	return rt->m.blobs[idx].data;
}

static int patch_strides(const struct rknn_op *op, uint32_t *val)
{
	uint32_t sy, sx;
	uint32_t v = *val;

	if (!op->attr.present)
		return 0;
	if (op->attr.n_strides >= 2) {
		sy = op->attr.strides[0];
		sx = op->attr.strides[1];
	} else if (op->attr.n_strides == 1) {
		sy = sx = op->attr.strides[0];
	} else {
		return 0;
	}
	if (sy > 7 || sx > 7)
		return -1;
	v &= ~0x3fu;
	v |= (sx & 0x7u) | ((sy & 0x7u) << 3);
	*val = v;
	return 0;
}

static int op_type_is(const struct rknn_op *op, const char *t)
{
	return op->type && strcmp(op->type, t) == 0;
}

/*
 * Convert one op task template into a regcmd slot.
 * Template format: (value << 32) | (offset << 16)
 * Regcmd format:   (block << 48) | (value << 16) | offset
 * Template values of the address registers are relative offsets inside the
 * input/output tensor or inside the weights/bias blob.
 */
static int build_regcmd_task(struct rknn_rt *rt, const struct rknn_op *op,
			     uint32_t op_idx, uint32_t task_idx,
			     uint32_t blob_idx, uint8_t *slot,
			     uint64_t next_regcmd_addr, uint32_t *amount,
			     uint32_t *enable_mask, uint32_t *int_mask)
{
	uint32_t len = 0;
	const uint8_t *tpl = blob_data(rt, blob_idx, &len);
	uint32_t entries = len / 8;
	int conv_like = op_type_is(op, "Conv") || op_type_is(op, "ConvRelu") ||
			op_type_is(op, "ConvClip") ||
			op_type_is(op, "ConvTranspose");
	int convadd = op_type_is(op, "ConvAdd");
	int bn = op_type_is(op, "BatchNormalization");
	int add_like = op_type_is(op, "Add") || op_type_is(op, "Sub") ||
		       op_type_is(op, "Mul") || op_type_is(op, "Div");
	int concat = op_type_is(op, "Concat");
	int transpose = op_type_is(op, "Transpose");
	int in_t = -1, out_t = -1, w_t = -1, b_t = -1, r_t = -1;
	uint64_t in_addr, out_addr, w_addr = 0, b_addr = 0, r_addr = 0;
	int consumes_input = 0;
	int in_idx = -1;
	int cvt_idx = -1;
	uint32_t mask = 0;
	uint32_t in_row_px = 0, in_surf = 0;
	uint32_t pc_amount;

	for (int i = 0; i < rt->n_inputs; i++)
		if (op->n_inputs > 0 &&
		    (int)op->inputs[0] == rt->input_tensors[i]) {
			consumes_input = 1;
			in_idx = i;
			cvt_idx = i;
			break;
		}
	/*
	 * An op consuming the graph input reads the NHWC image with image rows
	 * padded to a 16-byte multiple: the CNA DMA strides use the padded row
	 * width in pixels (align16(W * C) / C) and surf_stride = that width *
	 * (H - 1), not the template's packed width and width * (H - 1).  The
	 * official runtime programs the same values (mobilenet_v1 has 224 * 3
	 * already aligned; a 300x300x3 input gets 304 and 304 * 299).
	 */
	if (consumes_input && in_idx >= 0) {
		const struct rknn_tensor *it =
			&rt->m.tensors[rt->input_tensors[in_idx]];
		uint32_t C = 0, H = 0, W = 0;

		if (it->n_shape4 >= 4) {
			C = it->shape4[1];
			H = it->shape4[2];
			W = it->shape4[3];
		} else if (it->n_shape5 == 5) {
			C = it->shape5[4];
			H = it->shape5[2];
			W = it->shape5[3];
		}
		if (C >= 1 && C <= 16 && W && H) {
			uint32_t stride = (W * C + 15) & ~15u;

			in_row_px = stride / C;
			in_surf = in_row_px * (H - 1);
		}
	}

	if (!tpl)
		return -1;
	if (entries == 0 || entries + 4 > RKNN_REGS_PER_TASK)
		return -1;
	if (concat && task_idx < op->n_inputs)
		in_t = (int)op->inputs[task_idx];
	else if (op->n_inputs > 0)
		in_t = (int)op->inputs[0];
	if (op->n_outputs > 0)
		out_t = (int)op->outputs[0];
	if (op->n_inputs > 1)
		w_t = (int)op->inputs[1];
	if (op->n_inputs > 2)
		b_t = (int)op->inputs[2];
	if (convadd && op->n_inputs > 3)
		r_t = (int)op->inputs[3];
	in_addr = in_t >= 0 ? rt->tensor_addr[in_t] : 0;
	out_addr = out_t >= 0 ? rt->tensor_addr[out_t] : 0;
	if (w_t >= 0)
		w_addr = rt->tensor_addr[w_t];
	if (b_t >= 0)
		b_addr = rt->tensor_addr[b_t];
	if (r_t >= 0)
		r_addr = rt->tensor_addr[r_t];

	/* block presence: bit0 CNA, bit2 CORE, bit3 DPU, bit4 DPU_RDMA,
	 * bit5 PPU, bit6 PPU_RDMA */
	for (uint32_t j = 0; j < entries; j++) {
		uint32_t off = (uint32_t)((read_le64(tpl + 8 * j) >> 16) &
					  0xffff);
		switch (off >> 12) {
		case 0x1:
		case 0x2:
			mask |= 0x01;
			break;
		case 0x3:
			mask |= 0x04;
			break;
		case 0x4:
			mask |= 0x08;
			break;
		case 0x5:
			mask |= 0x10;
			break;
		case 0x6:
			mask |= 0x20;
			break;
		case 0x7:
			mask |= 0x40;
			break;
		default:
			break;
		}
	}
	if (mask & 0x60) {
		*enable_mask = mask & 0x60;
		*int_mask = 0xc00;
	} else if (mask & 0x01) {
		*enable_mask = 0x1d;
		*int_mask = 0x300;
	} else {
		*enable_mask = 0x18;
		*int_mask = 0x300;
	}

	memset(slot, 0, RKNN_TASK_REGCMD_STRIDE);
	for (uint32_t j = 0; j < entries; j++) {
		uint64_t tv = read_le64(tpl + 8 * j);
		uint32_t off = (uint32_t)((tv >> 16) & 0xffff);
		uint32_t val = (uint32_t)(tv >> 32);
		uint16_t blk = reg_block(off);
		uint64_t rv;

		if (!blk) {
			fprintf(stderr,
				"rknn_rt: task op %u blob %u: unknown reg offset 0x%04x\n",
				op_idx, blob_idx, off);
			return -1;
		}
		switch (off) {
		case REG_CNA_FEATURE_ADDR:
			if (mask & 0x01)
				val += (uint32_t)in_addr;
			break;
		case REG_CNA_DCOMP_ADDR0:
			if (w_t >= 0)
				val += (uint32_t)w_addr;
			break;
		case REG_DPU_DST_BASE_ADDR:
			val += (uint32_t)out_addr;
			break;
		case REG_DPU_RDMA_SRC_BASE_ADDR:
			if (convadd)
				val += (uint32_t)r_addr;
			else if (transpose)
				/* Transpose runs as a chain of passes over the
				 * output tensor: task 0 reads the input, the
				 * following tasks read what the previous pass
				 * wrote there (the template offsets are relative
				 * to the output buffer).  The official runtime
				 * patches out_addr for task >= 1. */
				val += (uint32_t)(task_idx == 0 ? in_addr :
								out_addr);
			else if (!(mask & 0x01))
				val += (uint32_t)in_addr;
			break;
		case REG_DPU_RDMA_EW_BASE_ADDR:
			if (convadd)
				val += (uint32_t)r_addr;
			else if (add_like && w_t >= 0)
				val += (uint32_t)w_addr;
			break;
		case REG_DPU_RDMA_BS_BASE_ADDR:
			if ((conv_like || convadd) && b_t >= 0)
				val += (uint32_t)b_addr;
			else if (bn && w_t >= 0)
				val += (uint32_t)w_addr;
			break;
		case REG_DPU_RDMA_BN_BASE_ADDR:
			if (bn && b_t >= 0)
				val += (uint32_t)b_addr;
			break;
		case REG_PPU_DST_BASE_ADDR:
			if (mask & 0x20)
				val += (uint32_t)out_addr;
			break;
		case REG_PPU_RDMA_SRC_BASE_ADDR:
			if (mask & 0x20)
				val += (uint32_t)in_addr;
			break;
		case REG_CNA_CONV_CON3:
			if ((op_type_is(op, "Conv") ||
			     op_type_is(op, "ConvRelu") ||
			     op_type_is(op, "ConvClip")) &&
			    patch_strides(op, &val) < 0)
				return -1;
			break;
		case REG_CNA_DATA_SIZE0:
			if (consumes_input && in_row_px)
				val = (val & 0x0000ffffu) |
				      ((in_row_px & 0xfffu) << 16);
			break;
		case REG_CNA_DMA_CON1:
			if (consumes_input && in_row_px)
				val = in_row_px;
			break;
		case REG_CNA_DMA_CON2:
			if (consumes_input && in_surf)
				val = in_surf;
			break;
		case REG_CNA_CVT_CON0:
			if (cvt_idx >= 0 && rt->in_cvt_ok[cvt_idx])
				val = rt->in_cvt_con0[cvt_idx];
			break;
		case REG_CNA_CVT_CON1:
			if (cvt_idx >= 0 && rt->in_cvt_ok[cvt_idx] &&
			    rt->in_cvt_c[cvt_idx] >= 1)
				val = rt->in_cvt_scale[cvt_idx][0];
			break;
		case REG_CNA_CVT_CON2:
			if (cvt_idx >= 0 && rt->in_cvt_ok[cvt_idx] &&
			    rt->in_cvt_c[cvt_idx] >= 2)
				val = rt->in_cvt_scale[cvt_idx][1];
			break;
		case REG_CNA_CVT_CON3:
			if (cvt_idx >= 0 && rt->in_cvt_ok[cvt_idx] &&
			    rt->in_cvt_c[cvt_idx] >= 3)
				val = rt->in_cvt_scale[cvt_idx][2];
			break;
		case REG_CNA_CVT_CON4:
			if (cvt_idx >= 0 && rt->in_cvt_ok[cvt_idx] &&
			    rt->in_cvt_c[cvt_idx] >= 4)
				val = rt->in_cvt_scale[cvt_idx][3];
			break;
		case REG_CNA_PER_CHANNEL_CVT:
			if (cvt_idx >= 0 && rt->in_cvt_ok[cvt_idx])
				val = rt->in_cvt_mask[cvt_idx];
			break;
		default:
			break;
		}
		rv = ((uint64_t)blk << 48) | ((uint64_t)val << 16) | off;
		write_le64(slot + 8 * j, rv);
	}

	/*
	 * The PC fetches 64 16-byte units (128 regcmd entries = 0x400 bytes)
	 * per task, whatever the template length: the template plus four PC
	 * commands, and the PC_DATA_AMOUNT is always 63 (0x3f).  They chain
	 * the next task's regcmd and raise the block op_en (TRM 36.4.3).
	 * The last task of a chain has next = 0 and amount = 0.
	 */
	pc_amount = RKNN_REGS_PER_TASK / 2 - 1;
	{
		uint32_t j = entries;
		uint64_t rv;

		if (next_regcmd_addr)
			rv = ((uint64_t)0x0101 << 48) |
			     (next_regcmd_addr << 16) | 0x0010;
		else
			rv = 0;
		write_le64(slot + 8 * j++, rv);
		rv = ((uint64_t)0x0101 << 48) |
		     ((uint64_t)(next_regcmd_addr ? pc_amount : 0) << 16) |
		     0x0014;
		write_le64(slot + 8 * j++, rv);
		write_le64(slot + 8 * j++, (uint64_t)0x0041 << 48);
		rv = ((uint64_t)0x0081 << 48) |
		     ((uint64_t)(*enable_mask) << 16) | 0x0008;
		write_le64(slot + 8 * j++, rv);
	}
	if (amount)
		*amount = entries;
	return 0;
}

void rknn_rt_dump_summary(struct rknn_rt *rt)
{
	printf("rknn_rt: tensors=%u ops=%u blobs=%u tasks=%u\n",
	       rt->m.n_tensors, rt->m.n_ops, rt->m.n_blobs, rt->n_tasks);
	printf("  weights %llu bytes @ 0x%llx, workspace %llu bytes @ 0x%llx\n",
	       (unsigned long long)rt->weight_size,
	       (unsigned long long)rt->weights.dma_addr,
	       (unsigned long long)rt->workspace_size,
	       (unsigned long long)rt->workspace.dma_addr);
	printf("  regcmd %llu bytes @ 0x%llx, tasks %llu bytes @ 0x%llx\n",
	       (unsigned long long)rt->regcmd.size,
	       (unsigned long long)rt->regcmd.dma_addr,
	       (unsigned long long)rt->tasks.size,
	       (unsigned long long)rt->tasks.dma_addr);
	printf("  %d inputs, %d outputs\n", rt->n_inputs, rt->n_outputs);
	for (int i = 0; i < rt->n_inputs; i++)
		printf("    in[%d] T%d (%u bytes)\n", i,
		       rt->input_tensors[i],
		       rt->tensor_size[rt->input_tensors[i]]);
	for (int i = 0; i < rt->n_outputs; i++)
		printf("    out[%d] T%d (src T%d, softmax %d, %u elems)\n",
		       i, rt->output_tensors[i], rt->output_src[i],
		       rt->output_softmax[i], rt->out_n[i]);
}

static void update_tensor_addrs(struct rknn_rt *rt)
{
	uint64_t wbase = rt->weights_ext ? rt->weights_ext_dma :
					      rt->weights.dma_addr;
	uint64_t wsbase = rt->workspace_ext ? rt->workspace_ext_dma :
					      rt->workspace.dma_addr;

	for (uint32_t i = 0; i < rt->m.n_tensors; i++) {
		struct rknn_tensor *t = &rt->m.tensors[i];

		rt->tensor_addr[i] = 0;
		if (t->has_blob_idx) {
			if (t->blob_idx < rt->m.n_blobs)
				rt->tensor_addr[i] = wbase +
						     rt->blob_off[t->blob_idx];
		} else if (rt->tensor_off[i] >= 0) {
			rt->tensor_addr[i] = wsbase +
					     (uint64_t)rt->tensor_off[i];
		}
	}
}

/*
 * v2 execution plan: classify every op (InputOperator and OutputOperator
 * are skipped: the input tensor is fed by the runtime, the output
 * operator's NPU conversion is replaced by the CPU conversion in
 * postprocess), build the ordered list of NPU task segments and CPU ops.
 * A segment is a run of NPU tasks between two CPU ops; the CPU ops have
 * no NPU tasks (Split/Concat/AveragePool/MaxPool/Reshape/Softmax).
 */
static int v2_build_plan(struct rknn_rt *rt)
{
	uint32_t n_ops = rt->m.n_ops;
	struct v2_step *steps;
	uint32_t n_steps = 0, total_tasks = 0;
	uint32_t seg_start = 0, seg_cnt = 0;
	uint32_t task_idx = 0;

	steps = calloc(n_ops ? n_ops * 2 + 1 : 1, sizeof(*steps));
	if (!steps)
		return -ENOMEM;
	for (uint32_t oi = 0; oi < n_ops; oi++) {
		struct rknn_op *op = &rt->m.ops[oi];

		if (!op->type || op_is_skipped(op))
			continue;
		if (op->n_tasks > 0) {
			if (seg_cnt == 0)
				seg_start = task_idx;
			seg_cnt += op->n_tasks;
			task_idx += op->n_tasks;
			continue;
		}
		if (!op_is_cpu(op)) {
			fprintf(stderr,
				"rknn_rt: unsupported op %u type %s (%u tasks)\n",
				oi, op->type, op->n_tasks);
			free(steps);
			return -EINVAL;
		}
		if (seg_cnt) {
			steps[n_steps].kind = 0;
			steps[n_steps].task_start = seg_start;
			steps[n_steps].task_count = seg_cnt;
			n_steps++;
			seg_cnt = 0;
		}
		steps[n_steps].kind = 1;
		steps[n_steps].op = oi;
		n_steps++;
	}
	if (seg_cnt) {
		steps[n_steps].kind = 0;
		steps[n_steps].task_start = seg_start;
		steps[n_steps].task_count = seg_cnt;
		n_steps++;
	}
	total_tasks = task_idx;
	rt->v2steps = steps;
	rt->n_v2steps = n_steps;
	rt->n_tasks = total_tasks;
	rt->v2seg_end = calloc(total_tasks ? total_tasks : 1, 1);
	if (!rt->v2seg_end)
		return -ENOMEM;
	for (uint32_t s = 0; s < n_steps; s++) {
		if (steps[s].kind == 0 && steps[s].task_count)
			rt->v2seg_end[steps[s].task_start + steps[s].task_count -
				      1] = 1;
	}
	return 0;
}

static int build_tasks(struct rknn_rt *rt)
{
	uint32_t idx = 0;
	uint8_t *tbuf = rt->tasks.map;
	uint8_t *rbuf = rt->regcmd.map;

	memset(rt->regcmd.map, 0, rt->regcmd.size);
	memset(rt->tasks.map, 0, rt->tasks.size);
	for (uint32_t oi = 0; oi < rt->m.n_ops; oi++) {
		struct rknn_op *op = &rt->m.ops[oi];

		if (!op->type || op_is_skipped(op))
			continue;
		for (uint32_t k = 0; k < op->n_tasks; k++) {
			struct rknpu_task *tk;
			uint8_t *slot;
			uint32_t amount = 0;
			uint32_t enable = 0, imask = 0;
			uint32_t blob = op->tasks[k].blob;
			uint64_t next = (!rt->v2seg_end[idx] &&
					 idx + 1 < rt->n_tasks) ?
				rt->regcmd.dma_addr +
				(uint64_t)(idx + 1) *
					RKNN_TASK_REGCMD_STRIDE : 0;

			slot = rbuf + (size_t)idx * RKNN_TASK_REGCMD_STRIDE;
			if (build_regcmd_task(rt, op, oi, k, blob, slot, next,
					      &amount, &enable, &imask) < 0) {
				fprintf(stderr,
					"rknn_rt: task build failed op %u k %u (type %s)\n",
					oi, k, op->type ? op->type : "?");
				return -1;
			}
			tk = (struct rknpu_task *)(tbuf + (size_t)idx *
							 sizeof(struct rknpu_task));
			memset(tk, 0, sizeof(*tk));
			tk->op_idx = oi;
			tk->enable_mask = enable;
			tk->int_mask = imask;
			tk->int_clear = 0x1ffff;
			tk->regcfg_amount = amount;
			tk->regcfg_offset = 0;
			tk->regcmd_addr = rt->regcmd.dma_addr +
					  (uint64_t)idx *
						  RKNN_TASK_REGCMD_STRIDE;
			idx++;
		}
	}
	if (idx != rt->n_tasks) {
		fprintf(stderr, "rknn_rt: task count mismatch\n");
		return -1;
	}
	return 0;
}

/* Compute the CNA CVT parameters of the op that consumes a graph input
 * from the input tensor quantization (scale/zp) and the mean/std of graph
 * f4: q = round(u * slope) + offset, slope = 1 / (std * scale), offset =
 * -mean * slope + zp; the scale is a 16-bit fixed point value with a
 * per-channel shift (chosen so the 16-bit multiplier is as large as
 * possible but stays positive).  This reproduces the registers the
 * official runtime programs.  Returns 0 on success. */
static int compute_input_cvt(const struct rknn_tensor *t,
			     const struct rknn_graph *g, uint32_t cfg,
			     uint32_t *con0, uint32_t scale4[4],
			     uint32_t *mask, uint32_t *nch)
{
	uint32_t C;
	float scale;
	float zp;
	uint32_t c0 = 0, m = 0;

	if (!t || !g || cfg >= g->n_in_cfg)
		return -1;
	if (t->q_scale <= 0.0f)
		return -1;
	scale = t->q_scale;
	zp = (float)t->q_zp;
	if (t->n_shape4 >= 4)
		C = t->shape4[1];
	else if (t->n_shape5 == 5)
		C = t->shape5[4];
	else
		return -1;
	if (C < 1 || C > 4)
		return -1;
	/* A single-channel input is programmed as four copies of the same
	 * parameters with all four channels enabled (the official runtime
	 * does the same: 104c gets the shift in all four fields, 1180 is
	 * 0xffff). */
	{
		int single = C == 1;

		if (single)
			C = 4;
		/* the arithmetic is single precision, as in the official
		 * runtime */
		for (uint32_t c = 0; c < C; c++) {
			uint32_t ci = single ? 0 : c;
			float std = g->in_std[cfg][ci];
			float mean = g->in_mean[cfg][ci];
			float slope;
			int k = 15, it;
			long sc, off;

			if (!(std > 0.0f))
				std = 1.0f;
			slope = 1.0f / (std * scale);
			sc = lroundf(slope * (float)(1 << k));
			for (it = 0; it < 16 && sc > 32767; it++) {
				k--;
				sc = lroundf(slope * (float)(1 << k));
			}
			if (sc < 0)
				sc = 0;
			if (sc > 32767)
				sc = 32767;
			if (k < 0)
				k = 0;
			off = lroundf(-mean * slope + zp);
			if (off < -32768)
				off = -32768;
			if (off > 32767)
				off = 32767;
			c0 |= ((uint32_t)k & 0x3f) << (4 + 6 * c);
			scale4[c] = ((uint32_t)sc << 16) |
				    ((uint32_t)off & 0xffff);
			m |= 0xfu << (4 * c);
		}
	}
	*con0 = c0;
	*mask = m;
	*nch = C;
	return 0;
}

static void v2_compute_input_cvt(struct rknn_rt *rt)
{
	const struct rknn_graph *g;
	int in_tid;

	memset(rt->in_cvt_ok, 0, sizeof(rt->in_cvt_ok));
	memset(rt->in_cvt_con0, 0, sizeof(rt->in_cvt_con0));
	memset(rt->in_cvt_scale, 0, sizeof(rt->in_cvt_scale));
	memset(rt->in_cvt_mask, 0, sizeof(rt->in_cvt_mask));
	memset(rt->in_cvt_c, 0, sizeof(rt->in_cvt_c));
	rt->raw_input = 0;
	if (rt->n_inputs <= 0 || rt->m.n_graphs <= 0)
		return;
	g = &rt->m.graphs[0];
	for (int i = 0; i < rt->n_inputs && i < RKNN_MAX_IO; i++) {
		in_tid = rt->input_tensors[i];
		if (in_tid < 0 || in_tid >= (int)rt->m.n_tensors)
			continue;
		if (compute_input_cvt(&rt->m.tensors[in_tid], g, (uint32_t)i,
				      &rt->in_cvt_con0[i],
				      rt->in_cvt_scale[i],
				      &rt->in_cvt_mask[i],
				      &rt->in_cvt_c[i]) == 0) {
			rt->in_cvt_ok[i] = 1;
			rt->raw_input = 1;
		}
	}
}

static void free_all(struct rknn_rt *rt)
{
	if (rt->fd >= 0) {
		if (rt->tasks.handle)
			rknn_hw_buf_free(rt->fd, &rt->tasks);
		if (rt->regcmd.handle)
			rknn_hw_buf_free(rt->fd, &rt->regcmd);
		if (rt->workspace.handle && !rt->workspace_ext)
			rknn_hw_buf_free(rt->fd, &rt->workspace);
		if (rt->weights.handle && !rt->weights_ext)
			rknn_hw_buf_free(rt->fd, &rt->weights);
		rknn_hw_close(rt->fd);
	}
	for (int i = 0; i < RKNN_MAX_IO; i++) {
		free(rt->out_i8[i]);
		free(rt->out_f32[i]);
	}
	free(rt->v6_counts);
	free(rt->v2t);
	free(rt->v2steps);
	free(rt->v2seg_end);
	free(rt->tensor_size);
	free(rt->tensor_addr);
	free(rt->tensor_off);
	free(rt->blob_off);
	rknn_model_free(&rt->m);
	free(rt);
}

static void *ws_base(struct rknn_rt *rt);

/* ---- v6 (multi-graph dynamic) execution helpers ---- */

static float f16_to_f32(uint16_t h)
{
	uint32_t sign = (uint32_t)(h & 0x8000) << 16;
	uint32_t exp = (h >> 10) & 0x1f;
	uint32_t mant = h & 0x3ff;
	uint32_t bits;
	float f;

	if (exp == 0) {
		if (mant == 0) {
			bits = sign;
		} else {
			int e = -14;

			while ((mant & 0x400) == 0) {
				mant <<= 1;
				e--;
			}
			mant &= 0x3ff;
			bits = sign | ((uint32_t)(e + 127) << 23) |
			       (mant << 13);
		}
	} else if (exp == 31) {
		bits = sign | 0x7f800000u | (mant << 13);
	} else {
		bits = sign | ((exp - 15 + 127) << 23) | (mant << 13);
	}
	memcpy(&f, &bits, 4);
	return f;
}

static uint16_t f32_to_f16(float f)
{
	uint32_t x, sign, mant;
	int32_t exp, he;

	memcpy(&x, &f, 4);
	sign = (x >> 16) & 0x8000u;
	exp = (int32_t)((x >> 23) & 0xff);
	mant = x & 0x7fffffu;
	if (exp == 0xff) {
		if (mant)
			return (uint16_t)(sign | 0x7e00);
		return (uint16_t)(sign | 0x7c00);
	}
	he = exp - 127 + 15;
	if (he >= 31)
		return (uint16_t)(sign | 0x7c00);
	if (he <= 0) {
		uint32_t shift;

		if (he < -10)
			return (uint16_t)sign;
		/* subnormal: mant10 = round(mant24 / 2^(14-he)); keep the
		 * implicit bit and round before the shift */
		shift = (uint32_t)(14 - he);
		mant |= 0x800000u;
		mant = (mant + (1u << (shift - 1))) >> shift;
		return (uint16_t)(sign | mant);
	}
	mant += 0x1000u;
	if (mant & 0x800000u) {
		mant = 0;
		he++;
		if (he >= 31)
			return (uint16_t)(sign | 0x7c00);
	}
	return (uint16_t)(sign | ((uint32_t)he << 10) | (mant >> 13));
}

static int v6_check_templates(const struct rknn_model *m)
{
	if (m->n_graphs == 0)
		return 0;
	for (uint32_t gi = 0; gi < m->n_graphs; gi++) {
		const struct rknn_graph *g = &m->graphs[gi];
		uint64_t nt;

		if (!g->has_regcmd_blob || !g->has_task_blob)
			return 0;
		if (g->regcmd_blob >= m->n_blobs ||
		    g->task_blob >= m->n_blobs)
			return 0;
		if (g->n_inputs == 0 || g->n_outputs == 0 ||
		    g->n_inputs > RKNN_MAX_IO || g->n_outputs > RKNN_MAX_IO)
			return 0;
		nt = m->blobs[g->task_blob].len /
		     sizeof(struct rknpu_task);
		if (nt == 0)
			return 0;
	}
	return 1;
}

/* Resolve the weight blob of a graph tensor.  In v6, blobs shared with
	* graph 0 are stored as empty entries; find the same-named tensor of graph
	* 0 and use its blob. */
static uint32_t v6_resolve_blob(struct rknn_rt *rt, const struct rknn_tensor *t)
{
	if (t->has_blob_idx && t->blob_idx < rt->m.n_blobs &&
	    rt->m.blobs[t->blob_idx].len)
		return t->blob_idx;
	if (t->name && rt->m.n_graphs > 0) {
		const struct rknn_graph *g0 = &rt->m.graphs[0];

		for (uint32_t j = 0; j < g0->n_tensors; j++) {
			const struct rknn_tensor *a = &g0->tensors[j];

			if (a->has_blob_idx && a->name &&
			    strcmp(a->name, t->name) == 0 &&
			    a->blob_idx < rt->m.n_blobs &&
			    rt->m.blobs[a->blob_idx].len)
				return a->blob_idx;
		}
	}
	return t->has_blob_idx ? t->blob_idx : 0;
}

static uint64_t v6_layout(struct rknn_rt *rt, uint32_t gi, int assign)
{
	const struct rknn_graph *g = &rt->m.graphs[gi];
	uint64_t cursor = 0;

	for (uint32_t i = 0; i < g->n_tensors; i++) {
		const struct rknn_tensor *t = &g->tensors[i];
		uint64_t elems = tensor_elems(t);
		uint64_t bytes = t->size > elems ? t->size : elems;

		if (assign) {
			rt->tensor_off[i] = -1;
			rt->tensor_size[i] = 0;
		}
		if (t->has_blob_idx || !bytes)
			continue;
		cursor = align64(cursor);
		if (assign) {
			rt->tensor_off[i] = (int64_t)cursor;
			rt->tensor_size[i] = (uint32_t)bytes;
		}
		cursor += bytes;
	}
	return align64(cursor);
}

static void v6_update_addrs(struct rknn_rt *rt, uint32_t gi)
{
	const struct rknn_graph *g = &rt->m.graphs[gi];
	uint64_t wbase = rt->weights_ext ? rt->weights_ext_dma :
					      rt->weights.dma_addr;
	uint64_t wsbase = rt->workspace_ext ? rt->workspace_ext_dma :
					      rt->workspace.dma_addr;

	for (uint32_t i = 0; i < g->n_tensors; i++) {
		const struct rknn_tensor *t = &g->tensors[i];

		rt->tensor_addr[i] = 0;
		if (t->has_blob_idx) {
			uint32_t bi = v6_resolve_blob(rt, t);

			if (bi < rt->m.n_blobs)
				rt->tensor_addr[i] =
					wbase + rt->blob_off[bi];
		} else if (rt->tensor_off[i] >= 0) {
			rt->tensor_addr[i] =
				wsbase + (uint64_t)rt->tensor_off[i];
		}
	}
}

/*
 * v6: every graph of the dynamic model carries a pre-built regcmd blob and a
 * pre-built task blob (tensors named "regcmd" / "task").  The task blob is
 * the union of the tasks of all six schedules (op f10 task_counts[0..5]):
 *  - schedule 0: single core (what AUTO/core 0/1/2 use);
 *  - schedules 1,2: cores 0 and 1 of the 2-core split (CORE_0_1);
 *  - schedules 3,4,5: cores 0,1,2 of the 3-core split (CORE_0_1_2).
 * Building the tables is a copy plus patching the DMA addresses of the
 * graph's tensors (and the input CVT registers of the op that consumes the
 * graph input) into the template's 8-byte regcmd entries
 * (block:16 | value:32 | offset:16).  Multi-core tasks of Conv/ConvRelu
 * additionally carry the PPU RDMA/DST pointers 0x6070/0x701c in their
 * second task; the official runtime fills those with the graph's
 * tempMC11_output/tempMC11_input tensors, and without them the core
 * times out (irq status 0xc0010000, require mask 0xc00).
 */
static int v6_build_tables(struct rknn_rt *rt, uint32_t gi)
{
	const struct rknn_graph *g = &rt->m.graphs[gi];
	const struct rknn_blob *rblob = &rt->m.blobs[g->regcmd_blob];
	const struct rknn_blob *tblob = &rt->m.blobs[g->task_blob];
	uint32_t sched_total[6] = {0};
	uint32_t sched_base[6] = {0};
	uint32_t entries = tblob->len / sizeof(struct rknpu_task);
	uint32_t nt;
	uint32_t *seen;
	uint32_t in_row_px = 0, in_surf = 0;
	int mc_out_t = -1, mc_in_t = -1;
	uint64_t mc_out_addr = 0, mc_in_addr = 0;
	int ret = 0;
	int n_sched = 0;

	if (!entries || rblob->len > rt->regcmd.size ||
	    (uint64_t)entries * sizeof(struct rknpu_task) > rt->tasks.size)
		return -EINVAL;
	memset(rt->regcmd.map, 0, rt->regcmd.size);
	memcpy(rt->regcmd.map, rblob->data, rblob->len);
	memset(rt->tasks.map, 0, rt->tasks.size);
	memcpy(rt->tasks.map, tblob->data,
	       (size_t)entries * sizeof(struct rknpu_task));
	nt = entries;

	/* Schedules are concatenated runs of non-decreasing op_idx; the
	 * next schedule restarts at an earlier op.  Derive the real task
	 * counts from the blob: op f10 task_counts undercounts ConvSigmoid
	 * (two tasks per count: LUT/dpu task + conv task). */
	{
		uint32_t start = 0, prev = 0;

		for (uint32_t k = 0; k < entries; k++) {
			struct rknpu_task tk;

			memcpy(&tk, (uint8_t *)rt->tasks.map +
					    (size_t)k * sizeof(tk),
			       sizeof(tk));
			if (tk.op_idx >= g->n_ops)
				return -EINVAL;
			if (k > 0 && tk.op_idx < prev) {
				if (n_sched >= 6)
					return -EINVAL;
				sched_base[n_sched] = start;
				sched_total[n_sched] = k - start;
				n_sched++;
				start = k;
			}
			prev = tk.op_idx;
		}
		if (n_sched >= 6)
			return -EINVAL;
		sched_base[n_sched] = start;
		sched_total[n_sched] = entries - start;
		n_sched++;
	}
	if (!n_sched || !sched_total[0])
		return -EINVAL;
	rt->n_tasks = nt;
	for (int s = 0; s < 6; s++) {
		rt->v6_sched_base[s] = s < n_sched ? sched_base[s] : 0;
		rt->v6_sched_total[s] = s < n_sched ? sched_total[s] : 0;
	}
	if (!rt->v6_counts || rt->v6_counts_ops != g->n_ops) {
		free(rt->v6_counts);
		rt->v6_counts = calloc(6 * (g->n_ops ? g->n_ops : 1),
				       sizeof(*rt->v6_counts));
		if (!rt->v6_counts)
			return -ENOMEM;
		rt->v6_counts_ops = g->n_ops;
	}
	memset(rt->v6_counts, 0,
	       6 * (g->n_ops ? g->n_ops : 1) * sizeof(*rt->v6_counts));
	for (int s = 0; s < n_sched; s++) {
		for (uint32_t k = sched_base[s];
		     k < sched_base[s] + sched_total[s]; k++) {
			struct rknpu_task tk;

			memcpy(&tk, (uint8_t *)rt->tasks.map +
					    (size_t)k * sizeof(tk),
			       sizeof(tk));
			rt->v6_counts[(size_t)s * g->n_ops + tk.op_idx]++;
		}
	}
	seen = calloc(g->n_ops ? g->n_ops : 1, sizeof(*seen));
	if (!seen)
		return -ENOMEM;
	for (uint32_t ti = 0; ti < g->n_tensors; ti++) {
		const char *nm = g->tensors[ti].name;

		if (!nm || strncmp(nm, "tempMC", 6) != 0)
			continue;
		if (strstr(nm, "_output"))
			mc_out_t = (int)ti;
		else if (strstr(nm, "_input"))
			mc_in_t = (int)ti;
	}
	if (mc_out_t >= 0)
		mc_out_addr = rt->tensor_addr[mc_out_t];
	if (mc_in_t >= 0)
		mc_in_addr = rt->tensor_addr[mc_in_t];
	if (g->n_inputs > 0 && g->inputs[0] < g->n_tensors) {
		const struct rknn_tensor *it = &g->tensors[g->inputs[0]];
		uint32_t C = 0, H = 0, W = 0;

		if (it->n_shape4 >= 4) {
			C = it->shape4[1];
			H = it->shape4[2];
			W = it->shape4[3];
		} else if (it->n_shape5 == 5) {
			C = it->shape5[4];
			H = it->shape5[2];
			W = it->shape5[3];
		}
		if (C >= 1 && C <= 16 && W && H) {
			uint32_t stride = (W * C + 15) & ~15u;

			in_row_px = stride / C;
			in_surf = in_row_px * (H - 1);
		}
	}

	for (int s = 0; s < n_sched; s++) {
		if (!sched_total[s])
			continue;
		/* dataconv's first task of each schedule reads the input */
		memset(seen, 0, (g->n_ops ? g->n_ops : 1) * sizeof(*seen));
		for (uint32_t k = sched_base[s];
		     k < sched_base[s] + sched_total[s]; k++) {
		struct rknpu_task tk;
		const struct rknn_op *op;
		uint64_t rel, in_addr, w_addr, b_addr, r_addr, out_addr;
		uint64_t *slot;
		uint32_t seen_idx;
		uint32_t ofs;
		uint64_t rv;
		int conv_like, convadd, convreluadd, dataconv, add_like, bn;
		int concat, ppu, resize_like, sigmoid_lut;
		int consumes_input;
		int consumes_idx;

		memcpy(&tk, (uint8_t *)rt->tasks.map +
				    (size_t)k * sizeof(struct rknpu_task),
		       sizeof(tk));
		rel = tk.regcmd_addr;
		if (tk.op_idx >= g->n_ops || tk.regcfg_amount == 0 ||
		    rel + (uint64_t)tk.regcfg_amount * 8 > rblob->len) {
			fprintf(stderr,
				"rknn_rt: v6 bad task %u (op %u off 0x%llx amt %u)\n",
				k, tk.op_idx, (unsigned long long)rel,
				tk.regcfg_amount);
			ret = -EINVAL;
			break;
		}
		tk.regcmd_addr = rt->regcmd.dma_addr + rel;
		memcpy((uint8_t *)rt->tasks.map +
			       (size_t)k * sizeof(struct rknpu_task),
		       &tk, sizeof(tk));
		op = &g->ops[tk.op_idx];
		slot = (uint64_t *)((uint8_t *)rt->regcmd.map + rel);
		/* ConvSigmoid has a DPU-only task that writes a 1024-entry
		 * lookup table to 0x4104; its 0x4020/0x5018 point at the
		 * regcmd buffer, the following conv task is a normal conv. */
		sigmoid_lut = 0;
		if (op->type && strstr(op->type, "Sigmoid")) {
			uint32_t lut_entries = 0;

			for (uint32_t j = 0; j < tk.regcfg_amount; j++)
				if ((slot[j] & 0xffff) == 0x4104 &&
				    ++lut_entries > 2) {
					sigmoid_lut = 1;
					break;
				}
		}
		conv_like = !sigmoid_lut && op->type &&
			    (strcmp(op->type, "Conv") == 0 ||
			     strcmp(op->type, "ConvRelu") == 0 ||
			     strcmp(op->type, "ConvTranspose") == 0 ||
			     strcmp(op->type, "ConvReluAdd") == 0 ||
			     strcmp(op->type, "ConvSigmoid") == 0);
		convadd = op->type && strcmp(op->type, "ConvAdd") == 0;
		convreluadd = op->type &&
			      strcmp(op->type, "ConvReluAdd") == 0;
		dataconv = op->type &&
			   strcmp(op->type, "exDataConvert") == 0;
		add_like = op->type &&
			   (strcmp(op->type, "Add") == 0 ||
			    strcmp(op->type, "Sub") == 0 ||
			    strcmp(op->type, "Mul") == 0 ||
			    strcmp(op->type, "Div") == 0);
		bn = op->type &&
		     strcmp(op->type, "BatchNormalization") == 0;
		concat = op->type && strcmp(op->type, "Concat") == 0;
		ppu = op->type && (strcmp(op->type, "MaxPool") == 0 ||
				   strcmp(op->type, "Relu") == 0);
		resize_like = op->type && strcmp(op->type, "Resize") == 0;
		in_addr = op->n_inputs > 0 ?
				  rt->tensor_addr[op->inputs[0]] : 0;
		w_addr = op->n_inputs > 1 ?
				 rt->tensor_addr[op->inputs[1]] : 0;
		b_addr = op->n_inputs > 2 ?
				 rt->tensor_addr[op->inputs[2]] : 0;
		r_addr = op->n_inputs > 3 ?
				 rt->tensor_addr[op->inputs[3]] : 0;
		out_addr = op->n_outputs > 0 ?
				   rt->tensor_addr[op->outputs[0]] : 0;
		consumes_input = 0;
		consumes_idx = -1;
		if (op->n_inputs > 0) {
			for (uint32_t a = 0; a < g->n_inputs; a++)
				if (op->inputs[0] == g->inputs[a]) {
					consumes_input = 1;
					consumes_idx = (int)a;
				}
		}
		seen_idx = seen[tk.op_idx]++;
		for (uint32_t j = 0; j < tk.regcfg_amount; j++) {
			uint32_t off, val;
			uint64_t blk;

			rv = slot[j];
			off = (uint32_t)(rv & 0xffff);
			val = (uint32_t)((rv >> 16) & 0xffffffff);
			blk = rv >> 48;
			switch (off) {
			case 0x1020:
				if (consumes_input && in_row_px)
					val = (val & 0x0000ffffu) |
					      ((in_row_px & 0xfffu) << 16);
				break;
			case 0x1070:
				if (conv_like || convadd)
					val += (uint32_t)in_addr;
				break;
			case 0x107c:
				if (consumes_input && in_row_px)
					val = in_row_px;
				break;
			case 0x1080:
				if (consumes_input && in_surf)
					val = in_surf;
				break;
			case 0x1110:
				if (conv_like || convadd)
					val += (uint32_t)w_addr;
				break;
			case 0x4020:
				if (sigmoid_lut)
					val += (uint32_t)rt->regcmd.dma_addr;
				else
					val += (uint32_t)out_addr;
				break;
			case 0x5020:
				if (conv_like || convadd)
					val += (uint32_t)b_addr;
				else if (bn)
					val += (uint32_t)w_addr;
				break;
			case 0x502c:
				if (bn)
					val += (uint32_t)b_addr;
				break;
			case 0x5018:
				if (sigmoid_lut)
					val += (uint32_t)rt->regcmd.dma_addr;
				else if (convadd || convreluadd)
					val += (uint32_t)r_addr;
				else if (dataconv)
					val += (uint32_t)(seen_idx == 0 ?
								  in_addr :
								  out_addr);
				else if (concat) {
					uint32_t it = seen_idx < op->n_inputs ?
							      op->inputs[seen_idx] :
							      op->inputs[0];

					val += (uint32_t)rt->tensor_addr[it];
				} else if (add_like || bn || resize_like)
					val += (uint32_t)in_addr;
				break;
			case 0x5038:
				if (convadd || convreluadd)
					val += (uint32_t)r_addr;
				else if (add_like)
					val += (uint32_t)w_addr;
				break;
			case 0x6070:
				if (ppu)
					val += (uint32_t)out_addr;
				else if (mc_out_addr)
					val += (uint32_t)mc_out_addr;
				break;
			case 0x701c:
				if (ppu)
					val += (uint32_t)in_addr;
				else if (mc_in_addr)
					val += (uint32_t)mc_in_addr;
				break;
			case 0x104c:
				if (consumes_idx >= 0 &&
				    rt->in_cvt_ok[consumes_idx])
					val = rt->in_cvt_con0[consumes_idx];
				break;
			case 0x1050:
				if (consumes_idx >= 0 &&
				    rt->in_cvt_ok[consumes_idx] &&
				    rt->in_cvt_c[consumes_idx] >= 1)
					val = rt->in_cvt_scale[consumes_idx][0];
				break;
			case 0x1054:
				if (consumes_idx >= 0 &&
				    rt->in_cvt_ok[consumes_idx] &&
				    rt->in_cvt_c[consumes_idx] >= 2)
					val = rt->in_cvt_scale[consumes_idx][1];
				break;
			case 0x1058:
				if (consumes_idx >= 0 &&
				    rt->in_cvt_ok[consumes_idx] &&
				    rt->in_cvt_c[consumes_idx] >= 3)
					val = rt->in_cvt_scale[consumes_idx][2];
				break;
			case 0x105c:
				if (consumes_idx >= 0 &&
				    rt->in_cvt_ok[consumes_idx] &&
				    rt->in_cvt_c[consumes_idx] >= 4)
					val = rt->in_cvt_scale[consumes_idx][3];
				break;
			case 0x1180:
				if (consumes_idx >= 0 &&
				    rt->in_cvt_ok[consumes_idx])
					val = rt->in_cvt_mask[consumes_idx];
				break;
			default:
				break;
			}
			slot[j] = (blk << 48) | ((uint64_t)val << 16) | off;
		}
		/* PC next-task command: relative regcmd offset -> absolute */
		rv = slot[tk.regcfg_amount];
		ofs = (uint32_t)(rv & 0xffff);
		if (ofs == 0x10) {
			uint32_t val = (uint32_t)((rv >> 16) & 0xffffffff);
			uint64_t blk = rv >> 48;

			if (val)
				val += (uint32_t)rt->regcmd.dma_addr;
			slot[tk.regcfg_amount] =
				(blk << 48) | ((uint64_t)val << 16) | ofs;
		}
		}
	}
	free(seen);
	if (ret)
		return ret;
	if (rknn_hw_buf_sync(rt->fd, &rt->regcmd, RKNPU_MEM_SYNC_TO_DEVICE,
			     0, rblob->len) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->tasks, RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     (uint64_t)nt * sizeof(struct rknpu_task)) < 0)
		return -EIO;
	return 0;
}

static int select_v6_graph(struct rknn_rt *rt, uint32_t gi)
{
	const struct rknn_graph *g;
	uint64_t sz;

	if (gi >= rt->m.n_graphs)
		return -EINVAL;
	g = &rt->m.graphs[gi];
	if (g->n_tensors > rt->max_tensors)
		return -EINVAL;
	sz = v6_layout(rt, gi, 1);
	if (sz > rt->workspace_size)
		return -ENOMEM;
	rt->cur_graph = (int)gi;
	v6_update_addrs(rt, gi);
	rt->n_inputs = (int)g->n_inputs;
	for (uint32_t i = 0; i < g->n_inputs; i++)
		rt->input_tensors[i] = (int)g->inputs[i];
	rt->n_outputs = (int)g->n_outputs;
	for (uint32_t i = 0; i < g->n_outputs; i++)
		rt->output_tensors[i] = (int)g->outputs[i];
	/* input preprocessing (graph f4 mean/std + input quantization): the
	 * op consuming the graph input converts the raw uint8 bytes on the
	 * NPU with the CNA CVT block */
	memset(rt->in_cvt_ok, 0, sizeof(rt->in_cvt_ok));
	memset(rt->in_cvt_con0, 0, sizeof(rt->in_cvt_con0));
	memset(rt->in_cvt_scale, 0, sizeof(rt->in_cvt_scale));
	memset(rt->in_cvt_mask, 0, sizeof(rt->in_cvt_mask));
	memset(rt->in_cvt_c, 0, sizeof(rt->in_cvt_c));
	rt->raw_input = 0;
	for (int i = 0; i < rt->n_inputs && i < RKNN_MAX_IO; i++) {
		int in_tid = rt->input_tensors[i];

		if (in_tid >= 0 && in_tid < (int)g->n_tensors &&
		    compute_input_cvt(&g->tensors[in_tid], g, (uint32_t)i,
				      &rt->in_cvt_con0[i],
				      rt->in_cvt_scale[i],
				      &rt->in_cvt_mask[i],
				      &rt->in_cvt_c[i]) == 0) {
			rt->in_cvt_ok[i] = 1;
			rt->raw_input = 1;
		}
	}
	rt->n_v6_softmax = 0;
	for (uint32_t oi = 0; oi < g->n_ops; oi++) {
		const struct rknn_op *op = &g->ops[oi];

		if (op->type && strstr(op->type, "Softmax") &&
		    op->n_inputs > 0 && op->n_outputs > 0 &&
		    rt->n_v6_softmax < RKNN_MAX_IO) {
			rt->v6_softmax_in[rt->n_v6_softmax] = op->inputs[0];
			rt->v6_softmax_out[rt->n_v6_softmax] =
				op->outputs[0];
			rt->n_v6_softmax++;
		}
	}
	for (int i = 0; i < RKNN_MAX_IO; i++) {
		free(rt->out_i8[i]);
		rt->out_i8[i] = NULL;
		free(rt->out_f32[i]);
		rt->out_f32[i] = NULL;
		rt->out_n[i] = 0;
		rt->out_bytes[i] = 0;
		rt->out_f16[i] = 0;
		rt->output_src[i] = -1;
		rt->output_softmax[i] = -1;
	}
	for (int i = 0; i < rt->n_outputs; i++) {
		int tid = rt->output_tensors[i];
		const struct rknn_tensor *t;
		uint64_t n, bytes;

		if (tid < 0 || tid >= (int)g->n_tensors)
			return -EINVAL;
		t = &g->tensors[tid];
		n = tensor_logical_elems(t);
		rt->out_n[i] = (uint32_t)n;
		rt->out_f16[i] = (n && t->size == n * 2);
		bytes = rt->out_f16[i] ? n * 2 : n;
		rt->out_bytes[i] = (uint32_t)bytes;
		rt->out_i8[i] = calloc(bytes ? (size_t)bytes : 1, 1);
		rt->out_f32[i] =
			calloc(n ? (size_t)n : 1, sizeof(float));
		if (!rt->out_i8[i] || !rt->out_f32[i])
			return -ENOMEM;
	}
	return v6_build_tables(rt, gi);
}

static int v6_run(struct rknn_rt *rt);
static int v6_postprocess(struct rknn_rt *rt);

static struct rknn_rt *create_v6(struct rknn_rt *rt, const char *dri_dev)
{
	uint32_t max_tensors = 0, max_regcmd = 0, max_tasks = 0;
	uint64_t max_ws = 0;

	for (uint32_t gi = 0; gi < rt->m.n_graphs; gi++) {
		const struct rknn_graph *g = &rt->m.graphs[gi];
		uint64_t sz;

		if (g->n_tensors > max_tensors)
			max_tensors = g->n_tensors;
		if (rt->m.blobs[g->regcmd_blob].len > max_regcmd)
			max_regcmd = rt->m.blobs[g->regcmd_blob].len;
		if (rt->m.blobs[g->task_blob].len > max_tasks)
			max_tasks = rt->m.blobs[g->task_blob].len;
		sz = v6_layout(rt, gi, 0);
		if (sz > max_ws)
			max_ws = sz;
	}
	rt->max_tensors = max_tensors;
	rt->tensor_off = calloc(max_tensors ? max_tensors : 1,
				sizeof(*rt->tensor_off));
	rt->tensor_addr = calloc(max_tensors ? max_tensors : 1,
				 sizeof(*rt->tensor_addr));
	rt->tensor_size = calloc(max_tensors ? max_tensors : 1,
				 sizeof(*rt->tensor_size));
	if (!rt->tensor_off || !rt->tensor_addr || !rt->tensor_size)
		goto err;
	rt->workspace_size = max_ws;
	rt->is_dynamic = rt->m.dynamic_shape && rt->m.n_graphs > 1;
	rt->is_v6 = 1;
	rt->run_capable = 1;
	rt->cur_graph = 0;

	rt->fd = rknn_hw_open(dri_dev);
	if (rt->fd < 0) {
		fprintf(stderr, "rknn_rt: cannot open rknpu DRM device: %s\n",
			strerror(errno));
		goto err;
	}
	if (rknn_hw_buf_alloc(rt->fd, &rt->weights,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      rt->weight_size) < 0)
		goto err;
	if (rknn_hw_buf_alloc(rt->fd, &rt->workspace,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      rt->workspace_size ? rt->workspace_size : 4096) <
	    0)
		goto err;
	if (rknn_hw_buf_alloc(rt->fd, &rt->regcmd,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      max_regcmd) < 0)
		goto err;
	if (rknn_hw_buf_alloc(rt->fd, &rt->tasks,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE |
				      RKNPU_MEM_KERNEL_MAPPING,
			      max_tasks) < 0)
		goto err;
	memset(rt->weights.map, 0, rt->weight_size);
	if (rknn_model_build_weights(&rt->m, rt->weights.map,
				     rt->weight_size) == 0) {
		fprintf(stderr, "rknn_rt: build weights failed\n");
		goto err;
	}
	memset(rt->workspace.map, 0, rt->workspace_size);
	if (rknn_hw_buf_sync(rt->fd, &rt->weights, RKNPU_MEM_SYNC_TO_DEVICE,
			     0, rt->weight_size) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->workspace,
			     RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     rt->workspace_size) < 0)
		goto err;
	if (select_v6_graph(rt, 0) < 0)
		goto err;
	return rt;
err:
	free_all(rt);
	return NULL;
}

struct rknn_rt *rknn_rt_create_mem(const uint8_t *model_data, size_t model_len,
				   const char *dri_dev)
{
	struct rknn_rt *rt;
	uint64_t cursor;
	uint32_t total_tasks = 0;

	rt = calloc(1, sizeof(*rt));
	if (!rt)
		return NULL;
	rt->fd = -1;
	for (int i = 0; i < RKNN_MAX_IO; i++) {
		rt->output_src[i] = -1;
		rt->output_softmax[i] = -1;
	}

	if (rknn_model_load_mem(model_data, model_len, &rt->m) != 0) {
		fprintf(stderr, "rknn_rt: cannot parse model (%zu bytes)\n",
			model_len);
		free(rt);
		return NULL;
	}

	/* blob offsets in the weight buffer (from the first non-empty
	 * blob, 64-byte aligned: v2 starts at 2, v6 at 1) */
	rt->blob_off = calloc(rt->m.n_blobs ? rt->m.n_blobs : 1,
			      sizeof(*rt->blob_off));
	cursor = 0;
	{
		uint32_t first = rknn_model_first_blob(&rt->m);

		for (uint32_t i = first; i < rt->m.n_blobs; i++) {
			cursor = align64(cursor);
			rt->blob_off[i] = cursor;
			cursor += rt->m.blobs[i].len;
		}
	}
	rt->weight_size = align64(cursor);

	if (v6_check_templates(&rt->m))
		return create_v6(rt, dri_dev);

	/* tensor storage layouts and workspace placement: const tensors
	 * live in the weight buffer, all others are placed sequentially in
	 * the workspace (the storage bytes of the layout, or the model's
	 * tensor size when that is larger) */
	rt->v2t = calloc(rt->m.n_tensors ? rt->m.n_tensors : 1,
			 sizeof(*rt->v2t));
	rt->tensor_off = calloc(rt->m.n_tensors ? rt->m.n_tensors : 1,
				sizeof(*rt->tensor_off));
	rt->tensor_addr = calloc(rt->m.n_tensors ? rt->m.n_tensors : 1,
				 sizeof(*rt->tensor_addr));
	rt->tensor_size = calloc(rt->m.n_tensors ? rt->m.n_tensors : 1,
				 sizeof(*rt->tensor_size));
	if (!rt->v2t || !rt->tensor_off || !rt->tensor_addr ||
	    !rt->tensor_size)
		goto err;
	{
		const struct rknn_graph *g0 =
			rt->m.n_graphs > 0 ? &rt->m.graphs[0] : NULL;

		for (uint32_t i = 0; i < rt->m.n_tensors; i++) {
			int is_input = 0;

			if (g0)
				for (uint32_t k = 0; k < g0->n_inputs; k++)
					if (g0->inputs[k] == i) {
						is_input = 1;
						break;
					}
			v2_layout_of(&rt->m.tensors[i], is_input,
				     &rt->v2t[i]);
		}
	}
	cursor = 0;
	for (uint32_t i = 0; i < rt->m.n_tensors; i++) {
		struct rknn_tensor *t = &rt->m.tensors[i];
		uint64_t bytes;

		rt->tensor_off[i] = -1;
		if (t->has_blob_idx)
			continue; /* const */
		bytes = rt->v2t[i].bytes;
		if (t->size > bytes)
			bytes = t->size;
		if (!bytes)
			continue;
		cursor = align64(cursor);
		rt->tensor_off[i] = (int64_t)cursor;
		rt->tensor_size[i] = (uint32_t)bytes;
		cursor += bytes;
	}
	rt->workspace_size = align64(cursor);

	/* graph inputs/outputs: the graph's own lists when present (they
	 * are in user-visible order), else the InputOperator/OutputOperator
	 * ops */
	if (rt->m.n_graphs > 0) {
		const struct rknn_graph *g = &rt->m.graphs[0];

		for (uint32_t i = 0; i < g->n_inputs && rt->n_inputs < RKNN_MAX_IO;
		     i++)
			rt->input_tensors[rt->n_inputs++] = (int)g->inputs[i];
		for (uint32_t i = 0; i < g->n_outputs &&
				     rt->n_outputs < RKNN_MAX_IO;
		     i++)
			rt->output_tensors[rt->n_outputs++] = (int)g->outputs[i];
	}
	if (rt->n_inputs == 0 || rt->n_outputs == 0) {
		for (uint32_t i = 0; i < rt->m.n_ops; i++) {
			struct rknn_op *op = &rt->m.ops[i];

			if (!op->type)
				continue;
			if (rt->n_inputs == 0 &&
			    op_type_is(op, "InputOperator") &&
			    op->n_outputs > 0 && rt->n_inputs < RKNN_MAX_IO)
				rt->input_tensors[rt->n_inputs++] =
					(int)op->outputs[0];
			if (rt->n_outputs == 0 &&
			    op_type_is(op, "OutputOperator") &&
			    op->n_inputs > 0 && rt->n_outputs < RKNN_MAX_IO)
				rt->output_tensors[rt->n_outputs++] =
					(int)op->inputs[0];
		}
	}
	for (int i = 0; i < rt->n_outputs; i++) {
		int t = rt->output_tensors[i];
		uint32_t dims[16], nd = 0;

		if (t < 0 || t >= (int)rt->m.n_tensors) {
			fprintf(stderr, "rknn_rt: bad output tensor %d\n", t);
			goto err;
		}
		rt->output_src[i] = t;
		if (tensor_shape4_dims(&rt->m.tensors[t], dims, &nd) < 0)
			goto err;
		rt->out_n[i] = rt->v2t[t].elems;
	}

	for (uint32_t i = 0; i < rt->m.n_ops; i++) {
		if (rt->m.ops[i].type && op_is_skipped(&rt->m.ops[i]))
			continue;
		total_tasks += rt->m.ops[i].n_tasks;
	}
	rt->n_tasks = total_tasks;
	if (total_tasks == 0) {
		if (rt->n_inputs == 0 || rt->n_outputs == 0) {
			fprintf(stderr,
				"rknn_rt: unsupported graph (in=%d out=%d tasks=0)\n",
				rt->n_inputs, rt->n_outputs);
			goto err;
		}
		rt->is_dynamic = rt->m.dynamic_shape && rt->m.n_graphs > 1;
		rt->cur_graph = 0;
		rt->run_capable = 0;
		for (int i = 0; i < rt->n_outputs; i++) {
			int tid = rt->output_tensors[i];

			if (tid >= 0 && tid < (int)rt->m.n_tensors)
				rt->out_n[i] = rt->v2t[tid].elems;
			rt->out_bytes[i] = rt->out_n[i];
			rt->out_f16[i] = 0;
			rt->out_i8[i] = calloc(rt->out_n[i] ? rt->out_n[i] : 1,
					       1);
			rt->out_f32[i] = calloc(rt->out_n[i] ? rt->out_n[i] : 1,
						sizeof(float));
			if (!rt->out_i8[i] || !rt->out_f32[i])
				goto err;
		}
		return rt;
	}
	/* execution plan: NPU task segments split at every CPU op */
	if (v2_build_plan(rt) < 0)
		goto err;
	rt->is_dynamic = rt->m.dynamic_shape && rt->m.n_graphs > 1;
	rt->run_capable = 1;
	v2_compute_input_cvt(rt);

	/* DRM device and buffers */
	rt->fd = rknn_hw_open(dri_dev);
	if (rt->fd < 0) {
		fprintf(stderr, "rknn_rt: cannot open rknpu DRM device: %s\n",
			strerror(errno));
		goto err;
	}
	if (rknn_hw_buf_alloc(rt->fd, &rt->weights,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      rt->weight_size) < 0)
		goto err;
	if (rknn_hw_buf_alloc(rt->fd, &rt->workspace,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      rt->workspace_size ? rt->workspace_size : 4096) < 0)
		goto err;
	if (rknn_hw_buf_alloc(rt->fd, &rt->regcmd,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      (uint64_t)rt->n_tasks * RKNN_TASK_REGCMD_STRIDE) < 0)
		goto err;
	if (rknn_hw_buf_alloc(rt->fd, &rt->tasks,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE |
				      RKNPU_MEM_KERNEL_MAPPING,
			      (uint64_t)rt->n_tasks *
				      sizeof(struct rknpu_task)) < 0)
		goto err;

	update_tensor_addrs(rt);

	/* fill weight buffer */
	memset(rt->weights.map, 0, rt->weight_size);
	if (rknn_model_build_weights(&rt->m, rt->weights.map, rt->weight_size) ==
	    0) {
		fprintf(stderr, "rknn_rt: build weights failed\n");
		goto err;
	}
	memset(rt->workspace.map, 0, rt->workspace_size);
	memset(rt->regcmd.map, 0, rt->regcmd.size);
	memset(rt->tasks.map, 0, rt->tasks.size);

	/* build tasks and regcmd */
	if (build_tasks(rt) < 0)
		goto err;

	/* sync the tables and the workspace pages to the device */
	if (rknn_hw_buf_sync(rt->fd, &rt->weights,
			     RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     rt->weight_size) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->workspace,
			     RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     rt->workspace_size) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->regcmd,
			     RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     rt->regcmd.size) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->tasks, RKNPU_MEM_SYNC_TO_DEVICE,
			     0, rt->tasks.size) < 0)
		goto err;

	/* output arrays */
	for (int i = 0; i < rt->n_outputs; i++) {
		uint32_t n = rt->out_n[i];

		rt->out_bytes[i] = n;
		rt->out_f16[i] = 0;
		rt->out_i8[i] = calloc(n ? n : 1, 1);
		rt->out_f32[i] = calloc(n ? n : 1, sizeof(float));
		if (!rt->out_i8[i] || !rt->out_f32[i])
			goto err;
	}
	return rt;
err:
	free_all(rt);
	return NULL;
}

struct rknn_rt *rknn_rt_create(const char *model_path, const char *dri_dev)
{
	FILE *fp = fopen(model_path, "rb");
	uint8_t *buf;
	long len;
	struct rknn_rt *rt;

	if (!fp) {
		perror("rknn_rt: fopen");
		return NULL;
	}
	fseek(fp, 0, SEEK_END);
	len = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	if (len <= 0) {
		fclose(fp);
		return NULL;
	}
	buf = malloc((size_t)len);
	if (!buf) {
		fclose(fp);
		return NULL;
	}
	if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
		fclose(fp);
		free(buf);
		return NULL;
	}
	fclose(fp);
	rt = rknn_rt_create_mem(buf, (size_t)len, dri_dev);
	free(buf);
	return rt;
}

void rknn_rt_destroy(struct rknn_rt *rt)
{
	if (rt)
		free_all(rt);
}

int rknn_rt_num_inputs(struct rknn_rt *rt)
{
	return rt->n_inputs;
}

int rknn_rt_num_outputs(struct rknn_rt *rt)
{
	return rt->n_outputs;
}

static void *ws_base(struct rknn_rt *rt)
{
	return rt->workspace_ext ? rt->workspace_ext_virt :
				   rt->workspace.map;
}

int8_t *rknn_rt_input_raw(struct rknn_rt *rt, int index)
{
	int t;

	if (!rt || !ws_base(rt))
		return NULL;
	if (index < 0 || index >= rt->n_inputs)
		return NULL;
	t = rt->input_tensors[index];
	if (t < 0 || t >= (int)rt->m.n_tensors || rt->tensor_off[t] < 0)
		return NULL;
	return (int8_t *)((uint8_t *)ws_base(rt) + rt->tensor_off[t]);
}

int rknn_rt_tensor_info(struct rknn_rt *rt, int is_output, int index,
			struct rknn_rt_tensor_info *info)
{
	const struct rknn_tensor *t;

	memset(info, 0, sizeof(*info));
	if (rt->is_v6) {
		/* v6 template model (single graph or dynamic multi-graph):
		 * report the metadata of the selected graph */
		const struct rknn_graph *g;
		uint32_t gi = (uint32_t)rt->cur_graph;
		uint32_t tid;

		if (gi >= rt->m.n_graphs)
			gi = 0;
		g = &rt->m.graphs[gi];
		if (is_output) {
			if (index < 0 || index >= rt->n_outputs ||
			    index >= (int)g->n_outputs)
				return -1;
			tid = g->outputs[index];
		} else {
			if (index < 0 || index >= rt->n_inputs ||
			    index >= (int)g->n_inputs)
				return -1;
			tid = g->inputs[index];
		}
		if (tid >= g->n_tensors)
			return -1;
		t = &g->tensors[tid];
		if (is_output) {
			if (tensor_shape4_dims(t, info->dims, &info->n_dims) <
			    0)
				return -1;
		} else {
			if (tensor_nhwc_dims(t, info->dims, &info->n_dims) < 0)
				return -1;
		}
		info->n_elems = 1;
		for (uint32_t i = 0; i < info->n_dims; i++)
			info->n_elems *= info->dims[i];
		info->dtype = tensor_dtype_of(t, info->n_elems);
		if (info->dtype == 0)
			info->size = info->n_elems * 4;
		else if (info->dtype == 1)
			info->size = info->n_elems * 2;
		else
			info->size = info->n_elems;
		if (info->dtype == 1) {
			/* FLOAT16 (softmax output): the official runtime
			 * reports it as affine with scale 1, zp 0 */
			info->scale = 1.0f;
			info->zp = 0;
			info->qnt = 1;
		} else {
			info->scale = t->q_scale;
			info->zp = t->q_zp;
			info->qnt = t->q_scale != 0.0f ? 1 : 0;
		}
		if (t->name)
			snprintf(info->name, sizeof(info->name), "%s",
				 t->name);
		return 0;
	}
	if (is_output) {
		if (index < 0 || index >= rt->n_outputs)
			return -1;
		t = &rt->m.tensors[rt->output_tensors[index]];
		if (tensor_shape4_dims(t, info->dims, &info->n_dims) < 0)
			return -1;
	} else {
		if (index < 0 || index >= rt->n_inputs)
			return -1;
		t = &rt->m.tensors[rt->input_tensors[index]];
		if (tensor_nhwc_dims(t, info->dims, &info->n_dims) < 0)
			return -1;
	}
	info->n_elems = 1;
	for (uint32_t i = 0; i < info->n_dims; i++)
		info->n_elems *= info->dims[i];
	info->size = info->n_elems; /* int8 */
	info->scale = t->q_scale;
	info->zp = t->q_zp;
	info->qnt = 1; /* affine asymmetric */
	info->dtype = 2; /* RKNN_TENSOR_INT8 */
	if (t->name)
		snprintf(info->name, sizeof(info->name), "%s", t->name);
	return 0;
}

int rknn_rt_raw_input(struct rknn_rt *rt)
{
	return rt ? rt->raw_input : 0;
}

int rknn_rt_set_input_u8(struct rknn_rt *rt, const uint8_t *data, size_t len)
{
	int8_t *dst = rknn_rt_input_raw(rt, 0);
	const struct rknn_tensor *t;
	uint32_t n;

	if (!dst)
		return -EINVAL;
	t = &rt->m.tensors[rt->input_tensors[0]];
	n = (uint32_t)tensor_logical_elems(t);
	if (!n)
		n = rt->tensor_size[rt->input_tensors[0]];
	if (len < n) {
		fprintf(stderr, "rknn_rt: input too small (%zu < %u)\n", len,
			n);
		return -EINVAL;
	}
	if (rt->raw_input) {
		/* raw uint8/uint8-quantized bytes; the CNA CVT block of the
		 * op consuming the input converts them on the NPU */
		memcpy(dst, data, n);
		return 0;
	}
	for (uint32_t i = 0; i < n; i++)
		dst[i] = (int8_t)((int)data[i] - 128);
	return 0;
}

static void dequantize_i8(const int8_t *q, float *f, uint32_t n, float scale,
			  int32_t zp)
{
	for (uint32_t i = 0; i < n; i++)
		f[i] = (float)(q[i] - zp) * scale;
}

/*
 * The official runtime dequantizes a blocked output in chunks of four along
 * each channel's H*W plane with a fused multiply-add,
 *   (float)q * scale + -(float)zp * scale,
 * and with the plain (q - zp) * scale formula for the plane tail (HW % 4)
 * and for the channels of the last, incomplete 16-channel block.  Follow the
 * same split so the float outputs match bit for bit (the two formulas differ
 * by an ULP for many q values).
 */
static void dequantize_blocked_i8(const int8_t *q, float *f, uint32_t C,
				  uint32_t hw, float scale, int32_t zp)
{
	uint32_t full_c = (C / 16) * 16;
	uint32_t vec = (hw / 4) * 4;
	float bias = -(float)zp * scale;

	for (uint32_t c = 0; c < C; c++) {
		const int8_t *qr = q + (uint64_t)c * hw;
		float *fr = f + (uint64_t)c * hw;

		if (c < full_c) {
			for (uint32_t i = 0; i < vec; i++)
				fr[i] = fmaf((float)qr[i], scale, bias);
			for (uint32_t i = vec; i < hw; i++)
				fr[i] = (float)(qr[i] - zp) * scale;
		} else {
			for (uint32_t i = 0; i < hw; i++)
				fr[i] = (float)(qr[i] - zp) * scale;
		}
	}
}

/* logical NCHW element index -> (c, h, w) of a v2 layout */
static inline void v2_chw_of(const struct v2_layout *L, uint64_t idx,
			     uint32_t *c, uint32_t *h, uint32_t *w)
{
	uint64_t hw = (uint64_t)L->H * L->W;

	*c = (uint32_t)(idx / hw);
	idx %= hw;
	*h = (uint32_t)(idx / L->W);
	*w = (uint32_t)(idx % L->W);
}

static inline int8_t v2_logical_get(const uint8_t *base,
				    const struct v2_layout *L, uint64_t idx)
{
	uint32_t c, h, w;

	v2_chw_of(L, idx, &c, &h, &w);
	return v2_elem_get(base, L, c, h, w);
}

static inline void v2_logical_set(uint8_t *base, const struct v2_layout *L,
				  uint64_t idx, int8_t v)
{
	uint32_t c, h, w;

	v2_chw_of(L, idx, &c, &h, &w);
	v2_elem_set(base, L, c, h, w, v);
}

/* ---- CPU ops between NPU task segments (no NPU task in the model) ---- */

/* Split: one output per logical channel group; each output holds its
 * channels in its own layout, the remaining bytes are zero. */
static int v2_cpu_split(struct rknn_rt *rt, uint8_t *ws,
			const struct rknn_op *op)
{
	int in_t;
	const uint8_t *in;
	const struct v2_layout *Li;
	uint32_t c_off = 0;

	if (op->n_inputs < 1 || op->n_outputs < 1)
		return -EINVAL;
	in_t = (int)op->inputs[0];
	if (in_t < 0 || in_t >= (int)rt->m.n_tensors ||
	    rt->tensor_off[in_t] < 0)
		return -EINVAL;
	in = ws + rt->tensor_off[in_t];
	Li = &rt->v2t[in_t];
	for (uint32_t k = 0; k < op->n_outputs; k++) {
		int out_t = (int)op->outputs[k];
		const struct v2_layout *Lo;
		uint8_t *out;
		uint32_t hmin, wmin;

		if (out_t < 0 || out_t >= (int)rt->m.n_tensors ||
		    rt->tensor_off[out_t] < 0)
			continue;
		out = ws + rt->tensor_off[out_t];
		Lo = &rt->v2t[out_t];
		memset(out, 0, rt->tensor_size[out_t]);
		hmin = Lo->H < Li->H ? Lo->H : Li->H;
		wmin = Lo->W < Li->W ? Lo->W : Li->W;
		for (uint32_t c = 0; c < Lo->C && c_off + c < Li->C; c++)
			for (uint32_t h = 0; h < hmin; h++)
				for (uint32_t w = 0; w < wmin; w++)
					v2_elem_set(out, Lo, c, h, w,
						    v2_elem_get(in, Li,
								c_off + c, h, w));
		c_off += Lo->C;
	}
	return 0;
}

/* Concat: logical channels of the inputs appended along C. */
static int v2_cpu_concat(struct rknn_rt *rt, uint8_t *ws,
			 const struct rknn_op *op)
{
	int out_t;
	uint8_t *out;
	const struct v2_layout *Lo;
	uint32_t c_off = 0;

	if (op->n_inputs < 1 || op->n_outputs < 1)
		return -EINVAL;
	out_t = (int)op->outputs[0];
	if (out_t < 0 || out_t >= (int)rt->m.n_tensors ||
	    rt->tensor_off[out_t] < 0)
		return -EINVAL;
	out = ws + rt->tensor_off[out_t];
	Lo = &rt->v2t[out_t];
	memset(out, 0, rt->tensor_size[out_t]);
	for (uint32_t k = 0; k < op->n_inputs; k++) {
		int in_t = (int)op->inputs[k];
		const struct v2_layout *Li;
		const uint8_t *in;
		uint32_t hmin, wmin;

		if (in_t < 0 || in_t >= (int)rt->m.n_tensors ||
		    rt->tensor_off[in_t] < 0)
			continue;
		in = ws + rt->tensor_off[in_t];
		Li = &rt->v2t[in_t];
		hmin = Li->H < Lo->H ? Li->H : Lo->H;
		wmin = Li->W < Lo->W ? Li->W : Lo->W;
		for (uint32_t c = 0; c < Li->C && c_off + c < Lo->C; c++)
			for (uint32_t h = 0; h < hmin; h++)
				for (uint32_t w = 0; w < wmin; w++)
					v2_elem_set(out, Lo, c_off + c, h, w,
						    v2_elem_get(in, Li, c, h,
								w));
		c_off += Li->C;
	}
	return 0;
}

/* Pooling on the quantized samples: AveragePool excludes the padding from
 * the divisor and rounds half to even (lrint); MaxPool takes the maximum. */
static int v2_cpu_pool(struct rknn_rt *rt, uint8_t *ws,
		       const struct rknn_op *op, int avg)
{
	int in_t, out_t;
	const uint8_t *in;
	uint8_t *out;
	const struct v2_layout *Li, *Lo;
	uint32_t kh = 1, kw = 1, sh = 1, sw = 1;
	uint32_t pt = 0, pl = 0;

	if (op->n_inputs < 1 || op->n_outputs < 1)
		return -EINVAL;
	in_t = (int)op->inputs[0];
	out_t = (int)op->outputs[0];
	if (in_t < 0 || in_t >= (int)rt->m.n_tensors ||
	    out_t < 0 || out_t >= (int)rt->m.n_tensors ||
	    rt->tensor_off[in_t] < 0 || rt->tensor_off[out_t] < 0)
		return -EINVAL;
	in = ws + rt->tensor_off[in_t];
	out = ws + rt->tensor_off[out_t];
	Li = &rt->v2t[in_t];
	Lo = &rt->v2t[out_t];
	if (op->attr.present) {
		if (op->attr.n_kernel >= 2) {
			kh = op->attr.kernel[0];
			kw = op->attr.kernel[1];
		} else if (op->attr.n_kernel == 1) {
			kh = kw = op->attr.kernel[0];
		}
		if (op->attr.n_strides >= 2) {
			sh = op->attr.strides[0];
			sw = op->attr.strides[1];
		} else if (op->attr.n_strides == 1) {
			sh = sw = op->attr.strides[0];
		}
		if (op->attr.n_pads >= 4) {
			/* [top, left, bottom, right] */
			pt = op->attr.pads[0];
			pl = op->attr.pads[1];
		} else if (op->attr.n_pads == 2) {
			pt = pl = op->attr.pads[0];
		} else if (op->attr.n_pads == 1) {
			pt = pl = op->attr.pads[0];
		}
	}
	if (!kh || !kw || !sh || !sw)
		return -EINVAL;
	memset(out, 0, rt->tensor_size[out_t]);
	for (uint32_t c = 0; c < Lo->C && c < Li->C; c++) {
		for (uint32_t h = 0; h < Lo->H; h++) {
			for (uint32_t w = 0; w < Lo->W; w++) {
				int32_t acc = avg ? 0 : -1000;
				int32_t cnt = 0;
				int64_t ih0 = (int64_t)h * sh - (int64_t)pt;
				int64_t iw0 = (int64_t)w * sw - (int64_t)pl;

				for (uint32_t ky = 0; ky < kh; ky++) {
					int64_t ih = ih0 + (int64_t)ky;

					if (ih < 0 || ih >= (int64_t)Li->H)
						continue;
					for (uint32_t kx = 0; kx < kw; kx++) {
						int64_t iw = iw0 + (int64_t)kx;
						int32_t v;

						if (iw < 0 || iw >= (int64_t)Li->W)
							continue;
						v = v2_elem_get(in, Li, c,
								(uint32_t)ih,
								(uint32_t)iw);
						if (avg) {
							acc += v;
							cnt++;
						} else if (v > acc) {
							acc = v;
						}
					}
				}
				if (avg) {
					int32_t q = cnt ? (int32_t)lrint(
								   (double)acc /
								   (double)cnt) :
							  0;

					if (q < -128)
						q = -128;
					if (q > 127)
						q = 127;
					v2_elem_set(out, Lo, c, h, w,
						    (int8_t)q);
				} else {
					if (acc < -128)
						acc = -128;
					if (acc > 127)
						acc = 127;
					v2_elem_set(out, Lo, c, h, w,
						    (int8_t)acc);
				}
			}
		}
	}
	return 0;
}

/* Reshape: logical NCHW order flattened and stored in the output layout. */
static int v2_cpu_reshape(struct rknn_rt *rt, uint8_t *ws,
			  const struct rknn_op *op)
{
	int in_t, out_t;
	const struct v2_layout *Li, *Lo;
	const uint8_t *in;
	uint8_t *out;
	uint64_t n;

	if (op->n_inputs < 1 || op->n_outputs < 1)
		return -EINVAL;
	in_t = (int)op->inputs[0];
	out_t = (int)op->outputs[0];
	if (in_t < 0 || in_t >= (int)rt->m.n_tensors ||
	    out_t < 0 || out_t >= (int)rt->m.n_tensors ||
	    rt->tensor_off[in_t] < 0 || rt->tensor_off[out_t] < 0)
		return -EINVAL;
	in = ws + rt->tensor_off[in_t];
	out = ws + rt->tensor_off[out_t];
	Li = &rt->v2t[in_t];
	Lo = &rt->v2t[out_t];
	n = Li->elems < Lo->elems ? Li->elems : Lo->elems;
	memset(out, 0, rt->tensor_size[out_t]);
	for (uint64_t i = 0; i < n; i++)
		v2_logical_set(out, Lo, i, v2_logical_get(in, Li, i));
	return 0;
}

/* Softmax: dequantize with the input scale/zp, softmax in double, requantize
 * to the output scale/zp (the arithmetic of the runtime's CPU tail). */
static int v2_cpu_softmax(struct rknn_rt *rt, uint8_t *ws,
			  const struct rknn_op *op)
{
	int in_t, out_t;
	const struct rknn_tensor *ti, *to;
	const struct v2_layout *Li, *Lo;
	const uint8_t *in;
	uint8_t *out;
	uint32_t n;
	double *f;
	double mx = -1e30, sum = 0;

	if (op->n_inputs < 1 || op->n_outputs < 1)
		return -EINVAL;
	in_t = (int)op->inputs[0];
	out_t = (int)op->outputs[0];
	if (in_t < 0 || in_t >= (int)rt->m.n_tensors ||
	    out_t < 0 || out_t >= (int)rt->m.n_tensors ||
	    rt->tensor_off[in_t] < 0 || rt->tensor_off[out_t] < 0)
		return -EINVAL;
	ti = &rt->m.tensors[in_t];
	to = &rt->m.tensors[out_t];
	Li = &rt->v2t[in_t];
	Lo = &rt->v2t[out_t];
	in = ws + rt->tensor_off[in_t];
	out = ws + rt->tensor_off[out_t];
	n = Lo->elems ? Lo->elems : Li->elems;
	if ((uint64_t)n > Li->elems)
		n = Li->elems;
	f = malloc((size_t)(n ? n : 1) * sizeof(double));
	if (!f)
		return -ENOMEM;
	for (uint32_t k = 0; k < n; k++) {
		int8_t q = v2_logical_get(in, Li, k);

		f[k] = (double)(q - ti->q_zp) * ti->q_scale;
		if (f[k] > mx)
			mx = f[k];
	}
	for (uint32_t k = 0; k < n; k++) {
		f[k] = exp(f[k] - mx);
		sum += f[k];
	}
	memset(out, 0, rt->tensor_size[out_t]);
	for (uint32_t k = 0; k < n; k++) {
		float p = (float)(f[k] / sum);
		long q = lrintf(p / to->q_scale + to->q_zp);

		if (q < -128)
			q = -128;
		if (q > 127)
			q = 127;
		v2_logical_set(out, Lo, k, (int8_t)q);
	}
	free(f);
	return 0;
}

static int v2_cpu_op(struct rknn_rt *rt, uint32_t oi)
{
	const struct rknn_op *op = &rt->m.ops[oi];
	uint8_t *ws = ws_base(rt);

	if (!ws || !op->type)
		return -EINVAL;
	if (op_type_is(op, "Split"))
		return v2_cpu_split(rt, ws, op);
	if (op_type_is(op, "Concat"))
		return v2_cpu_concat(rt, ws, op);
	if (op_type_is(op, "AveragePool"))
		return v2_cpu_pool(rt, ws, op, 1);
	if (op_type_is(op, "MaxPool"))
		return v2_cpu_pool(rt, ws, op, 0);
	if (op_type_is(op, "Reshape"))
		return v2_cpu_reshape(rt, ws, op);
	if (strstr(op->type, "Softmax"))
		return v2_cpu_softmax(rt, ws, op);
	fprintf(stderr, "rknn_rt: unsupported CPU op %u type %s\n", oi,
		op->type);
	return -EINVAL;
}

/*
 * Convert an output tensor from its storage layout to the logical
 * contiguous NCHW order and dequantize it: a blocked tensor is read plane by
 * plane (plane = align64(H * W * 16)), a linear NCHW tensor is copied and an
 * NHWC tensor transposed.
 */
static int convert_output(struct rknn_rt *rt, int oi)
{
	int o_tid = rt->output_tensors[oi];
	const struct rknn_tensor *o = &rt->m.tensors[o_tid];
	const struct v2_layout *L = &rt->v2t[o_tid];
	const uint8_t *src;
	int8_t *dst = rt->out_i8[oi];
	uint64_t n = rt->out_n[oi];
	uint32_t C, H, W;

	if (rt->tensor_off[o_tid] < 0)
		return -EINVAL;
	src = (const uint8_t *)ws_base(rt) + rt->tensor_off[o_tid];
	C = L->C;
	H = L->H;
	W = L->W;
	if (L->order == 1 || L->order == 2) {
		if ((uint64_t)C * H * W < n)
			n = (uint64_t)C * H * W;
	} else if (L->elems < n) {
		n = L->elems;
	}
	if (L->order == 1) {
		uint64_t hw = (uint64_t)H * W;

		for (uint32_t c = 0; c < C; c++) {
			const uint8_t *sr = src +
				(uint64_t)(c >> 4) * L->plane + (c & 15);
			int8_t *dr = dst + (uint64_t)c * hw;

			for (uint64_t i = 0; i < hw; i++)
				dr[i] = (int8_t)sr[i * 16];
		}
	} else if (L->order == 2) {
		uint64_t hw = (uint64_t)H * W;

		for (uint32_t c = 0; c < C; c++)
			for (uint64_t i = 0; i < hw; i++)
				dst[(uint64_t)c * hw + i] =
					(int8_t)src[i * C + c];
	} else {
		memcpy(dst, src, (size_t)n);
	}
	if (L->order == 1 && n == (uint64_t)C * H * W)
		dequantize_blocked_i8(dst, rt->out_f32[oi], C, H * W,
				      o->q_scale, o->q_zp);
	else
		dequantize_i8(dst, rt->out_f32[oi], (uint32_t)n, o->q_scale,
			      o->q_zp);
	return 0;
}

static int postprocess(struct rknn_rt *rt)
{
	for (int i = 0; i < rt->n_outputs; i++) {
		if (convert_output(rt, i) < 0)
			return -EIO;
	}
	return 0;
}

/* debug aid: RKNN_DUMP_RC=prefix writes the built task/regcmd images and
 * the tensor DMA addresses the regcmd was patched with */
static void v2_debug_dump_rc(struct rknn_rt *rt)
{
	const char *p = getenv("RKNN_DUMP_RC");
	char path[512];
	FILE *fp;

	if (!p || !p[0])
		return;
	snprintf(path, sizeof(path), "%s.rc", p);
	fp = fopen(path, "wb");
	if (fp) {
		fwrite(rt->regcmd.map, 1,
		       (size_t)rt->n_tasks * RKNN_TASK_REGCMD_STRIDE, fp);
		fclose(fp);
	}
	snprintf(path, sizeof(path), "%s.tasks", p);
	fp = fopen(path, "wb");
	if (fp) {
		fwrite(rt->tasks.map, sizeof(struct rknpu_task), rt->n_tasks,
		       fp);
		fclose(fp);
	}
	snprintf(path, sizeof(path), "%s.info", p);
	fp = fopen(path, "w");
	if (fp) {
		fprintf(fp, "n_tasks %u\n", rt->n_tasks);
		fprintf(fp, "regcmd_dma 0x%llx\n",
			(unsigned long long)rt->regcmd.dma_addr);
		fprintf(fp, "tasks_dma 0x%llx\n",
			(unsigned long long)rt->tasks.dma_addr);
		fprintf(fp, "ws_dma 0x%llx\n",
			(unsigned long long)(rt->workspace_ext ?
						     rt->workspace_ext_dma :
						     rt->workspace.dma_addr));
		fprintf(fp, "weights_dma 0x%llx\n",
			(unsigned long long)(rt->weights_ext ?
						     rt->weights_ext_dma :
						     rt->weights.dma_addr));
		for (uint32_t i = 0; i < rt->m.n_tensors; i++)
			fprintf(fp, "t %u 0x%llx\n", i,
				(unsigned long long)rt->tensor_addr[i]);
		fclose(fp);
	}
}

/* debug aid: RKNN_DUMP_WS=prefix writes the workspace after every step */
static void v2_debug_dump(struct rknn_rt *rt, uint32_t step)
{
	const char *p = getenv("RKNN_DUMP_WS");
	const char *pm = getenv("RKNN_DUMP_MAX");
	char path[512];
	FILE *fp;
	void *base = ws_base(rt);

	if (!p || !p[0] || !base)
		return;
	if (pm && (long)step > atol(pm))
		return;
	if (step == 0) {
		snprintf(path, sizeof(path), "%s.layout.txt", p);
		fp = fopen(path, "w");
		if (fp) {
			for (uint32_t i = 0; i < rt->m.n_tensors; i++)
				fprintf(fp,
					"%u\t%lld\t%u\t%u\t%u\t%u\t%u\t%u\t%u\n",
					i, (long long)rt->tensor_off[i],
					rt->tensor_size[i], rt->v2t[i].order,
					rt->v2t[i].C, rt->v2t[i].H,
					rt->v2t[i].W, rt->v2t[i].plane,
					rt->v2t[i].elems);
			fclose(fp);
		}
	}
	snprintf(path, sizeof(path), "%s.%03u.bin", p, step);
	fp = fopen(path, "wb");
	if (!fp)
		return;
	fwrite(base, 1, rt->workspace_size, fp);
	fclose(fp);
}

int rknn_rt_run(struct rknn_rt *rt)
{
	struct rknn_hw_buf *ws =
		rt->workspace_ext ? &rt->workspace_ext_buf : &rt->workspace;
	int can_sync = ws->handle != 0;
	int ret;

	if (rt->is_v6)
		return v6_run(rt);
	if (!rt->run_capable || rt->fd < 0)
		return -EOPNOTSUPP;
	if (!rt->v2steps)
		return -EOPNOTSUPP;
	for (int i = 0; i < rt->n_inputs && can_sync; i++) {
		int t = rt->input_tensors[i];

		if (t < 0 || rt->tensor_off[t] < 0)
			continue;
		ret = rknn_hw_buf_sync(rt->fd, ws, RKNPU_MEM_SYNC_TO_DEVICE,
				       (uint64_t)rt->tensor_off[t],
				       rt->tensor_size[t]);
		if (ret < 0)
			return ret;
	}
	v2_debug_dump_rc(rt);
	v2_debug_dump(rt, 0);
	/* one NPU submit per task segment (the model's CPU ops split the NPU
	 * work); CPU ops run between the segments on the workspace copies */
	for (uint32_t s = 0; s < rt->n_v2steps; s++) {
		struct v2_step *st = &rt->v2steps[s];

		if (st->kind == 0) {
			struct rknpu_submit sub;

			memset(&sub, 0, sizeof(sub));
			sub.flags = RKNPU_JOB_PC | RKNPU_JOB_PINGPONG;
			sub.timeout = 6000;
			sub.task_start = st->task_start;
			sub.task_number =
				st->task_count ? st->task_count : 1;
			sub.priority = 0;
			sub.task_obj_addr = rt->tasks.obj_addr;
			sub.iommu_domain_id = 0;
			sub.task_base_addr = 0;
			sub.core_mask = RKNPU_CORE0_MASK;
			sub.fence_fd = -1;
			sub.subcore_task[0].task_start = st->task_start;
			sub.subcore_task[0].task_number = st->task_count;
			ret = rknn_hw_submit(rt->fd, &sub);
			if (ret < 0) {
				fprintf(stderr,
					"rknn_rt: SUBMIT step %u failed: %s (counter=%u)\n",
					s, strerror(-ret), sub.task_counter);
				return ret;
			}
			if (can_sync) {
				ret = rknn_hw_buf_sync(
					rt->fd, ws,
					RKNPU_MEM_SYNC_FROM_DEVICE, 0,
					rt->workspace_size);
				if (ret < 0)
					return ret;
			}
			v2_debug_dump(rt, s + 1);
		} else {
			if (can_sync) {
				ret = rknn_hw_buf_sync(
					rt->fd, ws,
					RKNPU_MEM_SYNC_FROM_DEVICE, 0,
					rt->workspace_size);
				if (ret < 0)
					return ret;
			}
			ret = v2_cpu_op(rt, st->op);
			if (ret < 0)
				return ret;
			if (can_sync) {
				ret = rknn_hw_buf_sync(
					rt->fd, ws,
					RKNPU_MEM_SYNC_TO_DEVICE, 0,
					rt->workspace_size);
				if (ret < 0)
					return ret;
			}
			v2_debug_dump(rt, s + 1);
		}
	}
	if (can_sync) {
		ret = rknn_hw_buf_sync(rt->fd, ws, RKNPU_MEM_SYNC_FROM_DEVICE,
				       0, rt->workspace_size);
		if (ret < 0)
			return ret;
	}
	rt->runs_done++;
	return postprocess(rt);
}

const int8_t *rknn_rt_output_i8(struct rknn_rt *rt, int index, uint32_t *n)
{
	if (index < 0 || index >= rt->n_outputs)
		return NULL;
	if (n)
		*n = rt->out_n[index];
	return rt->out_i8[index];
}

const float *rknn_rt_output_f32(struct rknn_rt *rt, int index, uint32_t *n)
{
	if (index < 0 || index >= rt->n_outputs)
		return NULL;
	if (n)
		*n = rt->out_n[index];
	return rt->out_f32[index];
}

uint32_t rknn_rt_output_raw_bytes(struct rknn_rt *rt, int index)
{
	if (!rt || index < 0 || index >= rt->n_outputs)
		return 0;
	return rt->out_bytes[index] ? rt->out_bytes[index] :
				      rt->out_n[index];
}

/*
 * One v6 submit.  starts[c]/counts[c] are the task ranges of core c in the
 * task buffer.  The driver's multi-core layout:
 *  - use_core_num 1 or 2: subcore_task[core_index] (cores 0..2 in place)
 *  - use_core_num 3 (mask 0x7): subcore_task[core_index + 2] is what the
 *    commit path reads, so [2]/[3]/[4] carry core 0/1/2 (and [0]/[1] repeat
 *    core 0/1, as the official runtime fills them).
 */
static int v6_op_no_pingpong(const struct rknn_op *op)
{
	/* ConvSigmoid's DPU-only task (1024 LUT writes to 0x4104) must run
	 * in a submit without PINGPONG, like the official runtime does. */
	return op && op->type && strstr(op->type, "Sigmoid") != NULL;
}

static int v6_submit_job(struct rknn_rt *rt, uint32_t core_mask,
			 const uint32_t starts[3], const uint32_t counts[3],
			 int use_pingpong)
{
	struct rknpu_submit s;
	uint32_t first = 0, total = 0;
	int ncores = 0, first_set = 0;

	for (int c = 0; c < 3; c++) {
		if (!(core_mask & (1u << c)))
			continue;
		ncores++;
		total += counts[c];
		if (!first_set) {
			first = starts[c];
			first_set = 1;
		}
	}
	memset(&s, 0, sizeof(s));
	s.flags = RKNPU_JOB_PC |
		  (use_pingpong ? RKNPU_JOB_PINGPONG : 0);
	s.timeout = 6000;
	s.task_start = first;
	s.task_number = total;
	s.priority = 0;
	s.task_obj_addr = rt->tasks.obj_addr;
	s.iommu_domain_id = 0;
	s.task_base_addr = 0;
	s.core_mask = core_mask;
	s.fence_fd = -1;
	if (ncores == 3) {
		s.subcore_task[0].task_start = starts[0];
		s.subcore_task[0].task_number = counts[0];
		s.subcore_task[1].task_start = starts[1];
		s.subcore_task[1].task_number = counts[1];
		s.subcore_task[2].task_start = starts[0];
		s.subcore_task[2].task_number = counts[0];
		s.subcore_task[3].task_start = starts[1];
		s.subcore_task[3].task_number = counts[1];
		s.subcore_task[4].task_start = starts[2];
		s.subcore_task[4].task_number = counts[2];
	} else {
		for (int c = 0; c < 3; c++) {
			s.subcore_task[c].task_start = starts[c];
			s.subcore_task[c].task_number = counts[c];
		}
	}
	return rknn_hw_submit(rt->fd, &s);
}

static int v6_run(struct rknn_rt *rt)
{
	const struct rknn_graph *g = &rt->m.graphs[rt->cur_graph];
	struct rknn_hw_buf *ws =
		rt->workspace_ext ? &rt->workspace_ext_buf : &rt->workspace;
	int can_sync = ws->handle != 0;
	uint32_t req, mask = 0;
	int sched[3] = {-1, -1, -1};
	int multi = 0;
	int ret;

	if (!rt->run_capable || rt->fd < 0)
		return -EOPNOTSUPP;
	for (int i = 0; i < rt->n_inputs; i++) {
		int t = rt->input_tensors[i];

		if (!can_sync)
			break;
		if (t < 0 || rt->tensor_off[t] < 0)
			continue;
		ret = rknn_hw_buf_sync(rt->fd, ws,
				       RKNPU_MEM_SYNC_TO_DEVICE,
				       (uint64_t)rt->tensor_off[t],
				       rt->tensor_size[t]);
		if (ret < 0)
			return ret;
	}
	req = rt->core_mask;
	if (req == 0 || req == 1) {
		mask = 1;
	} else if (req == 2 || req == 4) {
		mask = req;
	} else if (req == 3) {
		if (rt->v6_sched_total[1] && rt->v6_sched_total[2]) {
			sched[0] = 1;
			sched[1] = 2;
			multi = 1;
			mask = 3;
		} else {
			mask = 1;
		}
	} else if (req == 7) {
		if (rt->v6_sched_total[3] && rt->v6_sched_total[4] &&
		    rt->v6_sched_total[5]) {
			sched[0] = 3;
			sched[1] = 4;
			sched[2] = 5;
			multi = 1;
			mask = 7;
		} else if (rt->v6_sched_total[1] && rt->v6_sched_total[2]) {
			sched[0] = 1;
			sched[1] = 2;
			multi = 1;
			mask = 3;
		} else {
			mask = 1;
		}
	} else {
		return -EINVAL;
	}
	if (!multi) {
		uint32_t pos = rt->v6_sched_base[0];
		uint32_t cur_start = 0, cur_count = 0;

		if (!rt->v6_sched_total[0])
			return -EOPNOTSUPP;
		for (uint32_t oi = 0; oi < g->n_ops; oi++) {
			uint32_t cnt = rt->v6_counts[oi];

			if (!cnt)
				continue;
			if (v6_op_no_pingpong(&g->ops[oi])) {
				uint32_t starts[3], counts[3];
				uint32_t i;

				if (cur_count) {
					for (i = 0; i < 3; i++) {
						starts[i] = cur_start;
						counts[i] = cur_count;
					}
					ret = v6_submit_job(rt, mask, starts,
							    counts, 1);
					if (ret < 0) {
						fprintf(stderr,
							"rknn_rt: v6 SUBMIT failed: %s\n",
							strerror(-ret));
						return ret;
					}
					cur_count = 0;
				}
				for (i = 0; i < 3; i++) {
					starts[i] = pos;
					counts[i] = cnt;
				}
				ret = v6_submit_job(rt, mask, starts, counts,
						    0);
				if (ret < 0) {
					fprintf(stderr,
						"rknn_rt: v6 SUBMIT(no pp) failed: %s\n",
						strerror(-ret));
					return ret;
				}
			} else {
				if (!cur_count)
					cur_start = pos;
				cur_count += cnt;
			}
			pos += cnt;
		}
		if (cur_count) {
			uint32_t starts[3], counts[3];

			for (int i = 0; i < 3; i++) {
				starts[i] = cur_start;
				counts[i] = cur_count;
			}
			ret = v6_submit_job(rt, mask, starts, counts, 1);
			if (ret < 0) {
				fprintf(stderr,
					"rknn_rt: v6 SUBMIT failed: %s\n",
					strerror(-ret));
				return ret;
			}
		}
	} else {
		uint32_t next[3] = {0, 0, 0};

		for (int c = 0; c < 3; c++)
			if (sched[c] >= 0)
				next[c] = rt->v6_sched_base[sched[c]];
		for (uint32_t oi = 0; oi < g->n_ops; oi++) {
			uint32_t starts[3] = {0, 0, 0};
			uint32_t counts[3] = {0, 0, 0};
			uint32_t cmask = 0;

			for (int c = 0; c < 3; c++) {
				uint32_t cnt;

				if (sched[c] < 0)
					continue;
				cnt = rt->v6_counts[(size_t)sched[c] * g->n_ops +
						    oi];
				starts[c] = next[c];
				counts[c] = cnt;
				next[c] += cnt;
				if (cnt)
					cmask |= 1u << c;
			}
			if (!cmask)
				continue;
			ret = v6_submit_job(
				rt, cmask, starts, counts,
				!v6_op_no_pingpong(&g->ops[oi]));
			if (ret < 0) {
				fprintf(stderr,
					"rknn_rt: v6 op %u SUBMIT failed: %s\n",
					oi, strerror(-ret));
				return ret;
			}
		}
	}
	if (can_sync) {
		ret = rknn_hw_buf_sync(rt->fd, ws, RKNPU_MEM_SYNC_FROM_DEVICE,
				       0, rt->workspace_size);
		if (ret < 0)
			return ret;
	}
	rt->runs_done++;
	return v6_postprocess(rt);
}

static int v6_postprocess(struct rknn_rt *rt)
{
	const struct rknn_graph *g = &rt->m.graphs[rt->cur_graph];
	uint8_t *ws = ws_base(rt);

	for (int oi = 0; oi < rt->n_outputs; oi++) {
		int tid = rt->output_tensors[oi];
		const struct rknn_tensor *to;
		int soft_in = -1;
		uint32_t n;

		if (tid < 0 || tid >= (int)g->n_tensors)
			return -EINVAL;
		to = &g->tensors[tid];
		n = rt->out_n[oi];
		for (int s = 0; s < rt->n_v6_softmax; s++) {
			if ((int)rt->v6_softmax_out[s] == tid) {
				soft_in = (int)rt->v6_softmax_in[s];
				break;
			}
		}
		if (soft_in >= 0 && soft_in < (int)g->n_tensors &&
		    rt->tensor_off[soft_in] >= 0) {
			const struct rknn_tensor *ti = &g->tensors[soft_in];
			uint32_t nin = (uint32_t)tensor_elems(ti);
			const uint8_t *src = ws + rt->tensor_off[soft_in];
			int in_f16 = ti->q_scale == 0.0f &&
				     (uint64_t)ti->size >= (uint64_t)nin * 2;
			double *f;
			double mx = -1e300, sum = 0;
			uint16_t *dst16 = (uint16_t *)rt->out_i8[oi];
			uint8_t *wso = rt->tensor_off[tid] >= 0 ?
					       ws + rt->tensor_off[tid] :
					       NULL;

			if (nin > n)
				nin = n;
			f = calloc(nin ? nin : 1, sizeof(double));
			if (!f)
				return -ENOMEM;
			for (uint32_t k = 0; k < nin; k++) {
				if (in_f16) {
					uint16_t h;

					memcpy(&h, src + 2 * k, 2);
					f[k] = (double)f16_to_f32(h);
				} else {
					int8_t q = (int8_t)src[k];

					f[k] = (double)(q - ti->q_zp) *
					       ti->q_scale;
				}
				if (f[k] > mx)
					mx = f[k];
			}
			for (uint32_t k = 0; k < nin; k++) {
				f[k] = exp(f[k] - mx);
				sum += f[k];
			}
			for (uint32_t k = 0; k < n; k++) {
				double p = k < nin ? f[k] / sum : 0.0;

				if (rt->out_f16[oi]) {
					uint16_t h = f32_to_f16((float)p);

					dst16[k] = h;
					if (wso)
						memcpy(wso + 2 * k, &h, 2);
					rt->out_f32[oi][k] = f16_to_f32(h);
				} else {
					int32_t q = (int32_t)lrint(
						p / to->q_scale + to->q_zp);

					if (q < -128)
						q = -128;
					if (q > 127)
						q = 127;
					rt->out_i8[oi][k] = (int8_t)q;
					rt->out_f32[oi][k] =
						(float)(q - to->q_zp) *
						to->q_scale;
					if (wso)
						wso[k] = (uint8_t)q;
				}
			}
			free(f);
		} else if (rt->tensor_off[tid] >= 0) {
			const uint8_t *src = ws + rt->tensor_off[tid];
			int blocked = to->n_shape5 == 5 &&
				      to->shape5[4] == 16 &&
				      to->n_shape4 >= 4;

			if (blocked) {
				/* NC1HWC2 storage [N, C1, H, W, 16] ->
				 * logical NCHW */
				uint32_t N = to->shape4[0];
				uint32_t C = to->shape4[1];
				uint32_t H = to->shape5[2];
				uint32_t W = to->shape5[3];
				uint32_t C1 = to->shape5[1];
				uint32_t HW = H * W;

				if (rt->out_f16[oi]) {
					uint16_t *d16 =
						(uint16_t *)rt->out_i8[oi];

					for (uint32_t nn = 0; nn < N; nn++)
						for (uint32_t c = 0; c < C; c++)
							for (uint32_t hw = 0;
							     hw < HW; hw++) {
								uint16_t h;
								size_t si =
									((((size_t)nn *
									   C1 +
									   (c >> 4)) *
									  HW +
									  hw) *
									 16) +
									(c & 15);
								size_t di =
									(((size_t)nn *
									  C +
									  c) *
									 HW) +
									hw;

								memcpy(&h,
								       src +
									       2 * si,
								       2);
								d16[di] = h;
								rt->out_f32[oi]
									[di] =
									f16_to_f32(
										h);
							}
				} else {
					int8_t *d = rt->out_i8[oi];

					for (uint32_t nn = 0; nn < N; nn++)
						for (uint32_t c = 0; c < C; c++)
							for (uint32_t hw = 0;
							     hw < HW; hw++) {
								size_t si =
									((((size_t)nn *
									   C1 +
									   (c >> 4)) *
									  HW +
									  hw) *
									 16) +
									(c & 15);
								size_t di =
									(((size_t)nn *
									  C +
									  c) *
									 HW) +
									hw;
								int8_t q = (int8_t)
									src[si];

								d[di] = q;
								rt->out_f32[oi]
									[di] =
									(float)(q -
									       to->q_zp) *
									to->q_scale;
							}
				}
			} else if (rt->out_f16[oi]) {
				uint16_t *d = (uint16_t *)rt->out_i8[oi];

				for (uint32_t k = 0; k < n; k++) {
					uint16_t h;

					memcpy(&h, src + 2 * k, 2);
					d[k] = h;
					rt->out_f32[oi][k] = f16_to_f32(h);
				}
			} else {
				int8_t *d = rt->out_i8[oi];

				for (uint32_t k = 0; k < n; k++) {
					int8_t q = (int8_t)src[k];

					d[k] = q;
					rt->out_f32[oi][k] =
						(float)(q - to->q_zp) *
						to->q_scale;
				}
			}
		}
	}
	return 0;
}

int rknn_rt_fd(struct rknn_rt *rt)
{
	return rt ? rt->fd : -1;
}

int rknn_rt_is_dynamic(struct rknn_rt *rt)
{
	return rt ? rt->is_dynamic : 0;
}

int rknn_rt_is_v6(struct rknn_rt *rt)
{
	return rt ? rt->is_v6 : 0;
}

int rknn_rt_is_run_capable(struct rknn_rt *rt)
{
	return rt ? rt->run_capable : 0;
}

int rknn_rt_set_core_mask(struct rknn_rt *rt, uint32_t mask)
{
	if (!rt)
		return -EINVAL;
	switch (mask) {
	case 0: /* AUTO */
	case 1: /* core 0 */
	case 2: /* core 1 */
	case 4: /* core 2 */
	case 3: /* cores 0+1 */
	case 7: /* cores 0+1+2 */
		rt->core_mask = mask;
		return 0;
	default:
		return -EINVAL;
	}
}

uint64_t rknn_rt_weight_size(struct rknn_rt *rt)
{
	return rt ? rt->weight_size : 0;
}

uint64_t rknn_rt_workspace_size(struct rknn_rt *rt)
{
	return rt ? rt->workspace_size : 0;
}

int rknn_rt_dynamic_range(struct rknn_rt *rt, int input_index,
			  struct rknn_rt_range *out)
{
	uint32_t n;

	if (!rt || !out || !rt->is_dynamic || !rt->m.graphs)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (input_index < 0 || input_index >= rt->n_inputs)
		return -EINVAL;
	n = rt->m.n_graphs;
	if (n > 512)
		n = 512;
	out->shape_number = n;
	for (uint32_t gi = 0; gi < n; gi++) {
		const struct rknn_graph *g = &rt->m.graphs[gi];
		const struct rknn_tensor *t;
		uint32_t dims[16], nd = 0, tid;

		if ((uint32_t)input_index >= g->n_inputs)
			return -EINVAL;
		tid = g->inputs[input_index];
		if (tid >= g->n_tensors)
			return -EINVAL;
		t = &g->tensors[tid];
		if (tensor_nhwc_dims(t, dims, &nd) < 0)
			return -EINVAL;
		if (gi == 0) {
			out->n_dims = nd;
			if (t->name)
				snprintf(out->name, sizeof(out->name), "%s",
					 t->name);
		}
		if (nd > 16)
			nd = 16;
		for (uint32_t d = 0; d < nd; d++)
			out->dims[gi][d] = dims[d];
	}
	return 0;
}

static int refresh_graph_io(struct rknn_rt *rt, uint32_t gi)
{
	const struct rknn_graph *g = &rt->m.graphs[gi];
	uint32_t n;

	for (int i = 0; i < RKNN_MAX_IO; i++) {
		free(rt->out_i8[i]);
		rt->out_i8[i] = NULL;
		free(rt->out_f32[i]);
		rt->out_f32[i] = NULL;
		rt->out_n[i] = 0;
		rt->output_src[i] = -1;
		rt->output_softmax[i] = -1;
	}
	rt->cur_graph = (int)gi;
	n = g->n_inputs < RKNN_MAX_IO ? g->n_inputs : RKNN_MAX_IO;
	rt->n_inputs = (int)n;
	for (uint32_t i = 0; i < n; i++)
		rt->input_tensors[i] = (int)g->inputs[i];
	n = g->n_outputs < RKNN_MAX_IO ? g->n_outputs : RKNN_MAX_IO;
	rt->n_outputs = (int)n;
	for (uint32_t i = 0; i < n; i++) {
		rt->output_tensors[i] = (int)g->outputs[i];
		if (g->outputs[i] < g->n_tensors)
			rt->out_n[i] = (uint32_t)tensor_elems(
				&g->tensors[g->outputs[i]]);
		rt->out_bytes[i] = rt->out_n[i];
		rt->out_f16[i] = 0;
		rt->out_i8[i] = calloc(rt->out_n[i] ? rt->out_n[i] : 1, 1);
		rt->out_f32[i] =
			calloc(rt->out_n[i] ? rt->out_n[i] : 1, sizeof(float));
		if (!rt->out_i8[i] || !rt->out_f32[i])
			return -ENOMEM;
	}
	return 0;
}

int rknn_rt_set_input_shapes(struct rknn_rt *rt, int n_inputs,
			     const uint32_t dims[][16],
			     const uint32_t *n_dims)
{
	if (!rt || n_inputs <= 0 || !dims || !n_dims)
		return -EINVAL;
	if (!rt->is_dynamic) {
		if (n_inputs != rt->n_inputs)
			return -EINVAL;
		for (int k = 0; k < n_inputs; k++) {
			struct rknn_rt_tensor_info ti;

			if (rknn_rt_tensor_info(rt, 0, k, &ti) != 0)
				return -EINVAL;
			if (!dims_match(ti.dims, ti.n_dims, dims[k],
					n_dims[k]))
				return -EINVAL;
		}
		return 0;
	}
	for (uint32_t gi = 0; gi < rt->m.n_graphs; gi++) {
		const struct rknn_graph *g = &rt->m.graphs[gi];
		int ok = 1;

		if ((uint32_t)n_inputs != g->n_inputs)
			continue;
		for (int k = 0; k < n_inputs && ok; k++) {
			uint32_t nhwc[16], nchw[16], nn = 0, nc = 0, tid;

			tid = g->inputs[k];
			if (tid >= g->n_tensors) {
				ok = 0;
				break;
			}
			tensor_nhwc_dims(&g->tensors[tid], nhwc, &nn);
			tensor_shape4_dims(&g->tensors[tid], nchw, &nc);
			if (!dims_match(nhwc, nn, dims[k], n_dims[k]) &&
			    !dims_match(nchw, nc, dims[k], n_dims[k]))
				ok = 0;
		}
		if (ok) {
			if (rt->is_v6)
				return select_v6_graph(rt, gi);
			return refresh_graph_io(rt, gi);
		}
	}
	return -EINVAL;
}

int rknn_rt_set_weight_mem(struct rknn_rt *rt, void *virt_addr,
			   uint64_t dma_addr, uint64_t size,
			   const void *hwbuf)
{
	if (!rt || !virt_addr || !rt->run_capable || rt->fd < 0)
		return -EINVAL;
	if (size < rt->weight_size)
		return -EINVAL;
	if (rt->weights.handle && !rt->weights_ext)
		rknn_hw_buf_free(rt->fd, &rt->weights);
	rt->weights_ext = 1;
	rt->weights_ext_virt = virt_addr;
	rt->weights_ext_dma = dma_addr;
	rt->weights_ext_size = size;
	memset(&rt->weights_ext_buf, 0, sizeof(rt->weights_ext_buf));
	rt->weights_ext_sync = 0;
	if (hwbuf) {
		memcpy(&rt->weights_ext_buf, hwbuf,
		       sizeof(rt->weights_ext_buf));
		rt->weights_ext_sync = rt->weights_ext_buf.handle != 0;
	}
	if (rknn_model_build_weights(&rt->m, virt_addr, size) == 0)
		return -EINVAL;
	if (rt->weights_ext_sync) {
		int r = rknn_hw_buf_sync(rt->fd, &rt->weights_ext_buf,
					 RKNPU_MEM_SYNC_TO_DEVICE, 0,
					 rt->weight_size);

		if (r < 0)
			return r;
	}
	if (rt->is_v6) {
		v6_update_addrs(rt, (uint32_t)rt->cur_graph);
		if (v6_build_tables(rt, (uint32_t)rt->cur_graph) < 0)
			return -EINVAL;
		return 0;
	}
	update_tensor_addrs(rt);
	if (build_tasks(rt) < 0)
		return -EINVAL;
	if (rknn_hw_buf_sync(rt->fd, &rt->regcmd, RKNPU_MEM_SYNC_TO_DEVICE,
			     0, rt->regcmd.size) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->tasks, RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     rt->tasks.size) < 0)
		return -EIO;
	return 0;
}

int rknn_rt_set_internal_mem(struct rknn_rt *rt, void *virt_addr,
			     uint64_t dma_addr, uint64_t size,
			     const void *hwbuf)
{
	if (!rt || !virt_addr || !rt->run_capable || rt->fd < 0)
		return -EINVAL;
	if (size < rt->workspace_size)
		return -EINVAL;
	if (rt->workspace.handle && !rt->workspace_ext)
		rknn_hw_buf_free(rt->fd, &rt->workspace);
	rt->workspace_ext = 1;
	rt->workspace_ext_virt = virt_addr;
	rt->workspace_ext_dma = dma_addr;
	rt->workspace_ext_size = size;
	memset(&rt->workspace_ext_buf, 0, sizeof(rt->workspace_ext_buf));
	rt->workspace_ext_sync = 0;
	if (hwbuf) {
		memcpy(&rt->workspace_ext_buf, hwbuf,
		       sizeof(rt->workspace_ext_buf));
		rt->workspace_ext_sync = rt->workspace_ext_buf.handle != 0;
	}
	memset(virt_addr, 0, rt->workspace_size);
	if (rt->is_v6) {
		v6_update_addrs(rt, (uint32_t)rt->cur_graph);
		if (v6_build_tables(rt, (uint32_t)rt->cur_graph) < 0)
			return -EINVAL;
		return 0;
	}
	update_tensor_addrs(rt);
	if (build_tasks(rt) < 0)
		return -EINVAL;
	if (rknn_hw_buf_sync(rt->fd, &rt->regcmd, RKNPU_MEM_SYNC_TO_DEVICE,
			     0, rt->regcmd.size) < 0 ||
	    rknn_hw_buf_sync(rt->fd, &rt->tasks, RKNPU_MEM_SYNC_TO_DEVICE, 0,
			     rt->tasks.size) < 0)
		return -EIO;
	return 0;
}
