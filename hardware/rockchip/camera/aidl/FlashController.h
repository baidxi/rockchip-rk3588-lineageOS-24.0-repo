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

#include <mutex>
#include <string>

namespace aidl::android::hardware::camera::rockchip {

// The back camera flash LED (GPIO3_C1 on this board) is exposed by the kernel
// as a gpio-leds class device; torch and capture flash are driven through its
// brightness attribute.
class FlashController {
  public:
    explicit FlashController(const std::string& name = "camera-flash");

    bool Present() const { return present_; }
    bool IsTorchOn() const;

    // Sets the LED brightness on/off.
    bool Set(bool on);

    // Torch state helpers; |SetTorch| also remembers the state so capture
    // flash does not switch the torch off.
    bool SetTorch(bool on);

  private:
    std::string path_;
    std::string max_brightness_path_;
    std::string on_value_;
    bool present_ = false;
    bool torch_on_ = false;
    mutable std::mutex mutex_;
};

}  // namespace aidl::android::hardware::camera::rockchip
