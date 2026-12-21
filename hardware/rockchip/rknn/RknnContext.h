/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/rockchip/rknn/BnRknnContext.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

#include "rknn_api.h"

namespace aidl::rockchip::rknn {

// Tracks live model contexts per calling uid and in total, so that one
// application cannot exhaust the NPU memory (the model workspace is allocated
// per context) and the service can report how many models are loaded.
class ContextTracker {
  public:
    bool acquire(uid_t uid);
    void release(uid_t uid);
    int total() const;

  private:
    mutable std::mutex lock_;
    std::map<uid_t, int> per_uid_;
    int total_ = 0;
};

// One loaded rknn_context.  The object is returned by IRknn.createContext()
// and is owned by the client's binder reference (destroyed when the client
// releases it or dies, and explicitly by close()).
class RknnContext : public BnRknnContext {
  public:
    RknnContext(rknn_context ctx, uid_t owner, std::shared_ptr<ContextTracker> tracker);
    ~RknnContext() override;

    ndk::ScopedAStatus query(int32_t queryCmd, int32_t index,
                             QueryResult* _aidl_return) override;
    ndk::ScopedAStatus inputsSet(const std::vector<InputBuffer>& inputs,
                                 int32_t* _aidl_return) override;
    ndk::ScopedAStatus run(int32_t timeoutMs, RunResult* _aidl_return) override;
    ndk::ScopedAStatus wait(int64_t* _aidl_return) override;
    ndk::ScopedAStatus getOutputs(const std::vector<OutputSpec>& specs,
                                  OutputsResult* _aidl_return) override;
    ndk::ScopedAStatus setCoreMask(int32_t coreMask, int32_t* _aidl_return) override;
    ndk::ScopedAStatus setBatchCoreNum(int32_t coreNum, int32_t* _aidl_return) override;
    ndk::ScopedAStatus setInputShapes(const std::vector<TensorAttr>& attrs,
                                      int32_t* _aidl_return) override;
    ndk::ScopedAStatus setIoMem(const ndk::ScopedFileDescriptor& data, int64_t offset,
                                int64_t size, const TensorAttr& attr,
                                int32_t* _aidl_return) override;
    ndk::ScopedAStatus setWeightMem(int64_t size, int32_t* _aidl_return) override;
    ndk::ScopedAStatus setInternalMem(int64_t size, int32_t* _aidl_return) override;
    ndk::ScopedAStatus duplicate(std::shared_ptr<IRknnContext>* _aidl_return) override;
    ndk::ScopedAStatus close(int32_t* _aidl_return) override;

  private:
    // rknn_set_io_mem binding: client memory (an fd we map) synchronized with
    // a HAL-side NPU memory around every run.
    struct IoBinding {
        bool is_out = false;
        int index = -1;
        void* client_map = nullptr;
        size_t map_len = 0;
        uint8_t* client_ptr = nullptr;
        uint64_t mem_size = 0;
        rknn_tensor_mem* rt_mem = nullptr;
    };

    bool checkCaller() const;
    bool resolveIoIndex(const TensorAttr& attr, bool* is_out, int* index) const;
    int syncInputsLocked();
    int syncOutputsLocked();
    void releaseLocked();

    rknn_context ctx_ = 0;
    uid_t owner_ = 0;
    std::shared_ptr<ContextTracker> tracker_;
    std::mutex lock_;
    bool closed_ = false;
    std::vector<IoBinding> io_;
    rknn_tensor_mem* weight_mem_ = nullptr;
    rknn_tensor_mem* internal_mem_ = nullptr;
};

}  // namespace aidl::rockchip::rknn
