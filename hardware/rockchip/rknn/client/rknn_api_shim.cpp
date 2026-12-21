/* SPDX-License-Identifier: Apache-2.0 */
/*
 * rknn_api_shim.cpp - the rknn_api.h ABI implemented on top of the RKNN AIDL
 * HAL (rockchip.rknn.IRknn/default).
 *
 * Installed as /system/lib64/librknnrt.so, it lets applications (native
 * binaries and JNI libraries) use the same rknn_init/rknn_run/rknn_query/...
 * calls as with librknnrt, while the model memory, NPU buffers and the DRM
 * render node stay in the HAL service process.  Several applications,
 * processes and model contexts can use the service at the same time; every
 * tensor crosses the binder boundary through a shared memory file descriptor
 * (memfd), never through Parcel byte arrays.
 */

#include "rknn_api.h"

#include <aidl/rockchip/rknn/IRknn.h>
#include <aidl/rockchip/rknn/IRknnContext.h>

#include <android/binder_manager.h>
#include <android/log.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ra = ::aidl::rockchip::rknn;

#define SHIM_LOG_TAG "rknnrt-shim"
#define SHIM_LOGW(...) __android_log_print(ANDROID_LOG_WARN, SHIM_LOG_TAG, __VA_ARGS__)
#define SHIM_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, SHIM_LOG_TAG, __VA_ARGS__)

namespace {

constexpr char kServiceName[] = "rockchip.rknn.IRknn/default";
constexpr int64_t kMaxModelSize = 1024LL * 1024 * 1024;  // 1 GiB

struct shim_ctx {
    std::mutex lock;
    std::shared_ptr<ra::IRknnContext> remote;
    uint64_t frame_id = 0;
    int64_t last_run_us = 0;
    int n_inputs = 0;
    int n_outputs = 0;
};

// State behind rknn_tensor_mem::priv_data.  For a memory created with
// rknn_create_mem() fd is an owned memfd; create_mem_from_fd() keeps a dup of
// the caller's fd so the mapping stays valid if the caller closes theirs.
struct shim_mem {
    int fd = -1;            // owned descriptor (memfd or dup of caller fd)
    bool owned_fd = true;
    void* map = nullptr;    // mapping owned by us (if mapped_virt)
    size_t map_len = 0;
    int64_t offset = 0;
    bool mapped_virt = false;
};

shim_ctx* toCtx(rknn_context context) {
    if (!context) {
        return nullptr;
    }
    return reinterpret_cast<shim_ctx*>(static_cast<uintptr_t>(context));
}

int statusToRknn(const ndk::ScopedAStatus& st) {
    if (st.isOk()) {
        return RKNN_SUCC;
    }
    if (st.getExceptionCode() == EX_SERVICE_SPECIFIC) {
        int32_t code = st.getServiceSpecificError();
        return code > 0 ? -code : code;
    }
    return RKNN_ERR_DEVICE_UNAVAILABLE;
}

std::shared_ptr<ra::IRknn> getService() {
    // The init service starts the HAL in class hal; when an application
    // starts very early, give it a moment instead of failing at once.
    for (int i = 0; i < 50; i++) {
        ndk::SpAIBinder binder(AServiceManager_checkService(kServiceName));
        if (binder.get() != nullptr) {
            auto service = ra::IRknn::fromBinder(binder);
            if (service) {
                return service;
            }
        }
        usleep(20000);
    }
    return nullptr;
}

ra::TensorAttr toAidlAttr(const rknn_tensor_attr& a) {
    ra::TensorAttr t;

    t.index = static_cast<int32_t>(a.index);
    t.nDims = static_cast<int32_t>(a.n_dims);
    t.dims.resize(RKNN_MAX_DIMS);
    for (int i = 0; i < RKNN_MAX_DIMS; i++) {
        t.dims[i] = static_cast<int32_t>(a.dims[i]);
    }
    t.name.assign(a.name, strnlen(a.name, sizeof(a.name)));
    t.nElems = static_cast<int32_t>(a.n_elems);
    t.size = static_cast<int32_t>(a.size);
    t.fmt = static_cast<int32_t>(a.fmt);
    t.type = static_cast<int32_t>(a.type);
    t.qntType = static_cast<int32_t>(a.qnt_type);
    t.fl = static_cast<int8_t>(a.fl);
    t.zp = a.zp;
    t.scale = a.scale;
    t.wStride = static_cast<int32_t>(a.w_stride);
    t.sizeWithStride = static_cast<int32_t>(a.size_with_stride);
    t.passThrough = a.pass_through != 0;
    t.hStride = static_cast<int32_t>(a.h_stride);
    return t;
}

rknn_tensor_attr fromAidlAttr(const ra::TensorAttr& t) {
    rknn_tensor_attr a;

    memset(&a, 0, sizeof(a));
    a.index = t.index < 0 ? 0 : static_cast<uint32_t>(t.index);
    a.n_dims = t.nDims < 0 ? 0 : static_cast<uint32_t>(t.nDims);
    for (int i = 0; i < RKNN_MAX_DIMS; i++) {
        a.dims[i] = i < static_cast<int>(t.dims.size()) && t.dims[i] >= 0
                            ? static_cast<uint32_t>(t.dims[i])
                            : 0;
    }
    size_t n = std::min(t.name.size(), sizeof(a.name) - 1);
    memcpy(a.name, t.name.data(), n);
    a.name[n] = '\0';
    a.n_elems = t.nElems < 0 ? 0 : static_cast<uint32_t>(t.nElems);
    a.size = t.size < 0 ? 0 : static_cast<uint32_t>(t.size);
    a.fmt = static_cast<rknn_tensor_format>(t.fmt);
    a.type = static_cast<rknn_tensor_type>(t.type);
    a.qnt_type = static_cast<rknn_tensor_qnt_type>(t.qntType);
    a.fl = static_cast<int8_t>(t.fl);
    a.zp = t.zp;
    a.scale = t.scale;
    a.w_stride = t.wStride < 0 ? 0 : static_cast<uint32_t>(t.wStride);
    a.size_with_stride = t.sizeWithStride < 0 ? 0 : static_cast<uint32_t>(t.sizeWithStride);
    a.pass_through = t.passThrough ? 1 : 0;
    a.h_stride = t.hStride < 0 ? 0 : static_cast<uint32_t>(t.hStride);
    return a;
}

int remoteQuery(shim_ctx* c, int queryCmd, int index, ra::QueryResult* res) {
    ndk::ScopedAStatus st = c->remote->query(queryCmd, index, res);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return res->status;
}

}  // namespace

