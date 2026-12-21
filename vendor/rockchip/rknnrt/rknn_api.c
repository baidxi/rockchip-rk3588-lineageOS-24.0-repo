/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_api.c - RKNN API compatible entry points on top of rknn_rt.
 */
#include "rknn_api.h"
#include "rknn_rt.h"
#include "rknn_hw.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define RKNN_API_MAX_IO 8

struct rknn_api_io {
	int set;
	rknn_tensor_mem *mem;
	rknn_tensor_attr attr;
};

struct rknn_api_ctx {
	struct rknn_rt *rt;
	rknn_core_mask core_mask;
	uint64_t frame_id;
	int64_t run_us;

	pthread_mutex_t lock;
	int lock_inited;

	/* copy of the model bytes, for rknn_dup_context() */
	uint8_t *model;
	size_t model_len;

	/* zero-copy I/O memories bound by rknn_set_io_mem() */
	struct rknn_api_io in_io[RKNN_API_MAX_IO];
	struct rknn_api_io out_io[RKNN_API_MAX_IO];
};

static struct rknn_api_ctx *to_ctx(rknn_context context)
{
	if (!context)
		return NULL;
	return (struct rknn_api_ctx *)(uintptr_t)context;
}

static void ctx_lock(struct rknn_api_ctx *ctx)
{
	if (ctx && ctx->lock_inited)
		pthread_mutex_lock(&ctx->lock);
}

static void ctx_unlock(struct rknn_api_ctx *ctx)
{
	if (ctx && ctx->lock_inited)
		pthread_mutex_unlock(&ctx->lock);
}

static int64_t now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static uint8_t *read_whole_file(const char *path, size_t *len)
{
	FILE *fp = fopen(path, "rb");
	uint8_t *buf;
	long n;

	if (!fp)
		return NULL;
	if (fseek(fp, 0, SEEK_END) != 0) {
		fclose(fp);
		return NULL;
	}
	n = ftell(fp);
	if (n <= 0) {
		fclose(fp);
		return NULL;
	}
	if (fseek(fp, 0, SEEK_SET) != 0) {
		fclose(fp);
		return NULL;
	}
	buf = malloc((size_t)n);
	if (!buf) {
		fclose(fp);
		return NULL;
	}
	if (fread(buf, 1, (size_t)n, fp) != (size_t)n) {
		free(buf);
		fclose(fp);
		return NULL;
	}
	fclose(fp);
	*len = (size_t)n;
	return buf;
}

static struct rknn_api_ctx *api_ctx_new(struct rknn_rt *rt, const uint8_t *model,
					size_t model_len)
{
	struct rknn_api_ctx *ctx;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->model = malloc(model_len ? model_len : 1);
	if (!ctx->model) {
		free(ctx);
		return NULL;
	}
	if (model_len)
		memcpy(ctx->model, model, model_len);
	ctx->model_len = model_len;
	if (pthread_mutex_init(&ctx->lock, NULL) == 0)
		ctx->lock_inited = 1;
	ctx->rt = rt;
	ctx->core_mask = RKNN_NPU_CORE_AUTO;
	return ctx;
}

int rknn_init(rknn_context *context, void *model, uint32_t size, uint32_t flag,
	      rknn_init_extend *extend)
{
	struct rknn_api_ctx *ctx;
	struct rknn_rt *rt;
	uint8_t *data = NULL;
	size_t len = 0;

	if (!context || !model)
		return RKNN_ERR_PARAM_INVALID;
	if (size == 0) {
		data = read_whole_file((const char *)model, &len);
		if (!data)
			return RKNN_ERR_MODEL_INVALID;
	} else {
		len = size;
		data = malloc(len);
		if (!data)
			return RKNN_ERR_MALLOC_FAIL;
		memcpy(data, model, len);
	}
	rt = rknn_rt_create_mem(data, len, NULL);
	if (!rt) {
		free(data);
		return RKNN_ERR_MODEL_INVALID;
	}
	ctx = api_ctx_new(rt, data, len);
	free(data);
	if (!ctx) {
		rknn_rt_destroy(rt);
		return RKNN_ERR_MALLOC_FAIL;
	}
	*context = (rknn_context)(uintptr_t)ctx;
	if (extend) {
		extend->ctx = *context;
		extend->real_model_offset = 0;
		extend->real_model_size = (uint32_t)len;
	}
	(void)flag;
	return RKNN_SUCC;
}

