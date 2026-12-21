/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_model.h - minimal .rknn (RKNN v2 / NNBG FlatBuffers) reader for the
 * independent rknn runtime.  Schema recovered from librknnrt 1.5.2 (see
 * plans/rknn-reverse.md sections 1, 7, 13, 14).
 */
#ifndef RKNN_MODEL_H
#define RKNN_MODEL_H

#include <stdint.h>
#include <stddef.h>

struct rknn_tensor {
	const char *name;
	const char *qnt_name;
	const char *dtype;
	uint32_t shape5[8]; /* graph tensor f3 */
	uint32_t n_shape5;
	uint32_t shape4[8]; /* graph tensor f4 (NCHW) */
	uint32_t n_shape4;
	float q_min;   /* f8[0] as float bits */
	float q_max;   /* f9[0] */
	float q_scale; /* f10[0] */
	int32_t q_zp;  /* f11[0] */
	uint32_t size;     /* f12 bytes */
	uint32_t offset;   /* f13 workspace offset */
	uint32_t has_offset;
	uint32_t blob_idx; /* f18 blob index, 0 = none */
	uint32_t has_blob_idx;
};

struct rknn_conv_attr {
	int present;
	const char *auto_pad;
	uint32_t dilations[4];
	uint32_t n_dilations;
	uint32_t group[4];
	uint32_t n_group;
	uint32_t kernel[4];
	uint32_t n_kernel;
	uint32_t pads[8];
	uint32_t n_pads;
	uint32_t strides[4];
	uint32_t n_strides;
};

/* One entry of op f6: the op's pre-tiled register template (one per task
 * strip; the runtime patches it per task, see plans/rknn-reverse.md). */
struct rknn_op_task {
	uint32_t tensor;     /* tensor index (f6[k].f0) */
	uint32_t blob;       /* that tensor's blob index (tensor f18) */
};

#define RKNN_MAX_OP_TASKS 64

struct rknn_op {
	const char *type;
	const char *name;
	uint32_t inputs[16];
	uint32_t n_inputs;
	uint32_t outputs[16];
	uint32_t n_outputs;
	uint32_t n_tasks;    /* f6 count */
	struct rknn_op_task tasks[RKNN_MAX_OP_TASKS];
	struct rknn_conv_attr attr;
	/* v6 op f10: six schedule task counts (index 0 is the single-core
	 * schedule used by the official runtime) */
	uint32_t task_counts[6];
};

struct rknn_blob {
	const uint8_t *data;
	uint32_t len;
};

#define RKNN_MODEL_MAX_IO 8

struct rknn_graph {
	struct rknn_tensor *tensors;
	uint32_t n_tensors;
	struct rknn_op *ops;
	uint32_t n_ops;
	uint32_t inputs[16];
	uint32_t n_inputs;
	uint32_t outputs[16];
	uint32_t n_outputs;
	/* v6: precomputed regcmd and task template blobs (tensors named
	 * "regcmd" and "task") */
	uint32_t regcmd_blob;
	uint32_t task_blob;
	int has_regcmd_blob;
	int has_task_blob;
	/* graph f4: per-input preprocessing (mean/std in the u8 domain, 4
	 * entries per input, the 4th padding one copied from the first) */
	uint32_t n_in_cfg;
	float in_mean[RKNN_MODEL_MAX_IO][4];
	float in_std[RKNN_MODEL_MAX_IO][4];
};

struct rknn_model {
	uint8_t *file;
	size_t file_size;
	uint64_t version;
	const uint8_t *export_data;
	uint64_t export_size;
	const char *config_json;
	uint64_t config_size;

	/* graph 0 aliases (tensors/ops point into graphs[0]) */
	struct rknn_tensor *tensors;
	uint32_t n_tensors;
	struct rknn_op *ops;
	uint32_t n_ops;

	struct rknn_graph *graphs;
	uint32_t n_graphs;
	int dynamic_shape; /* 1 for multi-graph / dynamic models */

	struct rknn_blob *blobs;
	uint32_t n_blobs;
};

/* parse a .rknn file; returns 0 on success, negative on error */
int rknn_model_load(const char *path, struct rknn_model *m);
int rknn_model_load_mem(const uint8_t *data, size_t len, struct rknn_model *m);
void rknn_model_free(struct rknn_model *m);

/* Build the runtime weight buffer (blobs placed in order at 64-byte
 * alignment, see plans/rknn-reverse.md section 14).  buf must be at least
 * rknn_model_weight_size() bytes; returns the used size. */
uint32_t rknn_model_first_blob(const struct rknn_model *m);
size_t rknn_model_weight_size(const struct rknn_model *m);
size_t rknn_model_build_weights(const struct rknn_model *m, uint8_t *buf,
				size_t cap);

#endif
