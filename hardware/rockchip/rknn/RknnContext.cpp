/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "RknnContext.h"

#include <android-base/logging.h>
#include <android/binder_ibinder.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace aidl::rockchip::rknn {

namespace {

constexpr int kMaxIoBindings = 32;
constexpr uint32_t kMaxOutputsPerCall = 64;

void fillTensorAttr(const rknn_tensor_attr& a, TensorAttr* t) {
    t->index = static_cast<int32_t>(a.index);
    t->nDims = static_cast<int32_t>(a.n_dims);
    t->dims.resize(RKNN_MAX_DIMS);
    for (int i = 0; i < RKNN_MAX_DIMS; i++) {
        t->dims[i] = static_cast<int32_t>(a.dims[i]);
    }
    t->name.assign(a.name, strnlen(a.name, sizeof(a.name)));
    t->nElems = static_cast<int32_t>(a.n_elems);
    t->size = static_cast<int32_t>(a.size);
    t->fmt = static_cast<int32_t>(a.fmt);
    t->type = static_cast<int32_t>(a.type);
    t->qntType = static_cast<int32_t>(a.qnt_type);
    t->fl = static_cast<int8_t>(a.fl);
    t->zp = static_cast<int32_t>(a.zp);
    t->scale = a.scale;
    t->wStride = static_cast<int32_t>(a.w_stride);
    t->sizeWithStride = static_cast<int32_t>(a.size_with_stride);
    t->passThrough = a.pass_through != 0;
    t->hStride = static_cast<int32_t>(a.h_stride);
}

rknn_tensor_attr toRknnAttr(const TensorAttr& t) {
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

// Map the client memory described by (fd, offset, size) priv-write.  offset
// does not have to be page aligned (rknn_tensor_mem.offset).
int mapClientFd(int fd, int64_t offset, int64_t size, void** map_out, size_t* len_out,
                uint8_t** ptr_out) {
    if (fd < 0 || offset < 0 || size <= 0) {
        return -1;
    }
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) {
        page = 4096;
    }
    const off_t base = static_cast<off_t>((offset / page) * page);
    const size_t delta = static_cast<size_t>(offset - base);
    if (static_cast<uint64_t>(delta) + static_cast<uint64_t>(size) > SIZE_MAX) {
        return -1;
    }
    const size_t len = delta + static_cast<size_t>(size);
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size > 0 &&
        static_cast<uint64_t>(base) + len > static_cast<uint64_t>(st.st_size)) {
        return -1;
    }
    void* m = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
    if (m == MAP_FAILED) {
        return -1;
    }
    *map_out = m;
    *len_out = len;
    *ptr_out = static_cast<uint8_t*>(m) + delta;
    return 0;
}

}  // namespace

bool ContextTracker::acquire(uid_t uid) {
    std::lock_guard<std::mutex> guard(lock_);
    if (total_ >= 64) {
        return false;
    }
    auto it = per_uid_.find(uid);
    int count = it == per_uid_.end() ? 0 : it->second;
    if (count >= 16) {
        return false;
    }
    per_uid_[uid] = count + 1;
    total_++;
    return true;
}

void ContextTracker::release(uid_t uid) {
    std::lock_guard<std::mutex> guard(lock_);
    auto it = per_uid_.find(uid);
    if (it == per_uid_.end() || it->second <= 0) {
        return;
    }
    if (--it->second == 0) {
        per_uid_.erase(it);
    }
    if (total_ > 0) {
        total_--;
    }
}

int ContextTracker::total() const {
    std::lock_guard<std::mutex> guard(lock_);
    return total_;
}

RknnContext::RknnContext(rknn_context ctx, uid_t owner, std::shared_ptr<ContextTracker> tracker)
    : ctx_(ctx), owner_(owner), tracker_(std::move(tracker)) {}

RknnContext::~RknnContext() {
    std::lock_guard<std::mutex> guard(lock_);
    releaseLocked();
}

bool RknnContext::checkCaller() const {
    return AIBinder_getCallingUid() == owner_;
}

