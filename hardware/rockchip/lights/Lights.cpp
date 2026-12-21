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

#define LOG_TAG "android.hardware.lights-service.rockchip"

#include "Lights.h"

#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

namespace aidl::android::hardware::light::impl::rockchip {

namespace {

constexpr const char* kBacklightClassPath = "/sys/class/backlight";
constexpr const char* kPreferredBacklight = "backlight";

// The framework passes the panel brightness in the RGB channels of
// HwLightState::color: LightsService::LightImpl::setBrightness() replicates the
// 0..255 brightness into R, G and B.  A user brightness level can be applied
// through the alpha channel, so scale the channels by it first and then take
// the luminance, as the other Android lights HALs do.
uint8_t ColorToBrightness(uint32_t color) {
    const uint8_t alpha = (color >> 24) & 0xFF;
    uint32_t red = (color >> 16) & 0xFF;
    uint32_t green = (color >> 8) & 0xFF;
    uint32_t blue = color & 0xFF;

    if (alpha > 0 && alpha < 0xFF) {
        red = red * alpha / 0xFF;
        green = green * alpha / 0xFF;
        blue = blue * alpha / 0xFF;
    }

    return (77 * red + 150 * green + 29 * blue) >> 8;
}

}  // namespace

Lights::Lights() : backlight_(FindBacklight()) {
    if (!backlight_) {
        LOG(ERROR) << "No backlight device found under " << kBacklightClassPath;
        return;
    }

    LOG(INFO) << "Using backlight " << backlight_.name << " (max brightness "
              << backlight_.max_brightness << ") at " << backlight_.brightness_path;
    lights_.push_back(HwLight{
            .id = static_cast<int32_t>(LightType::BACKLIGHT),
            .ordinal = 0,
            .type = LightType::BACKLIGHT,
    });
}

Lights::Backlight Lights::FindBacklight() {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(kBacklightClassPath), closedir);
    if (!dir) {
        PLOG(ERROR) << "Cannot open " << kBacklightClassPath;
        return {};
    }

    std::vector<std::string> names;
    while (dirent* entry = readdir(dir.get())) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        names.emplace_back(entry->d_name);
    }
    std::sort(names.begin(), names.end());

    // The device tree names its pwm-backlight node "backlight"; prefer that
    // one if the board has more than one backlight.
    auto preferred = std::find(names.begin(), names.end(), kPreferredBacklight);
    if (preferred != names.end() && preferred != names.begin()) {
        std::rotate(names.begin(), preferred, preferred + 1);
    }

    for (const auto& name : names) {
        const std::string base = std::string(kBacklightClassPath) + "/" + name + "/";
        const std::string brightness_path = base + "brightness";

        std::string contents;
        uint32_t max_brightness = 0;
        if (access(brightness_path.c_str(), F_OK) != 0 ||
            !::android::base::ReadFileToString(base + "max_brightness", &contents) ||
            !::android::base::ParseUint(::android::base::Trim(contents), &max_brightness) ||
            max_brightness == 0) {
            continue;
        }

        Backlight result;
        result.name = name;
        result.brightness_path = brightness_path;
        result.max_brightness = max_brightness;
        return result;
    }

    return {};
}

bool Lights::SetBrightness(uint8_t brightness) {
    if (!backlight_) {
        return false;
    }

    const uint32_t value = brightness * backlight_.max_brightness / 0xFF;
    if (!::android::base::WriteStringToFile(std::to_string(value),
                                            backlight_.brightness_path)) {
        PLOG(ERROR) << "Failed to set brightness to " << value << " at "
                    << backlight_.brightness_path;
        return false;
    }

    last_brightness_ = value;
    return true;
}

ndk::ScopedAStatus Lights::setLightState(int32_t id, const HwLightState& state) {
    if (id != static_cast<int32_t>(LightType::BACKLIGHT) || !backlight_) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    if (!SetBrightness(ColorToBrightness(static_cast<uint32_t>(state.color)))) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Lights::getLights(std::vector<HwLight>* _aidl_return) {
    *_aidl_return = lights_;
    return ndk::ScopedAStatus::ok();
}

binder_status_t Lights::dump(int fd, const char** /*args*/, uint32_t /*numArgs*/) {
    dprintf(fd, "Lights AIDL (Rockchip):\n");
    if (backlight_) {
        dprintf(fd, "  backlight: %s, max brightness %u, last brightness %u\n",
                backlight_.brightness_path.c_str(), backlight_.max_brightness,
                last_brightness_);
    } else {
        dprintf(fd, "  no backlight device\n");
    }
    return STATUS_OK;
}

}  // namespace aidl::android::hardware::light::impl::rockchip