extern "C" {

int rknn_init(rknn_context* context, void* model, uint32_t size, uint32_t flag,
              rknn_init_extend* extend) {
    if (!context || !model) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::shared_ptr<ra::IRknn> service = getService();
    if (!service) {
        SHIM_LOGE("RKNN HAL service %s is not available", kServiceName);
        return RKNN_ERR_DEVICE_UNAVAILABLE;
    }

    ndk::ScopedFileDescriptor model_fd;
    int64_t offset = 0;
    int64_t model_size = 0;
    if (size == 0) {
        int fd = open(static_cast<const char*>(model), O_RDONLY | O_CLOEXEC);
        struct stat st;

        if (fd < 0) {
            return RKNN_ERR_MODEL_INVALID;
        }
        if (fstat(fd, &st) != 0 || st.st_size <= 0) {
            close(fd);
            return RKNN_ERR_MODEL_INVALID;
        }
        model_size = st.st_size;
        if (model_size > kMaxModelSize) {
            close(fd);
            return RKNN_ERR_MODEL_INVALID;
        }
        model_fd = ndk::ScopedFileDescriptor(fd);
    } else {
        if (size > static_cast<uint32_t>(kMaxModelSize)) {
            return RKNN_ERR_MODEL_INVALID;
        }
        int fd = memfd_create("rknn-model", MFD_CLOEXEC);
        if (fd < 0) {
            return RKNN_ERR_MALLOC_FAIL;
        }
        if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
            close(fd);
            return RKNN_ERR_MALLOC_FAIL;
        }
        void* m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) {
            close(fd);
            return RKNN_ERR_MALLOC_FAIL;
        }
        memcpy(m, model, size);
        munmap(m, size);
        model_fd = ndk::ScopedFileDescriptor(fd);
        model_size = size;
    }

    std::shared_ptr<ra::IRknnContext> remote;
    ndk::ScopedAStatus st = service->createContext(model_fd, offset, model_size,
                                                   static_cast<int32_t>(flag), &remote);
    if (!st.isOk() || !remote) {
        return statusToRknn(st);
    }
    auto sc = std::make_unique<shim_ctx>();
    sc->remote = remote;
    ra::QueryResult q;
    int ret = remoteQuery(sc.get(), RKNN_QUERY_IN_OUT_NUM, 0, &q);
    if (ret != RKNN_SUCC) {
        return ret;
    }
    sc->n_inputs = q.inOutNum.nInput;
    sc->n_outputs = q.inOutNum.nOutput;
    *context = static_cast<rknn_context>(reinterpret_cast<uintptr_t>(sc.release()));
    if (extend) {
        extend->ctx = *context;
        extend->real_model_offset = 0;
        extend->real_model_size = static_cast<uint32_t>(model_size);
    }
    return RKNN_SUCC;
}

