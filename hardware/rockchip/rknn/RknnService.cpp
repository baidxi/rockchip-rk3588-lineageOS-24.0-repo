/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "RknnService.h"

#include <android-base/logging.h>
#include <android/binder_ibinder.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rknn_api.h"

namespace aidl::rockchip::rknn {

namespace {

constexpr int64_t kMaxModelSize = 1024LL * 1024 * 1024;  // 1 GiB

// Read the model from the client's fd into memory.  size <= 0 means "from
// offset to the end of the file".
int readModelFd(int fd, int64_t offset, int64_t size, std::vector<uint8_t>* out) {
    struct stat st;

    if (fd < 0 || offset < 0 || fstat(fd, &st) != 0) {
        return RKNN_ERR_MODEL_INVALID;
    }
    int64_t total = st.st_size;
    int64_t len = size;
    if (len <= 0) {
        if (total <= offset) {
            return RKNN_ERR_MODEL_INVALID;
        }
        len = total - offset;
    }
    if (len <= 0 || len > kMaxModelSize) {
        return RKNN_ERR_MODEL_INVALID;
    }
    if (total > 0 && offset + len > total) {
        return RKNN_ERR_MODEL_INVALID;
    }
    out->resize(static_cast<size_t>(len));
    size_t got = 0;
    while (got < out->size()) {
        ssize_t n = pread(fd, out->data() + got, out->size() - got,
                          static_cast<off_t>(offset + static_cast<int64_t>(got)));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return RKNN_ERR_MODEL_INVALID;
        }
        got += static_cast<size_t>(n);
    }
    return RKNN_SUCC;
}

// AIDL transaction failures carry the rknn error as a positive service
// specific code (-status on the service side, negated again by the shim).
ndk::ScopedAStatus toStatus(int rknn_ret) {
    int code = rknn_ret < 0 ? -rknn_ret : rknn_ret;
    if (code <= 0) {
        code = -RKNN_ERR_FAIL;
    }
    return ndk::ScopedAStatus::fromServiceSpecificError(code);
}

}  // namespace

RknnService::RknnService() : tracker_(std::make_shared<ContextTracker>()) {}

ndk::ScopedAStatus RknnService::createContext(const ndk::ScopedFileDescriptor& model,
                                              int64_t offset, int64_t size, int32_t flags,
                                              std::shared_ptr<IRknnContext>* _aidl_return) {
    const uid_t uid = AIBinder_getCallingUid();
    std::vector<uint8_t> data;
    int ret = readModelFd(model.get(), offset, size, &data);
    if (ret != RKNN_SUCC) {
        return toStatus(ret);
    }

    rknn_context ctx = 0;
    ret = rknn_init(&ctx, data.data(), static_cast<uint32_t>(data.size()),
                    static_cast<uint32_t>(flags), nullptr);
    if (ret != RKNN_SUCC) {
        LOG(ERROR) << "rknn_init failed: " << ret << " (model " << data.size() << " bytes)";
        return toStatus(ret);
    }
    if (!tracker_->acquire(uid)) {
        LOG(ERROR) << "context limit reached for uid " << uid;
        rknn_destroy(ctx);
        return toStatus(RKNN_ERR_FAIL);
    }
    std::shared_ptr<RknnContext> context =
            ndk::SharedRefBase::make<RknnContext>(ctx, uid, tracker_);
    if (!context) {
        rknn_destroy(ctx);
        tracker_->release(uid);
        return toStatus(RKNN_ERR_MALLOC_FAIL);
    }
    LOG(INFO) << "created context for uid " << uid << " (" << tracker_->total() << " live)";
    *_aidl_return = context;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnService::getVersion(SdkVersion* _aidl_return) {
    _aidl_return->apiVersion = "independent-rknnrt 0.2";
    _aidl_return->drvVersion = "0.9.8";
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus RknnService::getContextCount(int32_t* _aidl_return) {
    *_aidl_return = tracker_->total();
    return ndk::ScopedAStatus::ok();
}

}  // namespace aidl::rockchip::rknn
