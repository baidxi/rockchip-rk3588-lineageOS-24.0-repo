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

#include <cstdint>

namespace aidl::android::hardware::camera::rockchip {

// The V4L2 controls of a capture node.
class V4l2Controls {
  public:
    virtual ~V4l2Controls() = default;
    // The control's value and, when asked for, its range.  False when the
    // node has no such control.
    virtual bool QueryControl(uint32_t id, int64_t* value, int64_t* minimum = nullptr,
                              int64_t* maximum = nullptr) = 0;
    virtual bool SetControl(uint32_t id, int64_t value) = 0;
    // An array control's elements (U16, U32, INT32); false when the node has
    // no such array of |count| elements.
    virtual bool GetControlArray(uint32_t id, int64_t* values, uint32_t count) {
        (void)id;
        (void)values;
        (void)count;
        return false;
    }
    virtual bool SetControlArray(uint32_t id, const int64_t* values, uint32_t count) {
        (void)id;
        (void)values;
        (void)count;
        return false;
    }
};

}  // namespace aidl::android::hardware::camera::rockchip