int rknn_dup_context(rknn_context* context_in, rknn_context* context_out) {
    if (!context_in || !context_out) {
        return RKNN_ERR_PARAM_INVALID;
    }
    shim_ctx* in = toCtx(*context_in);
    if (!in) {
        return RKNN_ERR_CTX_INVALID;
    }
    std::lock_guard<std::mutex> guard(in->lock);
    std::shared_ptr<ra::IRknnContext> remote;
    ndk::ScopedAStatus st = in->remote->duplicate(&remote);
    if (!st.isOk() || !remote) {
        return statusToRknn(st);
    }
    auto sc = std::make_unique<shim_ctx>();
    sc->remote = remote;
    sc->n_inputs = in->n_inputs;
    sc->n_outputs = in->n_outputs;
    *context_out = static_cast<rknn_context>(reinterpret_cast<uintptr_t>(sc.release()));
    return RKNN_SUCC;
}

int rknn_destroy(rknn_context context) {
    shim_ctx* c = toCtx(context);
    if (!c) {
        return RKNN_ERR_CTX_INVALID;
    }
    {
        std::lock_guard<std::mutex> guard(c->lock);
        if (c->remote) {
            int32_t ret = 0;
            ndk::ScopedAStatus st = c->remote->close(&ret);
            (void)st;
            c->remote.reset();
        }
    }
    delete c;
    return RKNN_SUCC;
}

