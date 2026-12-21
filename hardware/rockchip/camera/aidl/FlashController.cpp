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

#include "FlashController.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <log/log.h>

namespace aidl::android::hardware::camera::rockchip {

namespace {

std::string ReadFirstLine(const std::string& path) {
    char buffer[32] = {};
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::string();
    }
    ssize_t n = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (n <= 0) {
        return std::string();
    }
    buffer[n] = '\0';
    char* newline = strchr(buffer, '\n');
    if (newline != nullptr) {
        *newline = '\0';
    }
    return std::string(buffer);
}

}  // namespace

FlashController::FlashController(const std::string& name)
    : path_("/sys/class/leds/" + name + "/brightness"),
      max_brightness_path_("/sys/class/leds/" + name + "/max_brightness"),
      on_value_("1") {
    int fd = open(path_.c_str(), O_WRONLY | O_CLOEXEC);
    present_ = fd >= 0;
    if (fd >= 0) {
        close(fd);
    }
    if (present_) {
        const std::string max = ReadFirstLine(max_brightness_path_);
        if (!max.empty() && max != "1") {
            on_value_ = max;
        }
    } else {
        ALOGW("camera: flash LED %s is not available", path_.c_str());
    }
}

bool FlashController::IsTorchOn() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return torch_on_;
}

bool FlashController::Set(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!present_) {
        return false;
    }
    int fd = open(path_.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        present_ = false;
        ALOGE("camera: cannot open %s: %s", path_.c_str(), strerror(errno));
        return false;
    }
    const std::string& value = on ? on_value_ : std::string("0");
    const ssize_t n = write(fd, value.c_str(), value.size());
    close(fd);
    if (n != static_cast<ssize_t>(value.size())) {
        ALOGE("camera: cannot write %s to %s: %s", value.c_str(), path_.c_str(),
              strerror(errno));
        return false;
    }
    return true;
}

bool FlashController::SetTorch(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!present_) {
        return false;
    }
    int fd = open(path_.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("camera: cannot open %s: %s", path_.c_str(), strerror(errno));
        return false;
    }
    const std::string value = on ? on_value_ : std::string("0");
    const ssize_t n = write(fd, value.c_str(), value.size());
    close(fd);
    if (n != static_cast<ssize_t>(value.size())) {
        ALOGE("camera: cannot write %s to %s: %s", value.c_str(), path_.c_str(),
              strerror(errno));
        return false;
    }
    torch_on_ = on;
    return true;
}

}  // namespace aidl::android::hardware::camera::rockchip