int rknn_dup_context(rknn_context *context_in, rknn_context *context_out)
{
	struct rknn_api_ctx *in;
	struct rknn_api_ctx *out;
	struct rknn_rt *rt;

	if (!context_in || !context_out)
		return RKNN_ERR_PARAM_INVALID;
	in = to_ctx(*context_in);
	if (!in || !in->model)
		return RKNN_ERR_CTX_INVALID;
	rt = rknn_rt_create_mem(in->model, in->model_len, NULL);
	if (!rt)
		return RKNN_ERR_FAIL;
	out = api_ctx_new(rt, in->model, in->model_len);
	if (!out) {
		rknn_rt_destroy(rt);
		return RKNN_ERR_MALLOC_FAIL;
	}
	out->core_mask = in->core_mask;
	*context_out = (rknn_context)(uintptr_t)out;
	return RKNN_SUCC;
}

int rknn_destroy(rknn_context context)
{
	struct rknn_api_ctx *ctx = to_ctx(context);

	if (!ctx)
		return RKNN_ERR_CTX_INVALID;
	rknn_rt_destroy(ctx->rt);
	free(ctx->model);
	if (ctx->lock_inited)
		pthread_mutex_destroy(&ctx->lock);
	free(ctx);
	return RKNN_SUCC;
}

static int fill_tensor_attr(struct rknn_api_ctx *ctx, int out, uint32_t idx,
			    rknn_tensor_attr *a)
{
	struct rknn_rt_tensor_info ti;

	if (rknn_rt_tensor_info(ctx->rt, out, (int)idx, &ti) != 0)
		return RKNN_ERR_FAIL;
	memset(a, 0, sizeof(*a));
	a->index = idx;
	a->n_dims = ti.n_dims;
	for (uint32_t i = 0; i < ti.n_dims && i < RKNN_MAX_DIMS; i++)
		a->dims[i] = ti.dims[i];
	snprintf(a->name, sizeof(a->name), "%s", ti.name);
	a->n_elems = ti.n_elems;
	a->size = ti.size;
	if (out)
		a->fmt = (rknn_rt_is_dynamic(ctx->rt) ||
			  rknn_rt_is_v6(ctx->rt)) ?
				 RKNN_TENSOR_NCHW :
				 RKNN_TENSOR_UNDEFINED;
	else
		a->fmt = RKNN_TENSOR_NHWC;
	a->type = (rknn_tensor_type)ti.dtype;
	a->qnt_type = ti.qnt ? RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC :
			       RKNN_TENSOR_QNT_NONE;
	a->zp = ti.zp;
	a->scale = ti.scale;
	a->size_with_stride = ti.size;
	return RKNN_SUCC;
}

