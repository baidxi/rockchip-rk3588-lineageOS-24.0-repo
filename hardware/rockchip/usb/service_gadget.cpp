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

#define LOG_TAG "android.hardware.usb.gadget-service.rockchip"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <dirent.h>
#include <memory>
#include <string>

#include "UsbGadget.h"

using aidl::android::hardware::usb::gadget::UsbGadget;

namespace {

// init exports the first entry of /sys/class/udc as sys.usb.controller. The
// controller may probe after init looked (deferred probe, role switch), so
// take the same entry from the directory when the property is still empty.
std::string getUdc() {
    const std::string udc = android::base::GetProperty("sys.usb.controller", "");
    if (!udc.empty()) return udc;

    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir("/sys/class/udc"), closedir);
    if (!dir) return "";

    while (const dirent* entry = readdir(dir.get())) {
        if (entry->d_name[0] == '.') continue;
        return entry->d_name;
    }
    return "";
}

}  // namespace

int main() {
    const std::string udc = getUdc();
    if (udc.empty()) {
        ALOGE("no USB device controller in /sys/class/udc");
        return 1;  // init restarts the service
    }

    ABinderProcess_setThreadPoolMaxThreadCount(0);
    std::shared_ptr<UsbGadget> gadget = ndk::SharedRefBase::make<UsbGadget>(udc);

    const std::string instance = std::string() + UsbGadget::descriptor + "/default";
    binder_status_t status = AServiceManager_addService(gadget->asBinder().get(), instance.c_str());
    CHECK(status == STATUS_OK);

    ALOGI("USB gadget HAL ready on %s", udc.c_str());
    ABinderProcess_joinThreadPool();
    return -1;  // Should never be reached
}
