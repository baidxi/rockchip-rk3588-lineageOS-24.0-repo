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

#pragma once

#include <UsbGadgetCommon.h>  // libusbconfigfs-2
#include <aidl/android/hardware/usb/gadget/BnUsbGadget.h>
#include <aidl/android/hardware/usb/gadget/GadgetFunction.h>
#include <aidl/android/hardware/usb/gadget/Status.h>
#include <aidl/android/hardware/usb/gadget/UsbSpeed.h>

#include <atomic>
#include <mutex>
#include <string>

namespace aidl::android::hardware::usb::gadget {

using ::ndk::ScopedAStatus;

// IUsbGadget on the mainline configfs gadget (/config/usb_gadget/g1,
// configs/b.1).
//
// adb, mtp and ptp are FunctionFS instances: their endpoints only appear
// once adbd or the MTP server has written its descriptors, so MonitorFfs
// watches /dev/usb-ffs/<instance>/ and pulls the gadget up when they are
// there. midi, rndis, ncm and uvc are plain configfs functions and are linked
// and pulled up right away (uvc still waits for adb in uvc_adb). Mainline has
// no accessory or audio_source gadget function, such requests get
// CONFIGURATION_NOT_SUPPORTED. UVC also needs ro.usb.uvc.enabled.
//
// init creates the gadget tree and the function instances and mounts
// FunctionFS (init.rk30board.usb.rc); the HAL only links functions, sets
// ids and writes UDC. sys.usb.controller names the UDC.
class UsbGadget : public BnUsbGadget {
  public:
    explicit UsbGadget(const std::string& udc);

    ScopedAStatus setCurrentUsbFunctions(int64_t in_functions,
                                         const std::shared_ptr<IUsbGadgetCallback>& in_callback,
                                         int64_t in_timeoutMs,
                                         int64_t in_transactionId) override;
    ScopedAStatus getCurrentUsbFunctions(const std::shared_ptr<IUsbGadgetCallback>& in_callback,
                                         int64_t in_transactionId) override;
    ScopedAStatus getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& in_callback,
                              int64_t in_transactionId) override;
    ScopedAStatus reset(const std::shared_ptr<IUsbGadgetCallback>& in_callback,
                        int64_t in_transactionId) override;

  private:
    // Stops the monitor, pulls the gadget down and unlinks the functions.
    Status tearDownGadget();
    // Links the functions of a composition and pulls the gadget up, either
    // right away or once the FunctionFS endpoints are present. Reports the
    // outcome to the callback if there is one.
    void setupFunctions(int64_t functions, const std::shared_ptr<IUsbGadgetCallback>& callback,
                        int64_t timeoutMs, int64_t transactionId);

    // Declared before mMonitorFfs, which keeps a pointer into it.
    const std::string mUdc;
    ::android::hardware::usb::gadget::MonitorFfs mMonitorFfs;

    std::mutex mLock;  // serialises setCurrentUsbFunctions() against reset()
    int64_t mCurrentUsbFunctions = 0;
    std::atomic<bool> mCurrentUsbFunctionsApplied{false};
};

}  // namespace aidl::android::hardware::usb::gadget