bool RknnContext::resolveIoIndex(const TensorAttr& attr, bool* is_out, int* index) const {
    rknn_input_output_num num;

    memset(&num, 0, sizeof(num));
    if (rknn_query(ctx_, RKNN_QUERY_IN_OUT_NUM, &num, sizeof(num)) != RKNN_SUCC) {
        return false;
    }
    if (!attr.name.empty()) {
        for (uint32_t i = 0; i < num.n_input; i++) {
            rknn_tensor_attr a;
            memset(&a, 0, sizeof(a));
            a.index = i;
            if (rknn_query(ctx_, RKNN_QUERY_INPUT_ATTR, &a, sizeof(a)) != RKNN_SUCC) {
                continue;
            }
            if (attr.name == std::string(a.name, strnlen(a.name, sizeof(a.name)))) {
                *is_out = false;
                *index = static_cast<int>(i);
                return true;
            }
        }
        for (uint32_t i = 0; i < num.n_output; i++) {
            rknn_tensor_attr a;
            memset(&a, 0, sizeof(a));
            a.index = i;
            if (rknn_query(ctx_, RKNN_QUERY_OUTPUT_ATTR, &a, sizeof(a)) != RKNN_SUCC) {
                continue;
            }
            if (attr.name == std::string(a.name, strnlen(a.name, sizeof(a.name)))) {
                *is_out = true;
                *index = static_cast<int>(i);
                return true;
            }
        }
        return false;
    }
    if (attr.index < 0) {
        return false;
    }
    const uint32_t idx = static_cast<uint32_t>(attr.index);
    if (idx < num.n_input) {
        *is_out = false;
        *index = static_cast<int>(idx);
        return true;
    }
    if (idx < num.n_output) {
        *is_out = true;
        *index = static_cast<int>(idx);
        return true;
    }
    return false;
}

int RknnContext::syncInputsLocked() {
    for (auto& b : io_) {
        if (b.is_out || !b.client_ptr || !b.rt_mem || !b.rt_mem->virt_addr) {
            continue;
        }
        size_t n = static_cast<size_t>(std::min<uint64_t>(b.mem_size, b.rt_mem->size));
        if (n) {
            memcpy(b.rt_mem->virt_addr, b.client_ptr, n);
        }
    }
    return RKNN_SUCC;
}

int RknnContext::syncOutputsLocked() {
    for (auto& b : io_) {
        if (!b.is_out || !b.client_ptr || !b.rt_mem || !b.rt_mem->virt_addr) {
            continue;
        }
        size_t n = static_cast<size_t>(std::min<uint64_t>(b.mem_size, b.rt_mem->size));
        if (n) {
            memcpy(b.client_ptr, b.rt_mem->virt_addr, n);
        }
    }
    return RKNN_SUCC;
}

void RknnContext::releaseLocked() {
    if (closed_) {
        return;
    }
    closed_ = true;
    for (auto& b : io_) {
        if (b.rt_mem) {
            rknn_destroy_mem(ctx_, b.rt_mem);
        }
        if (b.client_map) {
            munmap(b.client_map, b.map_len);
        }
    }
    io_.clear();
    if (weight_mem_) {
        rknn_destroy_mem(ctx_, weight_mem_);
        weight_mem_ = nullptr;
    }
    if (internal_mem_) {
        rknn_destroy_mem(ctx_, internal_mem_);
        internal_mem_ = nullptr;
    }
    if (ctx_) {
        rknn_destroy(ctx_);
        ctx_ = 0;
    }
    if (tracker_) {
        tracker_->release(owner_);
        tracker_.reset();
    }
}

