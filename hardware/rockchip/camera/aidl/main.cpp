/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <cstdlib>
#include <memory>
#include <string>

#include <android-base/logging.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include "CameraProvider.h"

using aidl::android::hardware::camera::rockchip::CameraProvider;

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);

    std::shared_ptr<CameraProvider> provider = ndk::SharedRefBase::make<CameraProvider>();
    const std::string instance =
            std::string(CameraProvider::descriptor) + "/internal/0";
    binder_status_t status = AServiceManager_addService(provider->asBinder().get(),
                                                        instance.c_str());
    if (status != STATUS_OK) {
        LOG(FATAL) << "Failed to register " << instance << ": " << status;
        return EXIT_FAILURE;
    }
    LOG(INFO) << "Camera provider " << instance << " registered";

    ABinderProcess_joinThreadPool();
    return EXIT_FAILURE;  // should not reach
}
