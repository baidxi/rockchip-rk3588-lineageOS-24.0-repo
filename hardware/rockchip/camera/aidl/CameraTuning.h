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

#include <cstddef>
#include <string>

#include "CameraTuningParams.h"

namespace aidl::android::hardware::camera::rockchip {

// Every knob of the raw pipeline, as one table (CameraTuningParams.h): the
// tuning file, rkcam-tune and the tuning GUI are all generated from it.  The
// members are floats so that one accessor serves them all.
struct CameraTuning {
#define RKCAM_PARAM(member, key, min, max, description) float member;
    CAMERA_TUNING_PARAMS(RKCAM_PARAM)
#undef RKCAM_PARAM
};

struct CameraParamInfo {
    float CameraTuning::*member;
    const char* key;
    float min;
    float max;
    const char* description;
};

// CAMERA_TUNING_PARAMS, in order.
const CameraParamInfo* CameraTuningTable(size_t* count);

// The values a build ships with (CameraTuningDefaults.cpp, written by
// `rkcam-tune solidify`).
CameraTuning DefaultCameraTuning();

// "key = value" lines with '#' comments.  A value of "default" takes the
// default.  Unknown keys and values outside their range are errors.
bool ParseCameraTuning(const std::string& text, CameraTuning* tuning, std::string* error);

// Every parameter as "key = value", with its description above it.
std::string FormatCameraTuning(const CameraTuning& tuning);

}  // namespace aidl::android::hardware::camera::rockchip
