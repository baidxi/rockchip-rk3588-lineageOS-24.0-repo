/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.rknn-service.rockchip"

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <cstdlib>
#include <memory>
#include <string>

#include "RknnService.h"

using aidl::rockchip::rknn::RknnService;

int main() {
    // Inference calls block for milliseconds (tens of ms for large models);
    // several binder threads let other applications and model contexts be
    // served meanwhile.
    ABinderProcess_setThreadPoolMaxThreadCount(8);
    ABinderProcess_startThreadPool();

    std::shared_ptr<RknnService> service = ndk::SharedRefBase::make<RknnService>();
    const std::string instance = std::string() + RknnService::descriptor + "/default";
    binder_status_t status = AServiceManager_addService(service->asBinder().get(),
                                                        instance.c_str());
    if (status != STATUS_OK) {
        LOG(FATAL) << "Failed to register " << instance << ": " << status;
        return EXIT_FAILURE;
    }
    LOG(INFO) << "RKNN HAL service " << instance << " registered";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
