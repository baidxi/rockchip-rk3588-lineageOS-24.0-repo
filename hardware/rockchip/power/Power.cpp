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

#include "Power.h"

#include <android-base/logging.h>
#include <android/binder_enums.h>

namespace aidl::android::hardware::power::impl::rockchip {

namespace {

using ndk::ScopedAStatus;

// Parts of the frequency range of a domain.
constexpr Request kAny{};             // the whole range
constexpr Request kLowest{0, 0};      // the lowest frequency only
constexpr Request kUpToThird{0, 1.0 / 3};
constexpr Request kUpToHalf{0, 0.5};
constexpr Request kUpToTwoThirds{0, 2.0 / 3};
constexpr Request kMiddle{0.5, 0.5};  // one frequency in the middle
constexpr Request kFromHalf{0.5, 1};
constexpr Request kHighest{1, 1};

// What a mode asks of the CPU and of the GPU while it is active.  INTERACTIVE
// is listed in the state it acts in: the device no longer being interactive.
// Launches, rotations and game loading last shortly: the CPU runs as fast as
// it can meanwhile.
struct Policy {
    Request cpu;
    Request gpu;
};

constexpr Policy kNotInteractive{kUpToThird, kLowest};
constexpr Policy kDisplayInactive{kUpToThird, kLowest};
constexpr Policy kDeviceIdle{kLowest, kLowest};
constexpr Policy kLowPower{kUpToHalf, kUpToHalf};
constexpr Policy kSustained{kUpToTwoThirds, kUpToTwoThirds};
constexpr Policy kFixed{kMiddle, kMiddle};
constexpr Policy kBoosted{kHighest, kAny};

// The policy behind a mode, nullptr for a mode the HAL does nothing for.
const Policy* policyFor(Mode type) {
    switch (type) {
        case Mode::INTERACTIVE:
            return &kNotInteractive;
        case Mode::DISPLAY_INACTIVE:
            return &kDisplayInactive;
        case Mode::DEVICE_IDLE:
            return &kDeviceIdle;
        case Mode::LOW_POWER:
            return &kLowPower;
        case Mode::SUSTAINED_PERFORMANCE:
            return &kSustained;
        case Mode::FIXED_PERFORMANCE:
            return &kFixed;
        case Mode::LAUNCH:
        case Mode::GAME_LOADING:
        case Mode::DISPLAY_CHANGE:
            return &kBoosted;
        default:
            return nullptr;
    }
}

bool narrows(const Request& request) {
    return request.min > 0 || request.max < 1;
}

// How long the CPU stays above half its range after an interaction the
// framework did not give a duration for.
constexpr auto kInteractionBoost = std::chrono::milliseconds(1000);

}  // namespace

Power::Power() : mBoostThread(&Power::interactionBoostLoop, this) {}

Power::~Power() {
    {
        std::lock_guard<std::mutex> lock(mBoostLock);
        mStopped = true;
    }
    mBoostCondition.notify_all();
    mBoostThread.join();
}

ScopedAStatus Power::setMode(Mode type, bool enabled) {
    // INTERACTIVE acts when the device stops being interactive.
    const bool active = type == Mode::INTERACTIVE ? !enabled : enabled;
    const Policy* policy = policyFor(type);
    if (policy == nullptr) {
        return ScopedAStatus::ok();
    }
    mPlatform.init();

    const int source = Platform::kModeSourceBase + static_cast<int>(type);
    mPlatform.setRequest(source, DomainKind::CPU, active ? policy->cpu : Request{});
    mPlatform.setRequest(source, DomainKind::GPU, active ? policy->gpu : Request{});
    LOG(INFO) << toString(type) << ": " << (active ? "active" : "inactive");
    return ScopedAStatus::ok();
}

ScopedAStatus Power::isModeSupported(Mode type, bool* _aidl_return) {
    const Policy* policy = policyFor(type);
    mPlatform.init();
    // A mode can only be honoured on the domains its policy narrows.
    *_aidl_return =
            policy != nullptr &&
            (!narrows(policy->cpu) || mPlatform.has(DomainKind::CPU)) &&
            (!narrows(policy->gpu) || mPlatform.has(DomainKind::GPU));
    return ScopedAStatus::ok();
}

ScopedAStatus Power::setBoost(Boost type, int32_t durationMs) {
    if (type != Boost::INTERACTION) {
        return ScopedAStatus::ok();
    }
    mPlatform.init();

    if (durationMs < 0) {
        // A negative duration cancels the boost.
        std::lock_guard<std::mutex> lock(mBoostLock);
        mBoostActive = false;
        mPlatform.setRequest(Platform::kBoostSource, DomainKind::CPU, Request{});
        return ScopedAStatus::ok();
    }

    // The framework passes 0 when it does not know how long the interaction
    // is going to last.
    const auto duration = durationMs > 0 ? std::chrono::milliseconds(durationMs)
                                         : kInteractionBoost;
    {
        std::lock_guard<std::mutex> lock(mBoostLock);
        mBoostActive = true;
        mBoostEnd = std::max(mBoostEnd, std::chrono::steady_clock::now() + duration);
    }
    mPlatform.setRequest(Platform::kBoostSource, DomainKind::CPU, kFromHalf);
    mBoostCondition.notify_all();
    return ScopedAStatus::ok();
}

ScopedAStatus Power::isBoostSupported(Boost type, bool* _aidl_return) {
    mPlatform.init();
    *_aidl_return = type == Boost::INTERACTION && mPlatform.has(DomainKind::CPU);
    return ScopedAStatus::ok();
}

// Hint sessions are not implemented: the framework drops them when the HAL
// has no preferred rate for them.
ScopedAStatus Power::createHintSession(int32_t, int32_t, const std::vector<int32_t>&, int64_t,
                                       std::shared_ptr<IPowerHintSession>* _aidl_return) {
    *_aidl_return = nullptr;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Power::createHintSessionWithConfig(
        int32_t tgid, int32_t uid, const std::vector<int32_t>& threadIds, int64_t durationNanos,
        SessionTag, SessionConfig* config, std::shared_ptr<IPowerHintSession>* _aidl_return) {
    *config = SessionConfig{};
    return createHintSession(tgid, uid, threadIds, durationNanos, _aidl_return);
}

ScopedAStatus Power::getHintSessionPreferredRate(int64_t* outNanoseconds) {
    *outNanoseconds = -1;
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Power::getSessionChannel(int32_t, int32_t, ChannelConfig* _aidl_return) {
    *_aidl_return = ChannelConfig{};
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Power::closeSessionChannel(int32_t, int32_t) {
    return ScopedAStatus::ok();
}

ScopedAStatus Power::getSupportInfo(SupportInfo* _aidl_return) {
    int64_t modes = 0;
    int64_t boosts = 0;
    for (Mode mode : ndk::enum_range<Mode>()) {
        bool supported;
        isModeSupported(mode, &supported);
        if (supported) {
            modes |= 1LL << static_cast<int>(mode);
        }
    }
    for (Boost boost : ndk::enum_range<Boost>()) {
        bool supported;
        isBoostSupported(boost, &supported);
        if (supported) {
            boosts |= 1LL << static_cast<int>(boost);
        }
    }

    SupportInfo info;
    info.usesSessions = false;
    info.modes = modes;
    info.boosts = boosts;
    info.sessionHints = 0;
    info.sessionModes = 0;
    info.sessionTags = 0;
    info.compositionData.isSupported = false;
    info.headroom.isCpuSupported = false;
    info.headroom.isGpuSupported = false;
    *_aidl_return = info;
    return ScopedAStatus::ok();
}

ScopedAStatus Power::getCpuHeadroom(const CpuHeadroomParams&, CpuHeadroomResult*) {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Power::getGpuHeadroom(const GpuHeadroomParams&, GpuHeadroomResult*) {
    return ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ScopedAStatus Power::sendCompositionData(const std::vector<CompositionData>&) {
    return ScopedAStatus::ok();
}

ScopedAStatus Power::sendCompositionUpdate(const CompositionUpdate&) {
    return ScopedAStatus::ok();
}

void Power::interactionBoostLoop() {
    std::unique_lock<std::mutex> lock(mBoostLock);
    while (true) {
        mBoostCondition.wait(lock, [&] { return mBoostActive || mStopped; });
        if (mStopped) {
            return;
        }
        mBoostCondition.wait_until(lock, mBoostEnd);
        // Woken early: the boost may have been extended or cancelled.
        if (!mBoostActive || std::chrono::steady_clock::now() < mBoostEnd) {
            continue;
        }
        mBoostActive = false;
        lock.unlock();
        mPlatform.setRequest(Platform::kBoostSource, DomainKind::CPU, Request{});
        lock.lock();
    }
}

}  // namespace aidl::android::hardware::power::impl::rockchip
