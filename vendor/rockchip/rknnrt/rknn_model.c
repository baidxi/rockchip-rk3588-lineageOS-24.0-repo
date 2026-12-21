/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_model.c - minimal .rknn (RKNN v2/NNBG FlatBuffers) reader.
 *
 * Layout (see plans/rknn-reverse.md):
 *   header:  magic "RKNN"(0x4E4E4B52) u64, version u64, exportSize u64,
 *            then (version>1) 5 zero qwords -> 64-byte header
 *   export:  FlatBuffers root: f2 = vector<Graph>, f4 = vector<BlobTable>
 *   config:  u64 size + JSON text
 * Graph (v2): f0 = vector<Tensor>, f1 = vector<Operator>
 * Tensor: f3 shape5 (u32 vec), f4 shape4, f5 name, f6 qnt method, f7 dtype,
 *         f8 min(f32 vec), f9 max, f10 scale, f11 zero_point(int vec),
 *         f12 size bytes, f13 workspace offset, f18 blob index
 * Operator: f1 type, f2 name, f4 inputs(u32 vec), f5 outputs(u32 vec),
 *           f8 == Conv attrs table (auto_pad, dilations, group, kernel_shape,
 *           pads, strides) for Conv; other ops have other shapes in f7/f8.
 * BlobTable: f0 = vector<u8>
 */