int rknn_query(rknn_context context, rknn_query_cmd cmd, void* info, uint32_t size) {
    shim_ctx* c = toCtx(context);
    if (!c || !info) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    ra::QueryResult res;
    int ret = RKNN_SUCC;

    switch (cmd) {
    case RKNN_QUERY_IN_OUT_NUM: {
        rknn_input_output_num* n = static_cast<rknn_input_output_num*>(info);

        if (size < sizeof(*n)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        ret = remoteQuery(c, RKNN_QUERY_IN_OUT_NUM, 0, &res);
        if (ret == RKNN_SUCC) {
            n->n_input = static_cast<uint32_t>(res.inOutNum.nInput);
            n->n_output = static_cast<uint32_t>(res.inOutNum.nOutput);
        }
        return ret;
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
        rknn_tensor_attr* a = static_cast<rknn_tensor_attr*>(info);

        if (size < sizeof(*a)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        ret = remoteQuery(c, cmd, static_cast<int>(a->index), &res);
        if (ret == RKNN_SUCC) {
            *a = fromAidlAttr(res.attr);
        }
        return ret;
    }
    case RKNN_QUERY_SDK_VERSION: {
        rknn_sdk_version* v = static_cast<rknn_sdk_version*>(info);

        if (size < sizeof(*v)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        ret = remoteQuery(c, cmd, 0, &res);
        if (ret == RKNN_SUCC) {
            memset(v, 0, sizeof(*v));
            snprintf(v->api_version, sizeof(v->api_version), "%s",
                     res.sdkVersion.apiVersion.c_str());
            snprintf(v->drv_version, sizeof(v->drv_version), "%s",
                     res.sdkVersion.drvVersion.c_str());
        }
        return ret;
    }
    case RKNN_QUERY_PERF_DETAIL: {
        rknn_perf_detail* p = static_cast<rknn_perf_detail*>(info);

        if (size < sizeof(*p)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        p->perf_data = NULL;
        p->data_len = 0;
        return RKNN_SUCC;
    }
    case RKNN_QUERY_PERF_RUN: {
        rknn_perf_run* p = static_cast<rknn_perf_run*>(info);

        if (size < sizeof(*p)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        ret = remoteQuery(c, cmd, 0, &res);
        if (ret == RKNN_SUCC) {
            p->run_duration = res.runDuration;
        }
        return ret;
    }
    case RKNN_QUERY_MEM_SIZE:
    case RKNN_QUERY_DEVICE_MEM_INFO: {
        rknn_mem_size* m = static_cast<rknn_mem_size*>(info);

        if (size < sizeof(*m)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        memset(m, 0, sizeof(*m));
        ret = remoteQuery(c, cmd, 0, &res);
        if (ret == RKNN_SUCC) {
            m->total_weight_size = static_cast<uint32_t>(res.memSize.totalWeightSize);
            m->total_internal_size = static_cast<uint32_t>(res.memSize.totalInternalSize);
            m->total_dma_allocated_size = static_cast<uint64_t>(res.memSize.totalDmaAllocatedSize);
            m->total_sram_size = static_cast<uint32_t>(res.memSize.totalSramSize);
            m->free_sram_size = static_cast<uint32_t>(res.memSize.freeSramSize);
        }
        return ret;
    }
    case RKNN_QUERY_CUSTOM_STRING: {
        rknn_custom_string* s = static_cast<rknn_custom_string*>(info);

        if (size < sizeof(*s)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        memset(s, 0, sizeof(*s));
        ret = remoteQuery(c, cmd, 0, &res);
        if (ret == RKNN_SUCC) {
            snprintf(s->string, sizeof(s->string), "%s", res.customString.c_str());
        }
        return ret;
    }
    case RKNN_QUERY_INPUT_DYNAMIC_RANGE: {
        rknn_input_range* r = static_cast<rknn_input_range*>(info);
        uint32_t idx;

        if (size < sizeof(*r)) {
            return RKNN_ERR_PARAM_INVALID;
        }
        idx = r->index;
        ret = remoteQuery(c, cmd, static_cast<int>(idx), &res);
        if (ret != RKNN_SUCC) {
            return ret;
        }
        memset(r, 0, sizeof(*r));
        r->index = idx;
        r->shape_number = static_cast<uint32_t>(std::max(0, res.dynamicRange.shapeNumber));
        if (r->shape_number > RKNN_MAX_DYNAMIC_SHAPE_NUM) {
            r->shape_number = RKNN_MAX_DYNAMIC_SHAPE_NUM;
        }
        r->fmt = static_cast<rknn_tensor_format>(res.dynamicRange.fmt);
        snprintf(r->name, sizeof(r->name), "%s", res.dynamicRange.name.c_str());
        r->n_dims = static_cast<uint32_t>(std::max(0, res.dynamicRange.nDims));
        for (uint32_t s = 0; s < r->shape_number; s++) {
            for (uint32_t d = 0; d < RKNN_MAX_DIMS; d++) {
                size_t pos = static_cast<size_t>(s) * RKNN_MAX_DIMS + d;
                r->dyn_range[s][d] =
                        pos < res.dynamicRange.dims.size() && res.dynamicRange.dims[pos] >= 0
                                ? static_cast<uint32_t>(res.dynamicRange.dims[pos])
                                : 0;
            }
        }
        return RKNN_SUCC;
    }
    default:
        return RKNN_ERR_PARAM_INVALID;
    }
}

int rknn_inputs_set(rknn_context context, uint32_t n_inputs, rknn_input inputs[]) {
    shim_ctx* c = toCtx(context);
    if (!c || !inputs || n_inputs < 1) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    std::vector<ra::InputBuffer> bufs(n_inputs);
    for (uint32_t i = 0; i < n_inputs; i++) {
        if (!inputs[i].buf || inputs[i].size == 0) {
            return RKNN_ERR_INPUT_INVALID;
        }
        int fd = memfd_create("rknn-input", MFD_CLOEXEC);
        if (fd < 0) {
            return RKNN_ERR_MALLOC_FAIL;
        }
        if (ftruncate(fd, static_cast<off_t>(inputs[i].size)) != 0) {
            close(fd);
            return RKNN_ERR_MALLOC_FAIL;
        }
        void* m = mmap(nullptr, inputs[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (m == MAP_FAILED) {
            close(fd);
            return RKNN_ERR_MALLOC_FAIL;
        }
        memcpy(m, inputs[i].buf, inputs[i].size);
        munmap(m, inputs[i].size);
        bufs[i].index = static_cast<int32_t>(inputs[i].index);
        bufs[i].size = static_cast<int64_t>(inputs[i].size);
        bufs[i].passThrough = inputs[i].pass_through != 0;
        bufs[i].type = static_cast<int32_t>(inputs[i].type);
        bufs[i].fmt = static_cast<int32_t>(inputs[i].fmt);
        bufs[i].data = ndk::ScopedFileDescriptor(fd);
    }
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->inputsSet(bufs, &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_set_core_mask(rknn_context context, rknn_core_mask core_mask) {
    shim_ctx* c = toCtx(context);
    if (!c) {
        return RKNN_ERR_CTX_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->setCoreMask(static_cast<int32_t>(core_mask), &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_set_batch_core_num(rknn_context context, int core_num) {
    shim_ctx* c = toCtx(context);
    if (!c) {
        return RKNN_ERR_CTX_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->setBatchCoreNum(core_num, &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_run(rknn_context context, rknn_run_extend* extend) {
    shim_ctx* c = toCtx(context);
    if (!c) {
        return RKNN_ERR_CTX_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    ra::RunResult res;
    ndk::ScopedAStatus st = c->remote->run(extend ? extend->timeout_ms : 0, &res);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    if (res.status != RKNN_SUCC) {
        return res.status;
    }
    c->frame_id = static_cast<uint64_t>(res.frameId);
    c->last_run_us = res.durationUs;
    if (extend) {
        extend->frame_id = c->frame_id;
        extend->fence_fd = -1;
    }
    return RKNN_SUCC;
}

int rknn_wait(rknn_context context, rknn_run_extend* extend) {
    shim_ctx* c = toCtx(context);
    if (!c) {
        return RKNN_ERR_CTX_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    int64_t frame_id = 0;
    ndk::ScopedAStatus st = c->remote->wait(&frame_id);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    if (extend) {
        extend->frame_id = static_cast<uint64_t>(frame_id);
        extend->fence_fd = -1;
    }
    return RKNN_SUCC;
}

int rknn_outputs_get(rknn_context context, uint32_t n_outputs, rknn_output outputs[],
                     rknn_output_extend* extend) {
    shim_ctx* c = toCtx(context);
    if (!c || !outputs || n_outputs < 1) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    std::vector<ra::OutputSpec> specs(n_outputs);
    for (uint32_t i = 0; i < n_outputs; i++) {
        specs[i].index = static_cast<int32_t>(outputs[i].index);
        specs[i].wantFloat = outputs[i].want_float != 0;
    }
    ra::OutputsResult res;
    ndk::ScopedAStatus st = c->remote->getOutputs(specs, &res);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    int ret = res.status;
    const int fd = res.data.get();
    void* map = nullptr;
    size_t map_len = 0;
    if (fd >= 0) {
        struct stat stt;

        if (fstat(fd, &stt) == 0 && stt.st_size > 0) {
            map_len = static_cast<size_t>(stt.st_size);
            map = mmap(nullptr, map_len, PROT_READ, MAP_SHARED, fd, 0);
            if (map == MAP_FAILED) {
                map = nullptr;
                map_len = 0;
            }
        }
    }
    if (map_len > 0 && !map) {
        return RKNN_ERR_FAIL;
    }
    for (uint32_t i = 0; i < n_outputs; i++) {
        if (i >= res.outputs.size()) {
            if (ret == RKNN_SUCC) {
                ret = RKNN_ERR_OUTPUT_INVALID;
            }
            break;
        }
        const ra::OutputInfo& info = res.outputs[i];

        if (info.status != 0) {
            if (ret == RKNN_SUCC) {
                ret = info.status;
            }
            continue;
        }
        if (info.index != static_cast<int32_t>(outputs[i].index)) {
            if (ret == RKNN_SUCC) {
                ret = RKNN_ERR_OUTPUT_INVALID;
            }
            break;
        }
        if (info.offset < 0 || info.size < 0) {
            if (ret == RKNN_SUCC) {
                ret = RKNN_ERR_OUTPUT_INVALID;
            }
            break;
        }
        const size_t off = static_cast<size_t>(info.offset);
        const size_t sz = static_cast<size_t>(info.size);

        if (sz == 0) {
            outputs[i].size = 0;
            continue;
        }
        if (!map || off > map_len || sz > map_len - off) {
            if (ret == RKNN_SUCC) {
                ret = RKNN_ERR_OUTPUT_INVALID;
            }
            break;
        }
        if (outputs[i].is_prealloc) {
            if (!outputs[i].buf || outputs[i].size < sz) {
                if (ret == RKNN_SUCC) {
                    ret = RKNN_ERR_OUTPUT_INVALID;
                }
                break;
            }
            memcpy(outputs[i].buf, static_cast<const uint8_t*>(map) + off, sz);
            outputs[i].size = static_cast<uint32_t>(sz);
        } else {
            void* b = malloc(sz);

            if (!b) {
                if (ret == RKNN_SUCC) {
                    ret = RKNN_ERR_MALLOC_FAIL;
                }
                break;
            }
            memcpy(b, static_cast<const uint8_t*>(map) + off, sz);
            outputs[i].buf = b;
            outputs[i].size = static_cast<uint32_t>(sz);
        }
    }
    if (map) {
        munmap(map, map_len);
    }
    if (ret == RKNN_SUCC && extend) {
        extend->frame_id = c->frame_id;
    }
    return ret;
}

int rknn_outputs_release(rknn_context context, uint32_t n_outputs, rknn_output outputs[]) {
    if (!toCtx(context) || !outputs) {
        return RKNN_ERR_PARAM_INVALID;
    }
    for (uint32_t i = 0; i < n_outputs; i++) {
        if (!outputs[i].is_prealloc && outputs[i].buf) {
            free(outputs[i].buf);
            outputs[i].buf = NULL;
        }
    }
    return RKNN_SUCC;
}

rknn_tensor_mem* rknn_create_mem(rknn_context ctx, uint32_t size) {
    if (!toCtx(ctx) || size == 0) {
        return NULL;
    }
    int fd = memfd_create("rknn-mem", MFD_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return NULL;
    }
    void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    shim_mem* sm = new (std::nothrow) shim_mem();
    rknn_tensor_mem* mem = static_cast<rknn_tensor_mem*>(calloc(1, sizeof(*mem)));

    if (!sm || !mem) {
        delete sm;
        free(mem);
        munmap(map, size);
        close(fd);
        return NULL;
    }
    sm->fd = fd;
    sm->owned_fd = true;
    sm->map = map;
    sm->map_len = size;
    sm->offset = 0;
    sm->mapped_virt = true;
    mem->virt_addr = map;
    mem->phys_addr = 0;
    mem->fd = fd;
    mem->offset = 0;
    mem->size = size;
    mem->flags = RKNN_TENSOR_MEMORY_FLAGS_ALLOC_INSIDE;
    mem->priv_data = sm;
    return mem;
}

rknn_tensor_mem* rknn_create_mem_from_phys(rknn_context ctx, uint64_t phys_addr, void* virt_addr,
                                           uint32_t size) {
    (void)ctx;
    (void)phys_addr;
    (void)virt_addr;
    (void)size;
    // A process physical address cannot be used by the HAL process.
    return NULL;
}

rknn_tensor_mem* rknn_create_mem_from_fd(rknn_context ctx, int32_t fd, void* virt_addr,
                                         uint32_t size, int32_t offset) {
    if (!toCtx(ctx) || fd < 0 || size == 0 || offset < 0) {
        return NULL;
    }
    int dupfd = dup(fd);
    if (dupfd < 0) {
        return NULL;
    }
    shim_mem* sm = new (std::nothrow) shim_mem();
    rknn_tensor_mem* mem = static_cast<rknn_tensor_mem*>(calloc(1, sizeof(*mem)));

    if (!sm || !mem) {
        delete sm;
        free(mem);
        close(dupfd);
        return NULL;
    }
    void* mapped = virt_addr;
    void* map = nullptr;
    size_t map_len = 0;
    bool mapped_virt = false;
    if (!mapped) {
        long page = sysconf(_SC_PAGESIZE);

        if (page <= 0) {
            page = 4096;
        }
        off_t base = static_cast<off_t>((offset / page) * page);
        size_t delta = static_cast<size_t>(offset - base);
        size_t len = delta + size;

        map = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, dupfd, base);
        if (map == MAP_FAILED) {
            delete sm;
            free(mem);
            close(dupfd);
            return NULL;
        }
        map_len = len;
        mapped = static_cast<uint8_t*>(map) + delta;
        mapped_virt = true;
    }
    sm->fd = dupfd;
    sm->owned_fd = true;
    sm->map = map;
    sm->map_len = map_len;
    sm->offset = offset;
    sm->mapped_virt = mapped_virt;
    mem->virt_addr = mapped;
    mem->phys_addr = 0;
    mem->fd = fd;
    mem->offset = offset;
    mem->size = size;
    mem->flags = RKNN_TENSOR_MEMORY_FLAGS_FROM_FD;
    mem->priv_data = sm;
    return mem;
}

rknn_tensor_mem* rknn_create_mem_from_mb_blk(rknn_context ctx, void* mb_blk, int32_t offset) {
    (void)ctx;
    (void)mb_blk;
    (void)offset;
    return NULL;
}

int rknn_destroy_mem(rknn_context ctx, rknn_tensor_mem* mem) {
    if (!toCtx(ctx) || !mem) {
        return RKNN_ERR_PARAM_INVALID;
    }
    shim_mem* sm = static_cast<shim_mem*>(mem->priv_data);

    if (sm) {
        if (sm->map && sm->mapped_virt) {
            munmap(sm->map, sm->map_len);
        }
        if (sm->owned_fd && sm->fd >= 0) {
            close(sm->fd);
        }
        delete sm;
    }
    mem->virt_addr = NULL;
    mem->priv_data = NULL;
    free(mem);
    return RKNN_SUCC;
}

int rknn_set_weight_mem(rknn_context ctx, rknn_tensor_mem* mem) {
    shim_ctx* c = toCtx(ctx);
    if (!c || !mem || !mem->virt_addr) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->setWeightMem(static_cast<int64_t>(mem->size), &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_set_internal_mem(rknn_context ctx, rknn_tensor_mem* mem) {
    shim_ctx* c = toCtx(ctx);
    if (!c || !mem || !mem->virt_addr) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->setInternalMem(static_cast<int64_t>(mem->size), &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_set_io_mem(rknn_context ctx, rknn_tensor_mem* mem, rknn_tensor_attr* attr) {
    shim_ctx* c = toCtx(ctx);
    if (!c || !mem || !attr || !mem->virt_addr) {
        return RKNN_ERR_PARAM_INVALID;
    }
    shim_mem* sm = static_cast<shim_mem*>(mem->priv_data);
    if (!sm || sm->fd < 0) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    int pfd = dup(sm->fd);
    if (pfd < 0) {
        return RKNN_ERR_MALLOC_FAIL;
    }
    ndk::ScopedFileDescriptor data(pfd);
    ra::TensorAttr tattr = toAidlAttr(*attr);
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->setIoMem(data, static_cast<int64_t>(sm->offset),
                                                static_cast<int64_t>(mem->size), tattr, &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_set_input_shapes(rknn_context ctx, uint32_t n_inputs, rknn_tensor_attr attr[]) {
    shim_ctx* c = toCtx(ctx);
    if (!c || !attr || n_inputs == 0 || n_inputs > 16) {
        return RKNN_ERR_PARAM_INVALID;
    }
    std::lock_guard<std::mutex> guard(c->lock);
    std::vector<ra::TensorAttr> attrs(n_inputs);
    for (uint32_t i = 0; i < n_inputs; i++) {
        attrs[i] = toAidlAttr(attr[i]);
    }
    int32_t ret = RKNN_ERR_FAIL;
    ndk::ScopedAStatus st = c->remote->setInputShapes(attrs, &ret);
    if (!st.isOk()) {
        return statusToRknn(st);
    }
    return ret;
}

int rknn_set_input_shape(rknn_context ctx, rknn_tensor_attr* attr) {
    if (!toCtx(ctx) || !attr) {
        return RKNN_ERR_PARAM_INVALID;
    }
    return rknn_set_input_shapes(ctx, 1, attr);
}

}  // extern "C"