int rknn_query(rknn_context context, rknn_query_cmd cmd, void *info,
	       uint32_t size)
{
	struct rknn_api_ctx *ctx = to_ctx(context);
	int ret = RKNN_SUCC;

	if (!ctx || !info)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(ctx);
	switch (cmd) {
	case RKNN_QUERY_IN_OUT_NUM: {
		rknn_input_output_num *n = info;

		if (size < sizeof(*n)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		n->n_input = (uint32_t)rknn_rt_num_inputs(ctx->rt);
		n->n_output = (uint32_t)rknn_rt_num_outputs(ctx->rt);
		break;
	}
	case RKNN_QUERY_INPUT_ATTR:
	case RKNN_QUERY_NATIVE_INPUT_ATTR:
	case RKNN_QUERY_NATIVE_NHWC_INPUT_ATTR:
	case RKNN_QUERY_CURRENT_INPUT_ATTR:
	case RKNN_QUERY_CURRENT_NATIVE_INPUT_ATTR:
	case RKNN_QUERY_OUTPUT_ATTR:
	case RKNN_QUERY_NATIVE_OUTPUT_ATTR:
	case RKNN_QUERY_NATIVE_NHWC_OUTPUT_ATTR:
	case RKNN_QUERY_CURRENT_OUTPUT_ATTR:
	case RKNN_QUERY_CURRENT_NATIVE_OUTPUT_ATTR: {
		rknn_tensor_attr *a = info;
		int out = cmd == RKNN_QUERY_OUTPUT_ATTR ||
			  cmd == RKNN_QUERY_NATIVE_OUTPUT_ATTR ||
			  cmd == RKNN_QUERY_NATIVE_NHWC_OUTPUT_ATTR ||
			  cmd == RKNN_QUERY_CURRENT_OUTPUT_ATTR ||
			  cmd == RKNN_QUERY_CURRENT_NATIVE_OUTPUT_ATTR;
		uint32_t count = (uint32_t)(out ?
				rknn_rt_num_outputs(ctx->rt) :
				rknn_rt_num_inputs(ctx->rt));
		uint32_t qidx;

		if (size < sizeof(*a)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		qidx = a->index;
		if (qidx >= count) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		ret = fill_tensor_attr(ctx, out, qidx, a);
		break;
	}
	case RKNN_QUERY_SDK_VERSION: {
		rknn_sdk_version *v = info;

		if (size < sizeof(*v)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		memset(v, 0, sizeof(*v));
		snprintf(v->api_version, sizeof(v->api_version),
			 "independent-rknnrt 0.2");
		snprintf(v->drv_version, sizeof(v->drv_version), "0.9.8");
		break;
	}
	case RKNN_QUERY_PERF_DETAIL: {
		rknn_perf_detail *p = info;

		if (size < sizeof(*p)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		p->perf_data = NULL;
		p->data_len = 0;
		break;
	}
	case RKNN_QUERY_PERF_RUN: {
		rknn_perf_run *p = info;

		if (size < sizeof(*p)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		p->run_duration = ctx->run_us;
		break;
	}
	case RKNN_QUERY_MEM_SIZE:
	case RKNN_QUERY_DEVICE_MEM_INFO: {
		rknn_mem_size *m = info;

		if (size < sizeof(*m)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		memset(m, 0, sizeof(*m));
		m->total_weight_size = (uint32_t)rknn_rt_weight_size(ctx->rt);
		m->total_internal_size =
			(uint32_t)rknn_rt_workspace_size(ctx->rt);
		break;
	}
	case RKNN_QUERY_CUSTOM_STRING: {
		if (size < sizeof(rknn_custom_string)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		memset(info, 0, sizeof(rknn_custom_string));
		break;
	}
	case RKNN_QUERY_INPUT_DYNAMIC_RANGE: {
		rknn_input_range *r = info;
		struct rknn_rt_range *rr;
		uint32_t idx;

		if (size < sizeof(*r)) {
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		if (!rknn_rt_is_dynamic(ctx->rt)) {
			ret = RKNN_ERR_MODEL_INVALID;
			break;
		}
		idx = r->index;
		rr = calloc(1, sizeof(*rr));
		if (!rr) {
			ret = RKNN_ERR_MALLOC_FAIL;
			break;
		}
		if (rknn_rt_dynamic_range(ctx->rt, (int)idx, rr) != 0) {
			free(rr);
			ret = RKNN_ERR_PARAM_INVALID;
			break;
		}
		memset(r, 0, sizeof(*r));
		r->index = idx;
		r->shape_number = rr->shape_number;
		r->fmt = RKNN_TENSOR_NHWC;
		memcpy(r->name, rr->name, sizeof(r->name));
		r->n_dims = rr->n_dims;
		for (uint32_t s = 0; s < rr->shape_number &&
				     s < RKNN_MAX_DYNAMIC_SHAPE_NUM; s++)
			for (uint32_t d = 0; d < RKNN_MAX_DIMS; d++)
				r->dyn_range[s][d] = rr->dims[s][d];
		free(rr);
		break;
	}
	default:
		ret = RKNN_ERR_PARAM_INVALID;
		break;
	}
	ctx_unlock(ctx);
	return ret;
}

static int convert_input(const struct rknn_rt_tensor_info *ti,
			 const rknn_input *in, int8_t *dst, int v6_raw)
{
	uint32_t c = ti->n_dims >= 4 ? ti->dims[3] : 1;
	uint32_t h = ti->n_dims >= 4 ? ti->dims[1] : ti->dims[0];
	uint32_t w = ti->n_dims >= 4 ? ti->dims[2] : 1;
	uint32_t n = ti->n_elems;
	const uint8_t *src8 = in->buf;
	const int8_t *srci8 = in->buf;
	const float *srcf = in->buf;
	int nchw = in->fmt == RKNN_TENSOR_NCHW;
	int nhwc = in->fmt == RKNN_TENSOR_NHWC;
	uint32_t elem = 1;

	if (!w)
		w = 1;
	if (in->pass_through) {
		if (in->size < n)
			return RKNN_ERR_INPUT_INVALID;
		memcpy(dst, in->buf, n);
		return RKNN_SUCC;
	}
	if (v6_raw) {
		/* raw uint8/uint8-quantized bytes; the CNA CVT block of the
		 * op consuming the graph input converts them on the NPU.  The
		 * native NHWC input has its image rows padded to a 16-byte
		 * multiple (e.g. 300x300x3 is 300 rows of 912 bytes = 273600,
		 * the model's input tensor size), and the runtime patches the
		 * CNA DMA strides of the consuming op to that row width. */
		uint32_t row = w * c;
		uint32_t stride = (row + 15) & ~15u;

		if (in->type != RKNN_TENSOR_UINT8 &&
		    in->type != RKNN_TENSOR_INT8)
			return RKNN_ERR_INPUT_INVALID;
		if (!nchw && !nhwc)
			return RKNN_ERR_INPUT_INVALID;
		if (in->size < n)
			return RKNN_ERR_INPUT_INVALID;
		if (stride == row) {
			if (nhwc) {
				memcpy(dst, in->buf, n);
				return RKNN_SUCC;
			}
			for (uint32_t y = 0; y < h; y++)
				for (uint32_t x = 0; x < w; x++)
					for (uint32_t k = 0; k < c; k++)
						dst[(y * w + x) * c + k] =
							src8[(k * h + y) * w +
							     x];
			return RKNN_SUCC;
		}
		memset(dst, 0, (size_t)h * stride);
		for (uint32_t y = 0; y < h; y++) {
			unsigned char *drow = (unsigned char *)dst +
					      (size_t)y * stride;

			if (nhwc) {
				memcpy(drow, src8 + (size_t)y * row, row);
			} else {
				for (uint32_t x = 0; x < w; x++)
					for (uint32_t k = 0; k < c; k++)
						drow[x * c + k] =
							src8[(k * h + y) * w +
							     x];
			}
		}
		return RKNN_SUCC;
	}
	if (!nchw && !nhwc)
		return RKNN_ERR_INPUT_INVALID;
	if (in->type == RKNN_TENSOR_FLOAT32)
		elem = sizeof(float);
	if (in->size < n * elem)
		return RKNN_ERR_INPUT_INVALID;
	if (in->type != RKNN_TENSOR_UINT8 && in->type != RKNN_TENSOR_INT8 &&
	    in->type != RKNN_TENSOR_FLOAT32)
		return RKNN_ERR_INPUT_INVALID;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			for (uint32_t k = 0; k < c; k++) {
				uint32_t di = (y * w + x) * c + k;
				uint32_t si = nchw ? (k * h + y) * w + x : di;
				int32_t q;

				if (in->type == RKNN_TENSOR_UINT8) {
					q = (int32_t)src8[si] - 128;
				} else if (in->type == RKNN_TENSOR_INT8) {
					q = srci8[si];
				} else {
					q = (int32_t)lrintf(
						srcf[si] / ti->scale + ti->zp);
					if (q < -128)
						q = -128;
					if (q > 127)
						q = 127;
				}
				dst[di] = (int8_t)q;
			}
		}
	}
	return RKNN_SUCC;
}

int rknn_inputs_set(rknn_context context, uint32_t n_inputs,
		    rknn_input inputs[])
{
	struct rknn_api_ctx *ctx = to_ctx(context);
	int want;
	int ret = RKNN_SUCC;

	if (!ctx || !inputs || n_inputs < 1)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(ctx);
	if (!rknn_rt_is_run_capable(ctx->rt)) {
		/* metadata-only (dynamic shapes not executable yet) */
		ctx_unlock(ctx);
		return RKNN_SUCC;
	}
	want = rknn_rt_num_inputs(ctx->rt);
	for (int k = 0; k < want; k++) {
		struct rknn_rt_tensor_info ti;
		int8_t *dst;
		const rknn_input *in = NULL;

		for (uint32_t i = 0; i < n_inputs; i++) {
			if ((int)inputs[i].index == k) {
				in = &inputs[i];
				break;
			}
		}
		if (!in || !in->buf) {
			ret = RKNN_ERR_INPUT_INVALID;
			break;
		}
		if (rknn_rt_tensor_info(ctx->rt, 0, k, &ti) != 0) {
			ret = RKNN_ERR_FAIL;
			break;
		}
		dst = rknn_rt_input_raw(ctx->rt, k);
		if (!dst) {
			ret = RKNN_ERR_FAIL;
			break;
		}
		ret = convert_input(&ti, in, dst,
				    rknn_rt_is_run_capable(ctx->rt) &&
					    rknn_rt_raw_input(ctx->rt));
		if (ret != RKNN_SUCC)
			break;
	}
	ctx_unlock(ctx);
	return ret;
}

int rknn_set_core_mask(rknn_context context, rknn_core_mask core_mask)
{
	struct rknn_api_ctx *ctx = to_ctx(context);
	int ret;

	if (!ctx)
		return RKNN_ERR_CTX_INVALID;
	switch (core_mask) {
	case RKNN_NPU_CORE_AUTO:
	case RKNN_NPU_CORE_0:
	case RKNN_NPU_CORE_1:
	case RKNN_NPU_CORE_2:
	case RKNN_NPU_CORE_0_1:
	case RKNN_NPU_CORE_0_1_2:
		break;
	default:
		return RKNN_ERR_PARAM_INVALID;
	}
	ctx_lock(ctx);
	ctx->core_mask = core_mask;
	ret = rknn_rt_set_core_mask(ctx->rt, (uint32_t)core_mask);
	ctx_unlock(ctx);
	return ret < 0 ? RKNN_ERR_PARAM_INVALID : RKNN_SUCC;
}

int rknn_set_batch_core_num(rknn_context context, int core_num)
{
	(void)core_num;
	return to_ctx(context) ? RKNN_SUCC : RKNN_ERR_CTX_INVALID;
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
			return (uint16_t)(sign | 0x7e00u);
		return (uint16_t)(sign | 0x7c00u);
	}
	he = exp - 127 + 15;
	if (he >= 31)
		return (uint16_t)(sign | 0x7c00u);
	if (he <= 0) {
		uint32_t shift;

		if (he < -10)
			return (uint16_t)sign;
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
			return (uint16_t)(sign | 0x7c00u);
	}
	return (uint16_t)(sign | ((uint32_t)he << 10) | (mant >> 13));
}

static int apply_io_inputs(struct rknn_api_ctx *ctx)
{
	int n = rknn_rt_num_inputs(ctx->rt);

	for (int k = 0; k < n; k++) {
		struct rknn_api_io *io = &ctx->in_io[k];
		struct rknn_rt_tensor_info ti;
		rknn_input in;
		int8_t *dst;
		int ret;

		if (!io->set)
			continue;
		if (!io->mem || !io->mem->virt_addr)
			return RKNN_ERR_INPUT_INVALID;
		if (rknn_rt_tensor_info(ctx->rt, 0, k, &ti) != 0)
			return RKNN_ERR_FAIL;
		dst = rknn_rt_input_raw(ctx->rt, k);
		if (!dst)
			return RKNN_ERR_FAIL;
		memset(&in, 0, sizeof(in));
		in.index = (uint32_t)k;
		in.buf = io->mem->virt_addr;
		in.size = io->mem->size;
		in.type = io->attr.type;
		in.fmt = io->attr.fmt;
		in.pass_through = io->attr.pass_through;
		ret = convert_input(&ti, &in, dst,
				    rknn_rt_is_run_capable(ctx->rt) &&
					    rknn_rt_raw_input(ctx->rt));
		if (ret != RKNN_SUCC)
			return ret;
	}
	return RKNN_SUCC;
}

static int apply_io_outputs(struct rknn_api_ctx *ctx)
{
	int n = rknn_rt_num_outputs(ctx->rt);

	for (int k = 0; k < n; k++) {
		struct rknn_api_io *io = &ctx->out_io[k];
		const float *f;
		const int8_t *q;
		uint32_t cnt = 0;

		if (!io->set)
			continue;
		if (!io->mem || !io->mem->virt_addr)
			return RKNN_ERR_OUTPUT_INVALID;
		f = rknn_rt_output_f32(ctx->rt, k, &cnt);
		q = rknn_rt_output_i8(ctx->rt, k, &cnt);
		if (!f || !q)
			return RKNN_ERR_FAIL;
		switch (io->attr.type) {
		case RKNN_TENSOR_FLOAT32:
			if (io->mem->size < cnt * sizeof(float))
				return RKNN_ERR_OUTPUT_INVALID;
			memcpy(io->mem->virt_addr, f,
			       (size_t)cnt * sizeof(float));
			break;
		case RKNN_TENSOR_INT8:
			if (io->mem->size < cnt)
				return RKNN_ERR_OUTPUT_INVALID;
			memcpy(io->mem->virt_addr, q, cnt);
			break;
		case RKNN_TENSOR_UINT8: {
			uint8_t *d = io->mem->virt_addr;

			if (io->mem->size < cnt)
				return RKNN_ERR_OUTPUT_INVALID;
			for (uint32_t i = 0; i < cnt; i++)
				d[i] = (uint8_t)((int)q[i] + 128);
			break;
		}
		case RKNN_TENSOR_FLOAT16: {
			uint16_t *d = io->mem->virt_addr;

			if (io->mem->size < cnt * 2)
				return RKNN_ERR_OUTPUT_INVALID;
			for (uint32_t i = 0; i < cnt; i++)
				d[i] = f32_to_f16(f[i]);
			break;
		}
		default:
			return RKNN_ERR_OUTPUT_INVALID;
		}
	}
	return RKNN_SUCC;
}

int rknn_run(rknn_context context, rknn_run_extend *extend)
{
	struct rknn_api_ctx *ctx = to_ctx(context);
	int64_t t0;
	int ret;

	if (!ctx)
		return RKNN_ERR_CTX_INVALID;
	ctx_lock(ctx);
	if (!rknn_rt_is_run_capable(ctx->rt)) {
		ctx_unlock(ctx);
		return RKNN_ERR_FAIL;
	}
	ret = apply_io_inputs(ctx);
	if (ret != RKNN_SUCC) {
		ctx_unlock(ctx);
		return ret;
	}
	ret = rknn_rt_set_core_mask(ctx->rt, (uint32_t)ctx->core_mask);
	if (ret < 0) {
		ctx_unlock(ctx);
		return RKNN_ERR_PARAM_INVALID;
	}
	t0 = now_us();
	ret = rknn_rt_run(ctx->rt);
	ctx->run_us = now_us() - t0;
	if (ret < 0) {
		ctx_unlock(ctx);
		return RKNN_ERR_FAIL;
	}
	ret = apply_io_outputs(ctx);
	if (ret != RKNN_SUCC) {
		ctx_unlock(ctx);
		return ret;
	}
	ctx->frame_id++;
	if (extend) {
		extend->frame_id = ctx->frame_id;
		extend->fence_fd = -1;
	}
	ctx_unlock(ctx);
	return RKNN_SUCC;
}

int rknn_wait(rknn_context context, rknn_run_extend *extend)
{
	struct rknn_api_ctx *ctx = to_ctx(context);

	if (!ctx)
		return RKNN_ERR_CTX_INVALID;
	if (extend)
		extend->frame_id = ctx->frame_id;
	return RKNN_SUCC;
}

int rknn_outputs_get(rknn_context context, uint32_t n_outputs,
		     rknn_output outputs[], rknn_output_extend *extend)
{
	struct rknn_api_ctx *ctx = to_ctx(context);
	int want;
	int ret = RKNN_SUCC;

	if (!ctx || !outputs || n_outputs < 1)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(ctx);
	want = rknn_rt_num_outputs(ctx->rt);
	for (uint32_t i = 0; i < n_outputs; i++) {
		uint32_t idx = outputs[i].index;
		uint32_t n = 0;
		uint32_t bytes;
		const void *src;

		if (idx >= (uint32_t)want) {
			ret = RKNN_ERR_OUTPUT_INVALID;
			break;
		}
		if (outputs[i].want_float) {
			src = rknn_rt_output_f32(ctx->rt, (int)idx, &n);
			bytes = n * sizeof(float);
		} else {
			uint32_t rb;

			src = rknn_rt_output_i8(ctx->rt, (int)idx, &n);
			rb = rknn_rt_output_raw_bytes(ctx->rt, (int)idx);
			bytes = rb ? rb : n;
		}
		if (!src || !n) {
			ret = RKNN_ERR_FAIL;
			break;
		}
		if (outputs[i].is_prealloc) {
			if (!outputs[i].buf || outputs[i].size < bytes) {
				ret = RKNN_ERR_OUTPUT_INVALID;
				break;
			}
			memcpy(outputs[i].buf, src, bytes);
		} else {
			outputs[i].buf = malloc(bytes);
			if (!outputs[i].buf) {
				ret = RKNN_ERR_MALLOC_FAIL;
				break;
			}
			memcpy(outputs[i].buf, src, bytes);
		}
		outputs[i].size = bytes;
	}
	if (ret == RKNN_SUCC && extend)
		extend->frame_id = ctx->frame_id;
	ctx_unlock(ctx);
	return ret;
}

int rknn_outputs_release(rknn_context context, uint32_t n_outputs,
			 rknn_output outputs[])
{
	if (!to_ctx(context) || !outputs)
		return RKNN_ERR_PARAM_INVALID;
	for (uint32_t i = 0; i < n_outputs; i++) {
		if (!outputs[i].is_prealloc && outputs[i].buf) {
			free(outputs[i].buf);
			outputs[i].buf = NULL;
		}
	}
	return RKNN_SUCC;
}

rknn_tensor_mem *rknn_create_mem(rknn_context ctx, uint32_t size)
{
	struct rknn_api_ctx *c = to_ctx(ctx);
	struct rknn_hw_buf *hb;
	rknn_tensor_mem *mem;
	int fd;

	if (!c || size == 0)
		return NULL;
	fd = rknn_rt_fd(c->rt);
	if (fd < 0)
		return NULL;
	hb = calloc(1, sizeof(*hb));
	if (!hb)
		return NULL;
	if (rknn_hw_buf_alloc(fd, hb,
			      RKNPU_MEM_NON_CONTIGUOUS | RKNPU_MEM_CACHEABLE,
			      size) < 0) {
		free(hb);
		return NULL;
	}
	mem = calloc(1, sizeof(*mem));
	if (!mem) {
		rknn_hw_buf_free(fd, hb);
		free(hb);
		return NULL;
	}
	mem->virt_addr = hb->map;
	mem->phys_addr = hb->dma_addr;
	mem->fd = -1;
	mem->offset = 0;
	mem->size = hb->size ? hb->size : size;
	mem->flags = RKNN_TENSOR_MEMORY_FLAGS_ALLOC_INSIDE;
	mem->priv_data = hb;
	return mem;
}

rknn_tensor_mem *rknn_create_mem_from_phys(rknn_context ctx, uint64_t phys_addr,
					   void *virt_addr, uint32_t size)
{
	rknn_tensor_mem *mem;

	if (!to_ctx(ctx) || !virt_addr || size == 0)
		return NULL;
	mem = calloc(1, sizeof(*mem));
	if (!mem)
		return NULL;
	mem->virt_addr = virt_addr;
	mem->phys_addr = phys_addr;
	mem->fd = -1;
	mem->offset = 0;
	mem->size = size;
	mem->flags = RKNN_TENSOR_MEMORY_FLAGS_FROM_PHYS;
	return mem;
}

rknn_tensor_mem *rknn_create_mem_from_fd(rknn_context ctx, int32_t fd,
					 void *virt_addr, uint32_t size,
					 int32_t offset)
{
	rknn_tensor_mem *mem;

	if (!to_ctx(ctx) || !virt_addr || size == 0)
		return NULL;
	mem = calloc(1, sizeof(*mem));
	if (!mem)
		return NULL;
	mem->virt_addr = virt_addr;
	mem->phys_addr = 0;
	mem->fd = fd;
	mem->offset = offset;
	mem->size = size;
	mem->flags = RKNN_TENSOR_MEMORY_FLAGS_FROM_FD;
	return mem;
}

rknn_tensor_mem *rknn_create_mem_from_mb_blk(rknn_context ctx, void *mb_blk,
					     int32_t offset)
{
	(void)ctx;
	(void)mb_blk;
	(void)offset;
	/* no MediaBuffer / gralloc block mapping on this platform */
	return NULL;
}

int rknn_destroy_mem(rknn_context ctx, rknn_tensor_mem *mem)
{
	struct rknn_api_ctx *c = to_ctx(ctx);

	if (!c || !mem)
		return RKNN_ERR_PARAM_INVALID;
	if (mem->flags == RKNN_TENSOR_MEMORY_FLAGS_ALLOC_INSIDE &&
	    mem->priv_data) {
		int fd = rknn_rt_fd(c->rt);

		rknn_hw_buf_free(fd, mem->priv_data);
		free(mem->priv_data);
	}
	mem->virt_addr = NULL;
	mem->priv_data = NULL;
	free(mem);
	return RKNN_SUCC;
}

int rknn_set_weight_mem(rknn_context ctx, rknn_tensor_mem *mem)
{
	struct rknn_api_ctx *c = to_ctx(ctx);
	int ret;

	if (!c || !mem || !mem->virt_addr)
		return RKNN_ERR_PARAM_INVALID;
	if (!mem->phys_addr)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(c);
	ret = rknn_rt_set_weight_mem(c->rt, mem->virt_addr, mem->phys_addr,
				     mem->size, mem->priv_data);
	ctx_unlock(c);
	return ret == 0 ? RKNN_SUCC : RKNN_ERR_FAIL;
}

int rknn_set_internal_mem(rknn_context ctx, rknn_tensor_mem *mem)
{
	struct rknn_api_ctx *c = to_ctx(ctx);
	int ret;

	if (!c || !mem || !mem->virt_addr)
		return RKNN_ERR_PARAM_INVALID;
	if (!mem->phys_addr)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(c);
	ret = rknn_rt_set_internal_mem(c->rt, mem->virt_addr, mem->phys_addr,
				       mem->size, mem->priv_data);
	ctx_unlock(c);
	return ret == 0 ? RKNN_SUCC : RKNN_ERR_FAIL;
}

int rknn_set_io_mem(rknn_context ctx, rknn_tensor_mem *mem,
		    rknn_tensor_attr *attr)
{
	struct rknn_api_ctx *c = to_ctx(ctx);
	struct rknn_rt_tensor_info ti;
	struct rknn_api_io *io;
	int n_in, n_out, idx = -1, is_out = 0;

	if (!c || !mem || !attr || !mem->virt_addr)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(c);
	n_in = rknn_rt_num_inputs(c->rt);
	n_out = rknn_rt_num_outputs(c->rt);
	if (attr->name[0]) {
		for (int i = 0; i < n_in && idx < 0; i++) {
			if (rknn_rt_tensor_info(c->rt, 0, i, &ti) == 0 &&
			    ti.name[0] &&
			    strcmp(ti.name, (const char *)attr->name) == 0) {
				idx = i;
				is_out = 0;
			}
		}
		for (int i = 0; i < n_out && idx < 0; i++) {
			if (rknn_rt_tensor_info(c->rt, 1, i, &ti) == 0 &&
			    ti.name[0] &&
			    strcmp(ti.name, (const char *)attr->name) == 0) {
				idx = i;
				is_out = 1;
			}
		}
	} else {
		if ((int)attr->index < n_in) {
			idx = (int)attr->index;
			is_out = 0;
		} else if ((int)attr->index < n_out) {
			idx = (int)attr->index;
			is_out = 1;
		}
	}
	if (idx < 0) {
		ctx_unlock(c);
		return RKNN_ERR_PARAM_INVALID;
	}
	io = is_out ? &c->out_io[idx] : &c->in_io[idx];
	if (rknn_rt_tensor_info(c->rt, is_out, idx, &ti) != 0) {
		ctx_unlock(c);
		return RKNN_ERR_FAIL;
	}
	io->set = 1;
	io->mem = mem;
	io->attr = *attr;
	if (io->attr.n_dims == 0) {
		io->attr.n_dims = ti.n_dims;
		for (uint32_t i = 0; i < ti.n_dims && i < RKNN_MAX_DIMS; i++)
			io->attr.dims[i] = ti.dims[i];
		io->attr.n_elems = ti.n_elems;
		io->attr.scale = ti.scale;
		io->attr.zp = ti.zp;
		io->attr.qnt_type = ti.qnt ?
					    RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC :
					    RKNN_TENSOR_QNT_NONE;
	}
	if (!io->attr.name[0])
		snprintf(io->attr.name, sizeof(io->attr.name), "%s", ti.name);
	if (io->attr.size == 0)
		io->attr.size = ti.size;
	/* a zeroed attribute (no explicit type/format) gets the model's */
	if (io->attr.type == RKNN_TENSOR_FLOAT32 &&
	    mem->size <= ti.n_elems) {
		io->attr.type = (rknn_tensor_type)ti.dtype;
		if (!is_out)
			io->attr.fmt = RKNN_TENSOR_NHWC;
		else
			io->attr.fmt = (rknn_rt_is_dynamic(c->rt) ||
					rknn_rt_is_v6(c->rt)) ?
					       RKNN_TENSOR_NCHW :
					       RKNN_TENSOR_UNDEFINED;
	}
	ctx_unlock(c);
	return RKNN_SUCC;
}

int rknn_set_input_shapes(rknn_context ctx, uint32_t n_inputs,
			  rknn_tensor_attr attr[])
{
	struct rknn_api_ctx *c = to_ctx(ctx);
	uint32_t dims[16][16];
	uint32_t n_dims[16];
	int ret;

	if (!c || !attr || n_inputs == 0 || n_inputs > 16)
		return RKNN_ERR_PARAM_INVALID;
	ctx_lock(c);
	memset(dims, 0, sizeof(dims));
	memset(n_dims, 0, sizeof(n_dims));
	for (uint32_t i = 0; i < n_inputs; i++) {
		uint32_t idx = attr[i].index;

		if (idx >= n_inputs)
			idx = i;
		if (attr[i].n_dims == 0 || attr[i].n_dims > 16) {
			ctx_unlock(c);
			return RKNN_ERR_PARAM_INVALID;
		}
		n_dims[idx] = attr[i].n_dims;
		for (uint32_t d = 0; d < attr[i].n_dims; d++)
			dims[idx][d] = attr[i].dims[d];
	}
	ret = rknn_rt_set_input_shapes(c->rt, (int)n_inputs, dims, n_dims);
	ctx_unlock(c);
	return ret == 0 ? RKNN_SUCC : RKNN_ERR_PARAM_INVALID;
}

int rknn_set_input_shape(rknn_context ctx, rknn_tensor_attr *attr)
{
	if (!to_ctx(ctx) || !attr)
		return RKNN_ERR_PARAM_INVALID;
	return rknn_set_input_shapes(ctx, 1, attr);
}