#include "rknn_model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}
static int32_t rdi32(const uint8_t *p)
{
	return (int32_t)rd32(p);
}
static uint64_t rd64(const uint8_t *p)
{
	return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

struct fb {
	const uint8_t *d;
	size_t n;
};

/* thread-local: parsing a model must not race with another thread parsing a
 * different model in the same process */
static __thread struct fb g_fb; /* exportData bounds */

static int in_bounds(uint64_t off, uint64_t len)
{
	return off <= g_fb.n && len <= g_fb.n - off;
}

#define FB_U16(o) (in_bounds((o), 2) ? rd16(g_fb.d + (o)) : 0)
#define FB_U32(o) (in_bounds((o), 4) ? rd32(g_fb.d + (o)) : 0)
#define FB_I32(o) (in_bounds((o), 4) ? rdi32(g_fb.d + (o)) : 0)

struct table {
	uint64_t off;
	uint64_t vt;
	uint32_t vtsize;
	uint32_t objsize;
	uint32_t nfields;
	int ok;
};

static int table_at(uint64_t off, struct table *t)
{
	uint64_t vt;
	uint32_t vtsize, objsize;

	memset(t, 0, sizeof(*t));
	if (!in_bounds(off, 8))
		return 0;
	vt = off - (int64_t)FB_I32(off);
	if (vt > g_fb.n)
		return 0;
	vtsize = FB_U16(vt);
	objsize = FB_U16(vt + 2);
	if (vtsize < 4 || vtsize > 1024 || (vtsize & 1) || objsize < 4 ||
	    objsize > 1024)
		return 0;
	if (!in_bounds(vt, vtsize))
		return 0;
	t->off = off;
	t->vt = vt;
	t->vtsize = vtsize;
	t->objsize = objsize;
	t->nfields = (vtsize - 4) / 2;
	for (uint32_t i = 0; i < t->nfields; i++) {
		if (FB_U16(vt + 4 + 2 * i) >= objsize)
			return 0;
	}
	t->ok = 1;
	return 1;
}

static uint32_t t_fo(const struct table *t, int i)
{
	if (i < 0 || (uint32_t)i >= t->nfields)
		return 0;
	return FB_U16(t->vt + 4 + 2 * (uint32_t)i);
}

/* uoffset field -> absolute offset in exportData */
static uint64_t t_ref(const struct table *t, int i)
{
	uint32_t fo = t_fo(t, i);
	uint64_t pos, u;

	if (fo < 4 || t->off + fo + 4 > g_fb.n)
		return 0;
	u = FB_U32(t->off + fo);
	if (!u)
		return 0;
	pos = t->off + fo + u;
	return pos < g_fb.n ? pos : 0;
}

static const char *t_str(const struct table *t, int i, uint32_t *lenp)
{
	uint64_t r = t_ref(t, i);
	uint32_t len;

	if (!r)
		return NULL;
	len = FB_U32(r);
	if (!in_bounds(r + 4, len) || len == 0)
		return NULL;
	for (uint32_t k = 0; k < len; k++) {
		uint8_t c = g_fb.d[r + 4 + k];
		if (c < 32 || c >= 127)
			return NULL;
	}
	if (lenp)
		*lenp = len;
	return (const char *)(g_fb.d + r + 4);
}

struct vec {
	uint64_t data; /* first element */
	uint32_t n;
};

static int t_vec(const struct table *t, int i, struct vec *v)
{
	uint64_t r = t_ref(t, i);

	if (!r || r + 4 > g_fb.n)
		return 0;
	v->n = FB_U32(r);
	v->data = r + 4;
	/* a vector cannot be longer than the whole export buffer; do not
	 * use a fixed cap (the largest weight blob is 1 MiB). */
	if (v->n > g_fb.n || v->data > g_fb.n)
		return 0;
	return 1;
}

static uint64_t t_scalar(const struct table *t, int i, uint32_t size)
{
	uint32_t fo = t_fo(t, i);

	if (fo < 4 || t->off + fo + size > g_fb.n)
		return 0;
	return FB_U32(t->off + fo);
}

static void vec_f32_first(const struct table *t, int i, float *out)
{
	struct vec v;

	if (t_vec(t, i, &v) && v.n >= 1 && in_bounds(v.data, 4)) {
		uint32_t bits = FB_U32(v.data);
		memcpy(out, &bits, 4);
	}
}

static int32_t vec_i32_first(const struct table *t, int i)
{
	struct vec v;

	if (t_vec(t, i, &v) && v.n >= 1 && in_bounds(v.data, 4))
		return FB_I32(v.data);
	return 0;
}

static void parse_tensor(const struct table *t, struct rknn_tensor *ts)
{
	struct vec v;
	const char *s;

	ts->name = t_str(t, 5, NULL);
	ts->qnt_name = t_str(t, 6, NULL);
	ts->dtype = t_str(t, 7, NULL);
	if (t_vec(t, 3, &v)) {
		ts->n_shape5 = v.n < 8 ? v.n : 8;
		for (uint32_t k = 0; k < ts->n_shape5; k++)
			ts->shape5[k] = in_bounds(v.data + 4 * k, 4) ?
						FB_U32(v.data + 4 * k) : 0;
	}
	if (t_vec(t, 4, &v)) {
		ts->n_shape4 = v.n < 8 ? v.n : 8;
		for (uint32_t k = 0; k < ts->n_shape4; k++)
			ts->shape4[k] = in_bounds(v.data + 4 * k, 4) ?
						FB_U32(v.data + 4 * k) : 0;
	}
	vec_f32_first(t, 8, &ts->q_min);
	vec_f32_first(t, 9, &ts->q_max);
	vec_f32_first(t, 10, &ts->q_scale);
	ts->q_zp = vec_i32_first(t, 11);
	ts->size = t_scalar(t, 12, 4);
	/* f13 = workspace offset, f18 = blob index of a const tensor; both
	 * are u32 scalars in the v2 schema. */
	if (t_fo(t, 13)) {
		ts->offset = t_scalar(t, 13, 4);
		ts->has_offset = ts->offset != 0;
	}
	if (t_fo(t, 18)) {
		ts->blob_idx = t_scalar(t, 18, 4);
		ts->has_blob_idx = ts->blob_idx != 0;
	}
	(void)s;
}

static void parse_conv_attr(const struct table *t, struct rknn_conv_attr *a)
{
	struct vec v;
	const char *s = t_str(t, 0, NULL);

	memset(a, 0, sizeof(*a));
	if (!s)
		return;
	a->present = 1;
	a->auto_pad = s;
	/* NOTE: the suffix parameter must not be called n: the token n in
	 * v.n would be substituted too. */
#define READ_VEC(field, arr, sfx)                                             \
	do {                                                                  \
		if (t_vec(t, field, &v)) {                                    \
			uint32_t cap = (uint32_t)(sizeof(arr) / sizeof((arr)[0])); \
			a->n_##sfx = v.n < cap ? v.n : cap;                   \
			for (uint32_t k = 0; k < a->n_##sfx; k++)             \
				arr[k] = in_bounds(v.data + 4 * k, 4) ?       \
						 FB_U32(v.data + 4 * k) : 0;  \
		}                                                             \
	} while (0)
	READ_VEC(1, a->dilations, dilations);
	READ_VEC(2, a->group, group);
	READ_VEC(3, a->kernel, kernel);
	READ_VEC(4, a->pads, pads);
	READ_VEC(5, a->strides, strides);
#undef READ_VEC
}

static int parse_op(const struct table *t, struct rknn_op *op,
		    const struct rknn_tensor *tensors, uint32_t n_tensors)
{
	struct vec v;

	memset(op, 0, sizeof(*op));
	op->type = t_str(t, 1, NULL);
	op->name = t_str(t, 2, NULL);
	if (t_vec(t, 4, &v)) {
		op->n_inputs = v.n < 16 ? v.n : 16;
		for (uint32_t k = 0; k < op->n_inputs; k++)
			op->inputs[k] = in_bounds(v.data + 4 * k, 4) ?
						FB_U32(v.data + 4 * k) : 0;
	}
	if (t_vec(t, 5, &v)) {
		op->n_outputs = v.n < 16 ? v.n : 16;
		for (uint32_t k = 0; k < op->n_outputs; k++)
			op->outputs[k] = in_bounds(v.data + 4 * k, 4) ?
						 FB_U32(v.data + 4 * k) : 0;
	}
	/* f6 = vector<Table>: one register template entry per task strip;
	 * each entry's f0 is the tensor index of the template tensor and f8
	 * is the split level.  Entries with a split level above 1 are
	 * alternative multi-core tilings the official runtime does not use
	 * on this target (only level 0/1 entries are run: mobilenet_v1's
	 * 186 f6 entries become the 38 tasks of the single-core schedule). */
	if (t_vec(t, 6, &v)) {
		uint32_t n = v.n < RKNN_MAX_OP_TASKS ? v.n :
							      RKNN_MAX_OP_TASKS;
		uint32_t cnt = 0;

		if (v.n > RKNN_MAX_OP_TASKS)
			fprintf(stderr,
				"rknn: op %s has %u task templates (max %d)\n",
				op->name ? op->name : "?", v.n,
				RKNN_MAX_OP_TASKS);
		for (uint32_t k = 0; k < n; k++) {
			uint64_t ep = v.data + 4 * k;
			struct table et;
			uint32_t split;

			if (!in_bounds(ep, 4))
				continue;
			if (!table_at(ep + FB_U32(ep), &et))
				continue;
			split = (uint32_t)t_scalar(&et, 8, 4);
			if (split > 1)
				continue;
			op->tasks[cnt].tensor = t_scalar(&et, 0, 4);
			if (op->tasks[cnt].tensor < n_tensors)
				op->tasks[cnt].blob =
					tensors[op->tasks[cnt].tensor].blob_idx;
			cnt++;
		}
		op->n_tasks = cnt;
	}
	if (op->type &&
	    (strcmp(op->type, "Conv") == 0 ||
	     strcmp(op->type, "ConvRelu") == 0 ||
	     strcmp(op->type, "ConvClip") == 0 ||
	     strcmp(op->type, "ConvTranspose") == 0 ||
	     strcmp(op->type, "AveragePool") == 0 ||
	     strcmp(op->type, "MaxPool") == 0)) {
		uint64_t r8 = t_ref(t, 8);
		struct table at;

		if (r8 && table_at(r8, &at))
			parse_conv_attr(&at, &op->attr);
	}
	/* v6 op f10: six schedule task counts */
	if (t_vec(t, 10, &v)) {
		uint32_t n = v.n < 6 ? v.n : 6;

		for (uint32_t k = 0; k < n; k++)
			op->task_counts[k] =
				in_bounds(v.data + 4 * k, 4) ?
					FB_U32(v.data + 4 * k) : 0;
	}
	return 0;
}

static void parse_blobs(struct rknn_model *m, const struct table *root,
			int field)
{
	struct vec v;

	if (!t_vec(root, field, &v) || v.n == 0)
		return;
	m->n_blobs = v.n;
	m->blobs = calloc(v.n ? v.n : 1, sizeof(*m->blobs));
	for (uint32_t i = 0; i < v.n; i++) {
		uint64_t ep = v.data + 4 * i;
		struct table bt;

		if (!in_bounds(ep, 4))
			continue;
		if (!table_at(ep + FB_U32(ep), &bt))
			continue;
		{
			struct vec vb;

			if (t_vec(&bt, 0, &vb) && in_bounds(vb.data, vb.n)) {
				m->blobs[i].data = g_fb.d + vb.data;
				m->blobs[i].len = vb.n;
			}
		}
	}
}

static void parse_graph(const struct table *graph, struct rknn_graph *g)
{
	struct vec v;

	/* tensors: graph f0 */
	if (t_vec(graph, 0, &v)) {
		g->n_tensors = v.n;
		g->tensors = calloc(v.n ? v.n : 1, sizeof(*g->tensors));
		for (uint32_t i = 0; i < v.n; i++) {
			uint64_t ep = v.data + 4 * i;
			struct table tt;

			if (!in_bounds(ep, 4))
				continue;
			if (!table_at(ep + FB_U32(ep), &tt))
				continue;
			parse_tensor(&tt, &g->tensors[i]);
		}
	}
	/* operators: graph f1 */
	if (t_vec(graph, 1, &v)) {
		g->n_ops = v.n;
		g->ops = calloc(v.n ? v.n : 1, sizeof(*g->ops));
		for (uint32_t i = 0; i < v.n; i++) {
			uint64_t ep = v.data + 4 * i;
			struct table ot;

			if (!in_bounds(ep, 4))
				continue;
			if (!table_at(ep + FB_U32(ep), &ot))
				continue;
			parse_op(&ot, &g->ops[i], g->tensors,
				 g->n_tensors);
		}
	}
	/* input preprocessing config: graph f4, a vector of tables with
	 * f0 = mean_values (f32 vec), f1 = std_values (f32 vec) in the u8
	 * input domain */
	if (t_vec(graph, 4, &v)) {
		uint32_t n = v.n < RKNN_MODEL_MAX_IO ? v.n : RKNN_MODEL_MAX_IO;

		g->n_in_cfg = n;
		for (uint32_t i = 0; i < n; i++) {
			uint64_t ep = v.data + 4 * i;
			struct table ct;
			struct vec mv;

			if (!in_bounds(ep, 4))
				continue;
			if (!table_at(ep + FB_U32(ep), &ct))
				continue;
			for (uint32_t k = 0; k < 4; k++) {
				g->in_mean[i][k] = 0.0f;
				g->in_std[i][k] = 1.0f;
			}
			if (t_vec(&ct, 0, &mv)) {
				uint32_t cnt = mv.n < 4 ? mv.n : 4;

				for (uint32_t k = 0; k < cnt; k++) {
					uint32_t bits;

					if (!in_bounds(mv.data + 4 * k, 4))
						break;
					bits = FB_U32(mv.data + 4 * k);
					memcpy(&g->in_mean[i][k], &bits, 4);
				}
			}
			if (t_vec(&ct, 1, &mv)) {
				uint32_t cnt = mv.n < 4 ? mv.n : 4;

				for (uint32_t k = 0; k < cnt; k++) {
					uint32_t bits;

					if (!in_bounds(mv.data + 4 * k, 4))
						break;
					bits = FB_U32(mv.data + 4 * k);
					memcpy(&g->in_std[i][k], &bits, 4);
				}
			}
		}
	}
	/* v6: the precomputed regcmd/task template blobs are tensors named
	 * "regcmd" and "task" */
	for (uint32_t i = 0; i < g->n_tensors; i++) {
		const struct rknn_tensor *t = &g->tensors[i];

		if (!t->has_blob_idx || !t->name)
			continue;
		if (strcmp(t->name, "regcmd") == 0) {
			g->regcmd_blob = t->blob_idx;
			g->has_regcmd_blob = 1;
		} else if (strcmp(t->name, "task") == 0) {
			g->task_blob = t->blob_idx;
			g->has_task_blob = 1;
		}
	}
	/* inputs: graph f2, outputs: graph f3 (v6); fall back to
	 * InputOperator / OutputOperator ops */
	if (t_vec(graph, 2, &v)) {
		g->n_inputs = v.n < 16 ? v.n : 16;
		for (uint32_t i = 0; i < g->n_inputs; i++)
			g->inputs[i] = in_bounds(v.data + 4 * i, 4) ?
					       FB_U32(v.data + 4 * i) : 0;
	}
	if (t_vec(graph, 3, &v)) {
		g->n_outputs = v.n < 16 ? v.n : 16;
		for (uint32_t i = 0; i < g->n_outputs; i++)
			g->outputs[i] = in_bounds(v.data + 4 * i, 4) ?
						FB_U32(v.data + 4 * i) : 0;
	}
	if (g->n_inputs == 0) {
		for (uint32_t i = 0; i < g->n_ops; i++) {
			struct rknn_op *op = &g->ops[i];

			if (op->type &&
			    strcmp(op->type, "InputOperator") == 0 &&
			    op->n_outputs > 0 && g->n_inputs < 16)
				g->inputs[g->n_inputs++] = op->outputs[0];
		}
	}
	if (g->n_outputs == 0) {
		for (uint32_t i = 0; i < g->n_ops; i++) {
			struct rknn_op *op = &g->ops[i];

			if (op->type &&
			    strcmp(op->type, "OutputOperator") == 0 &&
			    op->n_inputs > 0 && g->n_outputs < 16)
				g->outputs[g->n_outputs++] = op->inputs[0];
		}
	}
}

static int parse_model(struct rknn_model *m)
{
	uint64_t export_size, cfg_size;
	struct table root;
	struct vec v;
	uint64_t off;

	if (m->file_size < 80)
		return -2;
	if (rd64(m->file) != 0x4E4E4B52ull) {
		fprintf(stderr, "rknn: bad magic\n");
		goto err;
	}
	m->version = rd64(m->file + 8);
	export_size = rd64(m->file + 16);
	off = m->version <= 1 ? 24 : 64;
	if (export_size > m->file_size - off) {
		fprintf(stderr, "rknn: bad export size\n");
		goto err;
	}
	m->export_data = m->file + off;
	m->export_size = export_size;
	cfg_size = rd64(m->file + off + export_size);
	m->config_json = (const char *)(m->file + off + export_size + 8);
	m->config_size = cfg_size;

	g_fb.d = m->export_data;
	g_fb.n = (size_t)m->export_size;

	if (!table_at(FB_U32(0), &root)) {
		fprintf(stderr, "rknn: bad root table\n");
		goto err;
	}

	/* blobs: v2 in root f4, v6 in root f20 */
	parse_blobs(m, &root, 4);
	if (m->n_blobs == 0)
		parse_blobs(m, &root, 20);

	/* graphs: root f2 vector<Graph> */
	if (!t_vec(&root, 2, &v) || v.n < 1) {
		fprintf(stderr, "rknn: no graph\n");
		goto err;
	}
	m->n_graphs = v.n;
	m->graphs = calloc(v.n, sizeof(*m->graphs));
	for (uint32_t gi = 0; gi < v.n; gi++) {
		uint64_t ep = v.data + 4 * gi;
		struct table graph;

		if (!in_bounds(ep, 4))
			goto err;
		if (!table_at(ep + FB_U32(ep), &graph)) {
			fprintf(stderr, "rknn: bad graph %u\n", gi);
			goto err;
		}
		parse_graph(&graph, &m->graphs[gi]);
	}
	m->tensors = m->graphs[0].tensors;
	m->n_tensors = m->graphs[0].n_tensors;
	m->ops = m->graphs[0].ops;
	m->n_ops = m->graphs[0].n_ops;
	if (m->version >= 6 || v.n > 1) {
		const char *dyn = t_str(&root, 16, NULL);
		if (v.n > 1 || (dyn && strstr(dyn, "dynamic")))
			m->dynamic_shape = 1;
	}
	return 0;
err:
	free(m->file);
	memset(m, 0, sizeof(*m));
	return -10;
}

int rknn_model_load_mem(const uint8_t *data, size_t len, struct rknn_model *m)
{
	memset(m, 0, sizeof(*m));
	if (len < 80)
		return -2;
	m->file = malloc(len);
	if (!m->file)
		return -3;
	memcpy(m->file, data, len);
	m->file_size = len;
	return parse_model(m);
}

int rknn_model_load(const char *path, struct rknn_model *m)
{
	FILE *fp = fopen(path, "rb");
	uint8_t *buf;
	long len;
	int ret;

	memset(m, 0, sizeof(*m));
	if (!fp) {
		perror("fopen");
		return -1;
	}
	fseek(fp, 0, SEEK_END);
	len = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	if (len < 80) {
		fclose(fp);
		return -2;
	}
	buf = malloc((size_t)len);
	if (!buf) {
		fclose(fp);
		return -3;
	}
	if (fread(buf, 1, (size_t)len, fp) != (size_t)len) {
		fclose(fp);
		free(buf);
		return -4;
	}
	fclose(fp);
	ret = rknn_model_load_mem(buf, (size_t)len, m);
	free(buf);
	return ret;
}

void rknn_model_free(struct rknn_model *m)
{
	for (uint32_t i = 0; i < m->n_graphs; i++) {
		free(m->graphs[i].tensors);
		free(m->graphs[i].ops);
	}
	free(m->graphs);
	free(m->blobs);
	free(m->file);
	memset(m, 0, sizeof(*m));
}

static uint64_t align64(uint64_t v)
{
	return (v + 63) & ~63ull;
}

/* Leading empty blobs are not part of the runtime weight buffer: the
 * official runtime copies blobs[first..] in order at 64-byte alignment
 * (v2: blobs 0/1 are empty, first = 2; v6: only blob 0, first = 1). */
uint32_t rknn_model_first_blob(const struct rknn_model *m)
{
	for (uint32_t i = 0; i < m->n_blobs; i++)
		if (m->blobs[i].len)
			return i;
	return m->n_blobs ? m->n_blobs - 1 : 0;
}

size_t rknn_model_weight_size(const struct rknn_model *m)
{
	uint64_t cursor = 0;
	uint32_t first = rknn_model_first_blob(m);

	for (uint32_t i = first; i < m->n_blobs; i++) {
		cursor = align64(cursor);
		cursor += m->blobs[i].len;
	}
	return (size_t)align64(cursor);
}

size_t rknn_model_build_weights(const struct rknn_model *m, uint8_t *buf,
				size_t cap)
{
	uint64_t cursor = 0;
	uint32_t first = rknn_model_first_blob(m);

	memset(buf, 0, cap < rknn_model_weight_size(m) ?
		       cap : rknn_model_weight_size(m));
	for (uint32_t i = first; i < m->n_blobs; i++) {
		cursor = align64(cursor);
		if (cursor + m->blobs[i].len > cap)
			return 0;
		if (m->blobs[i].len)
			memcpy(buf + cursor, m->blobs[i].data,
			       m->blobs[i].len);
		cursor += m->blobs[i].len;
	}
	return (size_t)cursor;
}
