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

#include "CameraTuning.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace aidl::android::hardware::camera::rockchip {

const CameraParamInfo* CameraTuningTable(size_t* count) {
    static const CameraParamInfo kTable[] = {
#define RKCAM_INFO(member, key, min, max, description) \
    {&CameraTuning::member, key, min, max, description},
        CAMERA_TUNING_PARAMS(RKCAM_INFO)
#undef RKCAM_INFO
    };
    *count = sizeof(kTable) / sizeof(kTable[0]);
    return kTable;
}

namespace {

std::string Trim(const std::string& s) {
    size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return std::string();
    }
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(begin, end - begin + 1);
}

}  // namespace

bool ParseCameraTuning(const std::string& text, CameraTuning* tuning, std::string* error) {
    if (tuning == nullptr) {
        return false;
    }
    const CameraTuning defaults = DefaultCameraTuning();
    CameraTuning parsed = *tuning;
    size_t count = 0;
    const CameraParamInfo* table = CameraTuningTable(&count);

    size_t begin = 0;
    int line_number = 0;
    while (begin <= text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        line_number++;
        std::string line = text.substr(begin, end - begin);
        begin = end + 1;

        const size_t comment = line.find('#');
        if (comment != std::string::npos) {
            line = line.substr(0, comment);
        }
        line = Trim(line);
        if (line.empty()) {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            if (error != nullptr) {
                *error = "line " + std::to_string(line_number) + ": expected key = value";
            }
            return false;
        }
        const std::string key = Trim(line.substr(0, eq));
        const std::string value = Trim(line.substr(eq + 1));
        const CameraParamInfo* info = nullptr;
        for (size_t i = 0; i < count; i++) {
            if (key == table[i].key) {
                info = &table[i];
                break;
            }
        }
        if (info == nullptr) {
            if (error != nullptr) {
                *error = "line " + std::to_string(line_number) + ": unknown parameter \"" + key + "\"";
            }
            return false;
        }
        float v = defaults.*(info->member);
        if (value != "default") {
            char* stop = nullptr;
            v = strtof(value.c_str(), &stop);
            if (stop == nullptr || *stop != '\0' || !std::isfinite(v)) {
                if (error != nullptr) {
                    *error = "line " + std::to_string(line_number) + ": \"" + value +
                             "\" is not a number";
                }
                return false;
            }
            if (v < info->min || v > info->max) {
                if (error != nullptr) {
                    *error = "line " + std::to_string(line_number) + ": " + key + " = " + value +
                             " is outside [" + std::to_string(info->min) + ", " +
                             std::to_string(info->max) + "]";
                }
                return false;
            }
        }
        parsed.*(info->member) = v;
    }
    *tuning = parsed;
    return true;
}

std::string FormatCameraTuning(const CameraTuning& tuning) {
    size_t count = 0;
    const CameraParamInfo* table = CameraTuningTable(&count);
    char line[160];
    std::string out;
    for (size_t i = 0; i < count; i++) {
        snprintf(line, sizeof(line), "# %s\n%s = %.6g\n\n", table[i].description, table[i].key,
                 static_cast<double>(tuning.*(table[i].member)));
        out += line;
    }
    return out;
}

}  // namespace aidl::android::hardware::camera::rockchip