ndk::ScopedAStatus RknnContext::query(int32_t queryCmd, int32_t index,
                                      QueryResult* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);
    QueryResult res;
    int ret = RKNN_SUCC;

    res.status = RKNN_ERR_CTX_INVALID;
    if (!checkCaller() || closed_ || !ctx_) {
        *_aidl_return = std::move(res);
        return ndk::ScopedAStatus::ok();
    }
    const auto cmd = static_cast<rknn_query_cmd>(queryCmd);
    switch (cmd) {
    case RKNN_QUERY_IN_OUT_NUM: {
        rknn_input_output_num n;

        memset(&n, 0, sizeof(n));
        ret = rknn_query(ctx_, cmd, &n, sizeof(n));
        if (ret == RKNN_SUCC) {
            res.inOutNum.nInput = static_cast<int32_t>(n.n_input);
            res.inOutNum.nOutput = static_cast<int32_t>(n.n_output);
        }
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
        rknn_tensor_attr a;

        memset(&a, 0, sizeof(a));
        a.index = index < 0 ? 0 : static_cast<uint32_t>(index);
        ret = rknn_query(ctx_, cmd, &a, sizeof(a));
        if (ret == RKNN_SUCC) {
            fillTensorAttr(a, &res.attr);
        }
        break;
    }
    case RKNN_QUERY_SDK_VERSION: {
        rknn_sdk_version v;

        memset(&v, 0, sizeof(v));
        ret = rknn_query(ctx_, cmd, &v, sizeof(v));
        if (ret == RKNN_SUCC) {
            res.sdkVersion.apiVersion.assign(v.api_version,
                                            strnlen(v.api_version, sizeof(v.api_version)));
            res.sdkVersion.drvVersion.assign(v.drv_version,
                                            strnlen(v.drv_version, sizeof(v.drv_version)));
        }
        break;
    }
    case RKNN_QUERY_PERF_DETAIL: {
        rknn_perf_detail p;

        memset(&p, 0, sizeof(p));
        ret = rknn_query(ctx_, cmd, &p, sizeof(p));
        break;
    }
    case RKNN_QUERY_PERF_RUN: {
        rknn_perf_run p;

        memset(&p, 0, sizeof(p));
        ret = rknn_query(ctx_, cmd, &p, sizeof(p));
        if (ret == RKNN_SUCC) {
            res.runDuration = p.run_duration;
        }
        break;
    }
    case RKNN_QUERY_MEM_SIZE:
    case RKNN_QUERY_DEVICE_MEM_INFO: {
        rknn_mem_size m;

        memset(&m, 0, sizeof(m));
        ret = rknn_query(ctx_, cmd, &m, sizeof(m));
        if (ret == RKNN_SUCC) {
            res.memSize.totalWeightSize = m.total_weight_size;
            res.memSize.totalInternalSize = m.total_internal_size;
            res.memSize.totalDmaAllocatedSize = m.total_dma_allocated_size;
            res.memSize.totalSramSize = m.total_sram_size;
            res.memSize.freeSramSize = m.free_sram_size;
        }
        break;
    }
    case RKNN_QUERY_CUSTOM_STRING: {
        rknn_custom_string s;

        memset(&s, 0, sizeof(s));
        ret = rknn_query(ctx_, cmd, &s, sizeof(s));
        if (ret == RKNN_SUCC) {
            res.customString.assign(s.string, strnlen(s.string, sizeof(s.string)));
        }
        break;
    }
    case RKNN_QUERY_INPUT_DYNAMIC_RANGE: {
        rknn_input_range* r = static_cast<rknn_input_range*>(calloc(1, sizeof(*r)));

        if (!r) {
            ret = RKNN_ERR_MALLOC_FAIL;
            break;
        }
        r->index = index < 0 ? 0 : static_cast<uint32_t>(index);
        ret = rknn_query(ctx_, cmd, r, sizeof(*r));
        if (ret == RKNN_SUCC) {
            InputRange& ir = res.dynamicRange;

            ir.index = static_cast<int32_t>(r->index);
            ir.shapeNumber = static_cast<int32_t>(r->shape_number);
            ir.fmt = static_cast<int32_t>(r->fmt);
            ir.name.assign(r->name, strnlen(r->name, sizeof(r->name)));
            ir.nDims = static_cast<int32_t>(r->n_dims);
            uint32_t rows = r->shape_number;
            if (rows > RKNN_MAX_DYNAMIC_SHAPE_NUM) {
                rows = RKNN_MAX_DYNAMIC_SHAPE_NUM;
            }
            ir.dims.resize(static_cast<size_t>(rows) * RKNN_MAX_DIMS);
            for (uint32_t s = 0; s < rows; s++) {
                for (uint32_t d = 0; d < RKNN_MAX_DIMS; d++) {
                    ir.dims[static_cast<size_t>(s) * RKNN_MAX_DIMS + d] =
                            static_cast<int32_t>(r->dyn_range[s][d]);
                }
            }
        }
        free(r);
        break;
    }
    default:
        ret = RKNN_ERR_PARAM_INVALID;
        break;
    }
    res.status = ret;
    *_aidl_return = std::move(res);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::inputsSet(const std::vector<InputBuffer>& inputs,
                                          int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);
    if (!checkCaller() || closed_ || !ctx_) {
        *_aidl_return = RKNN_ERR_CTX_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    if (inputs.empty()) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    std::vector<rknn_input> arr(inputs.size());
    std::vector<void*> maps;
    std::vector<size_t> map_lens;
    maps.reserve(inputs.size());
    map_lens.reserve(inputs.size());
    auto cleanup = [&]() {
        for (size_t i = 0; i < maps.size(); i++) {
            if (maps[i]) {
                munmap(maps[i], map_lens[i]);
            }
        }
    };

    memset(arr.data(), 0, arr.size() * sizeof(rknn_input));
    for (size_t i = 0; i < inputs.size(); i++) {
        const InputBuffer& in = inputs[i];

        if (in.size <= 0 || in.size > static_cast<int64_t>(UINT32_MAX)) {
            cleanup();
            *_aidl_return = RKNN_ERR_INPUT_INVALID;
            return ndk::ScopedAStatus::ok();
        }
        void* map = nullptr;
        size_t len = 0;
        uint8_t* ptr = nullptr;
        if (mapClientFd(in.data.get(), 0, in.size, &map, &len, &ptr) != 0) {
            cleanup();
            *_aidl_return = RKNN_ERR_INPUT_INVALID;
            return ndk::ScopedAStatus::ok();
        }
        maps.push_back(map);
        map_lens.push_back(len);
        arr[i].index = in.index < 0 ? 0 : static_cast<uint32_t>(in.index);
        arr[i].buf = ptr;
        arr[i].size = static_cast<uint32_t>(in.size);
        arr[i].pass_through = in.passThrough ? 1 : 0;
        arr[i].type = static_cast<rknn_tensor_type>(in.type);
        arr[i].fmt = static_cast<rknn_tensor_format>(in.fmt);
    }
    int ret = rknn_inputs_set(ctx_, static_cast<uint32_t>(arr.size()), arr.data());
    cleanup();
    *_aidl_return = ret;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::run(int32_t timeoutMs, RunResult* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);
    RunResult res;

    res.status = RKNN_ERR_CTX_INVALID;
    res.frameId = 0;
    res.durationUs = 0;
    if (!checkCaller() || closed_ || !ctx_) {
        *_aidl_return = res;
        return ndk::ScopedAStatus::ok();
    }
    int ret = syncInputsLocked();
    if (ret != RKNN_SUCC) {
        res.status = ret;
        *_aidl_return = res;
        return ndk::ScopedAStatus::ok();
    }
    rknn_run_extend ext;
    memset(&ext, 0, sizeof(ext));
    ext.timeout_ms = timeoutMs;
    ext.fence_fd = -1;
    ret = rknn_run(ctx_, &ext);
    if (ret == RKNN_SUCC) {
        ret = syncOutputsLocked();
    }
    if (ret == RKNN_SUCC) {
        rknn_perf_run perf;

        memset(&perf, 0, sizeof(perf));
        if (rknn_query(ctx_, RKNN_QUERY_PERF_RUN, &perf, sizeof(perf)) == RKNN_SUCC) {
            res.durationUs = perf.run_duration;
        }
        res.frameId = static_cast<int64_t>(ext.frame_id);
    }
    res.status = ret;
    *_aidl_return = res;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::wait(int64_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    *_aidl_return = 0;
    if (!checkCaller() || closed_ || !ctx_) {
        return ndk::ScopedAStatus::ok();
    }
    rknn_run_extend ext;

    memset(&ext, 0, sizeof(ext));
    if (rknn_wait(ctx_, &ext) == RKNN_SUCC) {
        *_aidl_return = static_cast<int64_t>(ext.frame_id);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::getOutputs(const std::vector<OutputSpec>& specs,
                                           OutputsResult* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);
    OutputsResult res;

    res.status = RKNN_ERR_CTX_INVALID;
    const int memfd = memfd_create("rknn-output", MFD_CLOEXEC);
    if (memfd < 0) {
        LOG(ERROR) << "memfd_create failed: " << strerror(errno);
        return ndk::ScopedAStatus::fromServiceSpecificError(-RKNN_ERR_MALLOC_FAIL);
    }
    res.data = ndk::ScopedFileDescriptor(memfd);
    if (!checkCaller() || closed_ || !ctx_ || specs.empty() ||
        specs.size() > kMaxOutputsPerCall) {
        res.status = specs.empty() || specs.size() > kMaxOutputsPerCall
                             ? RKNN_ERR_PARAM_INVALID
                             : RKNN_ERR_CTX_INVALID;
        *_aidl_return = std::move(res);
        return ndk::ScopedAStatus::ok();
    }
    std::vector<rknn_output> outs(specs.size());
    memset(outs.data(), 0, outs.size() * sizeof(rknn_output));
    for (size_t i = 0; i < specs.size(); i++) {
        outs[i].index = specs[i].index < 0 ? 0 : static_cast<uint32_t>(specs[i].index);
        outs[i].want_float = specs[i].wantFloat ? 1 : 0;
        outs[i].is_prealloc = 0;
    }
    int ret = rknn_outputs_get(ctx_, static_cast<uint32_t>(outs.size()), outs.data(), nullptr);

    std::vector<OutputInfo> infos(specs.size());
    size_t total = 0;
    for (size_t i = 0; i < outs.size(); i++) {
        OutputInfo& inf = infos[i];

        inf.status = 0;
        inf.index = specs[i].index;
        inf.offset = static_cast<int64_t>((total + 63) & ~static_cast<size_t>(63));
        inf.size = outs[i].buf && outs[i].size ? static_cast<int64_t>(outs[i].size) : 0;
        total = static_cast<size_t>(inf.offset) + static_cast<size_t>(inf.size);
    }
    if (total > 0) {
        bool ok = false;
        void* map = MAP_FAILED;

        if (ftruncate(memfd, static_cast<off_t>(total)) == 0) {
            map = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
        }
        if (map != MAP_FAILED) {
            for (size_t i = 0; i < infos.size(); i++) {
                if (infos[i].size > 0) {
                    memcpy(static_cast<uint8_t*>(map) + infos[i].offset, outs[i].buf,
                           static_cast<size_t>(infos[i].size));
                }
            }
            munmap(map, total);
            ok = true;
        }
        if (!ok) {
            if (ret == RKNN_SUCC) {
                ret = RKNN_ERR_FAIL;
            }
            for (auto& inf : infos) {
                inf.offset = 0;
                inf.size = 0;
            }
        }
    }
    rknn_outputs_release(ctx_, static_cast<uint32_t>(outs.size()), outs.data());
    res.status = ret;
    res.outputs = std::move(infos);
    *_aidl_return = std::move(res);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::setCoreMask(int32_t coreMask, int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    if (!checkCaller() || closed_ || !ctx_) {
        *_aidl_return = RKNN_ERR_CTX_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    *_aidl_return = rknn_set_core_mask(ctx_, static_cast<rknn_core_mask>(coreMask));
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::setBatchCoreNum(int32_t coreNum, int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    if (!checkCaller() || closed_ || !ctx_) {
        *_aidl_return = RKNN_ERR_CTX_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    *_aidl_return = rknn_set_batch_core_num(ctx_, coreNum);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::setInputShapes(const std::vector<TensorAttr>& attrs,
                                               int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    if (!checkCaller() || closed_ || !ctx_) {
        *_aidl_return = RKNN_ERR_CTX_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    if (attrs.empty() || attrs.size() > 16) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    std::vector<rknn_tensor_attr> arr(attrs.size());
    for (size_t i = 0; i < attrs.size(); i++) {
        arr[i] = toRknnAttr(attrs[i]);
    }
    *_aidl_return = rknn_set_input_shapes(ctx_, static_cast<uint32_t>(arr.size()), arr.data());
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::setIoMem(const ndk::ScopedFileDescriptor& data, int64_t offset,
                                         int64_t size, const TensorAttr& attr,
                                         int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    *_aidl_return = RKNN_ERR_CTX_INVALID;
    if (!checkCaller() || closed_ || !ctx_) {
        return ndk::ScopedAStatus::ok();
    }
    if (size <= 0 || size > static_cast<int64_t>(UINT32_MAX) ||
        io_.size() >= static_cast<size_t>(kMaxIoBindings)) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    bool is_out = false;
    int idx = -1;
    if (!resolveIoIndex(attr, &is_out, &idx)) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    void* map = nullptr;
    size_t map_len = 0;
    uint8_t* ptr = nullptr;
    if (mapClientFd(data.get(), offset, size, &map, &map_len, &ptr) != 0) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    rknn_tensor_mem* rt_mem = rknn_create_mem(ctx_, static_cast<uint32_t>(size));
    if (!rt_mem) {
        munmap(map, map_len);
        *_aidl_return = RKNN_ERR_MALLOC_FAIL;
        return ndk::ScopedAStatus::ok();
    }
    rknn_tensor_attr a = toRknnAttr(attr);
    int ret = rknn_set_io_mem(ctx_, rt_mem, &a);
    if (ret != RKNN_SUCC) {
        rknn_destroy_mem(ctx_, rt_mem);
        munmap(map, map_len);
        *_aidl_return = ret;
        return ndk::ScopedAStatus::ok();
    }
    for (size_t i = 0; i < io_.size(); i++) {
        if (io_[i].is_out == is_out && io_[i].index == idx) {
            if (io_[i].rt_mem) {
                rknn_destroy_mem(ctx_, io_[i].rt_mem);
            }
            if (io_[i].client_map) {
                munmap(io_[i].client_map, io_[i].map_len);
            }
            io_.erase(io_.begin() + static_cast<long>(i));
            break;
        }
    }
    IoBinding b;

    b.is_out = is_out;
    b.index = idx;
    b.client_map = map;
    b.map_len = map_len;
    b.client_ptr = ptr;
    b.mem_size = static_cast<uint64_t>(size);
    b.rt_mem = rt_mem;
    io_.push_back(b);
    *_aidl_return = RKNN_SUCC;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::setWeightMem(int64_t size, int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    *_aidl_return = RKNN_ERR_CTX_INVALID;
    if (!checkCaller() || closed_ || !ctx_) {
        return ndk::ScopedAStatus::ok();
    }
    if (size <= 0 || size > static_cast<int64_t>(UINT32_MAX)) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    rknn_tensor_mem* mem = rknn_create_mem(ctx_, static_cast<uint32_t>(size));
    if (!mem) {
        *_aidl_return = RKNN_ERR_MALLOC_FAIL;
        return ndk::ScopedAStatus::ok();
    }
    int ret = rknn_set_weight_mem(ctx_, mem);
    if (ret != RKNN_SUCC) {
        rknn_destroy_mem(ctx_, mem);
        *_aidl_return = ret;
        return ndk::ScopedAStatus::ok();
    }
    if (weight_mem_) {
        rknn_destroy_mem(ctx_, weight_mem_);
    }
    weight_mem_ = mem;
    *_aidl_return = RKNN_SUCC;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::setInternalMem(int64_t size, int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    *_aidl_return = RKNN_ERR_CTX_INVALID;
    if (!checkCaller() || closed_ || !ctx_) {
        return ndk::ScopedAStatus::ok();
    }
    if (size <= 0 || size > static_cast<int64_t>(UINT32_MAX)) {
        *_aidl_return = RKNN_ERR_PARAM_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    rknn_tensor_mem* mem = rknn_create_mem(ctx_, static_cast<uint32_t>(size));
    if (!mem) {
        *_aidl_return = RKNN_ERR_MALLOC_FAIL;
        return ndk::ScopedAStatus::ok();
    }
    int ret = rknn_set_internal_mem(ctx_, mem);
    if (ret != RKNN_SUCC) {
        rknn_destroy_mem(ctx_, mem);
        *_aidl_return = ret;
        return ndk::ScopedAStatus::ok();
    }
    if (internal_mem_) {
        rknn_destroy_mem(ctx_, internal_mem_);
    }
    internal_mem_ = mem;
    *_aidl_return = RKNN_SUCC;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::duplicate(std::shared_ptr<IRknnContext>* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    if (!checkCaller() || closed_ || !ctx_) {
        return ndk::ScopedAStatus::fromServiceSpecificError(-RKNN_ERR_CTX_INVALID);
    }
    if (!tracker_->acquire(owner_)) {
        return ndk::ScopedAStatus::fromServiceSpecificError(-RKNN_ERR_FAIL);
    }
    rknn_context out_ctx = 0;
    int ret = rknn_dup_context(&ctx_, &out_ctx);
    if (ret != RKNN_SUCC) {
        tracker_->release(owner_);
        return ndk::ScopedAStatus::fromServiceSpecificError(
                ret < 0 ? -ret : RKNN_ERR_FAIL);
    }
    std::shared_ptr<RknnContext> c =
            ndk::SharedRefBase::make<RknnContext>(out_ctx, owner_, tracker_);
    if (!c) {
        rknn_destroy(out_ctx);
        tracker_->release(owner_);
        return ndk::ScopedAStatus::fromServiceSpecificError(-RKNN_ERR_MALLOC_FAIL);
    }
    *_aidl_return = c;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnContext::close(int32_t* _aidl_return) {
    std::lock_guard<std::mutex> guard(lock_);

    if (!checkCaller()) {
        *_aidl_return = RKNN_ERR_CTX_INVALID;
        return ndk::ScopedAStatus::ok();
    }
    releaseLocked();
    *_aidl_return = RKNN_SUCC;
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::rockchip::rknn
