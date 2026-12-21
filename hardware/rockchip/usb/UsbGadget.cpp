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

#include "UsbGadget.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/strings.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <unistd.h>

namespace aidl::android::hardware::usb::gadget {

using ::android::base::ReadFileToString;
using ::android::base::Trim;
using ::android::base::WriteStringToFile;

namespace {

// AOSP's configfs helper library, on /config/usb_gadget/g1. Its paths are
// macros (PULLUP_PATH, CONFIG_PATH, OS_DESC_PATH).
namespace cfg = ::android::hardware::usb::gadget;

constexpr int64_t kNone = static_cast<int64_t>(GadgetFunction::NONE);
constexpr int64_t kAdb = static_cast<int64_t>(GadgetFunction::ADB);
constexpr int64_t kMtp = static_cast<int64_t>(GadgetFunction::MTP);
constexpr int64_t kPtp = static_cast<int64_t>(GadgetFunction::PTP);
constexpr int64_t kMidi = static_cast<int64_t>(GadgetFunction::MIDI);
constexpr int64_t kRndis = static_cast<int64_t>(GadgetFunction::RNDIS);
constexpr int64_t kNcm = static_cast<int64_t>(GadgetFunction::NCM);
constexpr int64_t kUvc = static_cast<int64_t>(GadgetFunction::UVC);

// Mainline has no configfs function behind these: accessory and audio_source
// were dropped upstream.  ctrl (userspace AOAP, 1 << 8, only named in the v2
// definition) would need a FunctionFS instance this tree does not set up.
constexpr int64_t kUnsupported = static_cast<int64_t>(GadgetFunction::ACCESSORY) |
                                 static_cast<int64_t>(GadgetFunction::AUDIO_SOURCE) | (1 << 8);

constexpr char kUvcEnabledProp[] = "ro.usb.uvc.enabled";

// Android's vendor id, so the hosts' adb and MTP rules match the gadget.
constexpr char kVendorId[] = "0x18d1";
constexpr char kConfigStringPath[] = CONFIG_PATH "strings/0x409/configuration";

// One product id and configuration string per supported composition.
struct Composition {
    int64_t functions;
    const char* pid;
    const char* name;
};

constexpr Composition kCompositions[] = {
        {kAdb, "0x4ee7", "adb"},
        {kMtp, "0x4ee1", "mtp"},
        {kMtp | kAdb, "0x4ee2", "mtp_adb"},
        {kPtp, "0x4ee3", "ptp"},
        {kPtp | kAdb, "0x4ee4", "ptp_adb"},
        {kMidi, "0x4ee8", "midi"},
        {kMidi | kAdb, "0x4ee9", "midi_adb"},
        {kRndis, "0x4ee5", "rndis"},
        {kRndis | kAdb, "0x4ee6", "rndis_adb"},
        {kNcm, "0x4eeb", "ncm"},
        {kNcm | kAdb, "0x4eec", "ncm_adb"},
        {kUvc, "0x4eed", "uvc"},
        {kUvc | kAdb, "0x4eee", "uvc_adb"},
};

const Composition* findComposition(int64_t functions) {
    for (const auto& composition : kCompositions) {
        if (composition.functions == functions) return &composition;
    }
    return nullptr;
}

void reportCurrentFunctions(const std::shared_ptr<IUsbGadgetCallback>& callback, int64_t functions,
                            Status status, int64_t transactionId) {
    if (callback == nullptr) return;

    const ScopedAStatus ret =
            callback->setCurrentUsbFunctionsCb(functions, status, transactionId);
    if (!ret.isOk()) {
        ALOGE("setCurrentUsbFunctionsCb failed: %s", ret.getDescription().c_str());
    }
}

}  // namespace

UsbGadget::UsbGadget(const std::string& udc) : mUdc(udc), mMonitorFfs(mUdc.c_str()) {
    if (access(CONFIG_PATH, R_OK) != 0) {
        ALOGE("%s is missing; check init.rk30board.usb.rc", CONFIG_PATH);
    }
}

Status UsbGadget::tearDownGadget() {
    if (mMonitorFfs.isMonitorRunning()) mMonitorFfs.reset();

    const cfg::Status status = cfg::resetGadget();
    remove(OS_DESC_PATH);  // only there after a FunctionFS composition

    return status == cfg::Status::SUCCESS ? Status::SUCCESS : Status::ERROR;
}

void UsbGadget::setupFunctions(int64_t functions, const std::shared_ptr<IUsbGadgetCallback>& callback,
                               int64_t timeoutMs, int64_t transactionId) {
    const Composition* composition = findComposition(functions);
    if (composition == nullptr || (functions & kUnsupported) != 0 ||
        ((functions & kUvc) != 0 && !::android::base::GetBoolProperty(kUvcEnabledProp, false))) {
        ALOGE("no composition for functions 0x%llx", static_cast<unsigned long long>(functions));
        reportCurrentFunctions(callback, functions, Status::CONFIGURATION_NOT_SUPPORTED,
                               transactionId);
        return;
    }

    // adb goes last, as on every other Android gadget, so the plain
    // functions keep the lowest interface numbers.
    bool ffsEnabled = false;
    int count = 0;
    if (cfg::addGenericAndroidFunctions(&mMonitorFfs, static_cast<uint64_t>(functions),
                                        &ffsEnabled, &count) != cfg::Status::SUCCESS) {
        reportCurrentFunctions(callback, functions, Status::ERROR, transactionId);
        return;
    }
    if ((functions & kUvc) != 0) {
        if (cfg::linkFunction("uvc.0", count++) != 0) {
            reportCurrentFunctions(callback, functions, Status::ERROR, transactionId);
            return;
        }
    }
    if ((functions & kAdb) != 0) {
        ffsEnabled = true;
        if (cfg::addAdb(&mMonitorFfs, &count) != cfg::Status::SUCCESS) {
            reportCurrentFunctions(callback, functions, Status::ERROR, transactionId);
            return;
        }
    }

    // Microsoft OS descriptors (Windows picks its MTP driver from them).
    if (ffsEnabled && symlink(CONFIG_PATH, OS_DESC_PATH) != 0) {
        ALOGE("cannot symlink %s -> %s: %s", OS_DESC_PATH, CONFIG_PATH, strerror(errno));
        reportCurrentFunctions(callback, functions, Status::ERROR, transactionId);
        return;
    }

    if (cfg::setVidPid(kVendorId, composition->pid) != cfg::Status::SUCCESS ||
        !WriteStringToFile(composition->name, kConfigStringPath)) {
        reportCurrentFunctions(callback, functions, Status::ERROR, transactionId);
        return;
    }

    if (!ffsEnabled) {
        mCurrentUsbFunctionsApplied = WriteStringToFile(mUdc, PULLUP_PATH);
        reportCurrentFunctions(callback, functions,
                               mCurrentUsbFunctionsApplied ? Status::SUCCESS : Status::ERROR,
                               transactionId);
        return;
    }

    // The monitor thread pulls the gadget up once the endpoints are there
    // and does it again whenever their owner restarts.
    mMonitorFfs.registerFunctionsAppliedCallback(
            [](bool functionsApplied, void* payload) {
                static_cast<UsbGadget*>(payload)->mCurrentUsbFunctionsApplied = functionsApplied;
            },
            this);
    mMonitorFfs.startMonitor();

    const bool pulledUp = mMonitorFfs.waitForPullUp(static_cast<int>(timeoutMs));
    reportCurrentFunctions(callback, functions, pulledUp ? Status::SUCCESS : Status::ERROR,
                           transactionId);
}

ScopedAStatus UsbGadget::setCurrentUsbFunctions(
        int64_t in_functions, const std::shared_ptr<IUsbGadgetCallback>& in_callback,
        int64_t in_timeoutMs, int64_t in_transactionId) {
    std::lock_guard<std::mutex> lock(mLock);

    mCurrentUsbFunctions = in_functions;
    mCurrentUsbFunctionsApplied = false;

    // Pull down first: configfs refuses changes to a bound gadget and the
    // host needs to see the disconnect.
    const Status tornDown = tearDownGadget();
    usleep(cfg::kDisconnectWaitUs);

    if (in_functions != kNone) {
        if (tornDown == Status::SUCCESS) {
            setupFunctions(in_functions, in_callback, in_timeoutMs, in_transactionId);
        } else {
            reportCurrentFunctions(in_callback, in_functions, tornDown, in_transactionId);
        }
        return ScopedAStatus::ok();
    }

    mCurrentUsbFunctionsApplied = tornDown == Status::SUCCESS;
    reportCurrentFunctions(in_callback, in_functions, tornDown, in_transactionId);
    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::getCurrentUsbFunctions(
        const std::shared_ptr<IUsbGadgetCallback>& in_callback, int64_t in_transactionId) {
    if (in_callback == nullptr) {
        return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }

    const ScopedAStatus ret = in_callback->getCurrentUsbFunctionsCb(
            mCurrentUsbFunctions,
            mCurrentUsbFunctionsApplied ? Status::FUNCTIONS_APPLIED
                                         : Status::FUNCTIONS_NOT_APPLIED,
            in_transactionId);
    if (!ret.isOk()) {
        ALOGE("getCurrentUsbFunctionsCb failed: %s", ret.getDescription().c_str());
    }

    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::getUsbSpeed(const std::shared_ptr<IUsbGadgetCallback>& in_callback,
                                     int64_t in_transactionId) {
    if (in_callback == nullptr) {
        return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }

    UsbSpeed speed = UsbSpeed::UNKNOWN;
    std::string currentSpeed;
    if (ReadFileToString("/sys/class/udc/" + mUdc + "/current_speed", &currentSpeed)) {
        currentSpeed = Trim(currentSpeed);
        if (currentSpeed == "low-speed") {
            speed = UsbSpeed::LOWSPEED;
        } else if (currentSpeed == "full-speed") {
            speed = UsbSpeed::FULLSPEED;
        } else if (currentSpeed == "high-speed") {
            speed = UsbSpeed::HIGHSPEED;
        } else if (currentSpeed == "super-speed") {
            speed = UsbSpeed::SUPERSPEED;
        } else if (currentSpeed == "super-speed-plus") {
            speed = UsbSpeed::SUPERSPEED_10Gb;
        }
    } else {
        ALOGE("cannot read the speed of %s", mUdc.c_str());
    }

    const ScopedAStatus ret = in_callback->getUsbSpeedCb(speed, in_transactionId);
    if (!ret.isOk()) {
        ALOGE("getUsbSpeedCb failed: %s", ret.getDescription().c_str());
    }

    return ScopedAStatus::ok();
}

ScopedAStatus UsbGadget::reset(const std::shared_ptr<IUsbGadgetCallback>& in_callback,
                               int64_t in_transactionId) {
    Status status = Status::ERROR;
    {
        std::lock_guard<std::mutex> lock(mLock);

        // Disconnect, then connect again with the functions still linked.
        // The monitor keeps pulling the gadget up on its own if the
        // FunctionFS endpoints are not there yet.
        if (WriteStringToFile("none", PULLUP_PATH)) {
            usleep(cfg::kDisconnectWaitUs);
            if (!mCurrentUsbFunctionsApplied || WriteStringToFile(mUdc, PULLUP_PATH)) {
                status = Status::SUCCESS;
            }
        }
    }

    if (in_callback == nullptr) {
        return ScopedAStatus::fromExceptionCode(EX_NULL_POINTER);
    }
    const ScopedAStatus ret = in_callback->resetCb(status, in_transactionId);
    if (!ret.isOk()) {
        ALOGE("resetCb failed: %s", ret.getDescription().c_str());
    }

    return ScopedAStatus::ok();
}

}  // namespace aidl::android::hardware::usb::gadget
