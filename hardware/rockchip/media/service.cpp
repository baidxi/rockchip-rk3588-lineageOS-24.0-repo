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

#define LOG_TAG "android.hardware.media.c2-service.rockchip"
// #define LOG_NDEBUG 0

#include <C2Component.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <codec2/aidl/ComponentStore.h>
#include <log/log.h>
// The helper of libavservices_minijail, not minijail's own header of the name.
#include <minijail.h>

#include <csignal>
#include <string>

#include "RockchipComponentStore.h"

namespace {

// The on-device path of the prebuilt_etc module
// "android.hardware.media.c2-default-seccomp_policy".
constexpr char kSeccompPolicyPath[] =
        "/vendor/etc/seccomp_policy/android.hardware.media.c2-default-seccomp_policy";

}  // namespace

int main(int /* argc */, char** /* argv */) {
    ALOGD("Service starting...");

    signal(SIGPIPE, SIG_IGN);
    android::SetUpMinijail(kSeccompPolicyPath, /* additional_policy_path= */ "");

    ABinderProcess_setThreadPoolMaxThreadCount(16);
    ABinderProcess_startThreadPool();

    using namespace ::aidl::android::hardware::media::c2;
    std::shared_ptr<IComponentStore> store = ::ndk::SharedRefBase::make<utils::ComponentStore>(
            android::hardware::rockchip::media::RockchipComponentStore::Create());
    if (store == nullptr) {
        ALOGE("Cannot create the component store.");
        return 1;
    }

    const std::string serviceName = std::string(IComponentStore::descriptor) + "/default";
    binder_exception_t status =
            AServiceManager_addService(store->asBinder().get(), serviceName.c_str());
    if (status != EX_NONE) {
        ALOGE("Cannot register the component store as \"%s\" (status %d)", serviceName.c_str(),
              static_cast<int>(status));
        return 1;
    }
    ALOGD("Component store registered as \"%s\"", serviceName.c_str());

    ABinderProcess_joinThreadPool();
    return 0;
}
