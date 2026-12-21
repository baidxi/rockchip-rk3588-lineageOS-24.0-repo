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

#define LOG_TAG "camera-rockchip-iq"

#include "CameraIq.h"

#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <android-base/file.h>
#include <cutils/properties.h>
#include <log/log.h>

namespace aidl::android::hardware::camera::rockchip {

namespace {

constexpr const char* kProductPropertyPrefix = "vendor.camera.iq.";
constexpr const char* kLiveDirProperty = "vendor.camera.iq.live_dir";
constexpr const char* kDefaultLiveDir = "/data/vendor/camera";
constexpr long long kLiveCheckMs = 200;

std::string Trim(const std::string& s) {
    size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return std::string();
    }
    return s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
}

struct Section {
    std::string name;
    std::string body;
};

// The [sections] of an IQ file and their settings; |error| gets the line of
// the first line that is not a comment, a section header or "key = value".
bool SplitSections(const std::string& text, std::vector<Section>* sections, std::string* error) {
    size_t begin = 0;
    int line_number = 0;
    while (begin <= text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(begin, end - begin);
        begin = end + 1;
        line_number++;
        const size_t comment = line.find('#');
        if (comment != std::string::npos) {
            line.resize(comment);
        }
        line = Trim(line);
        if (line.empty()) {
            continue;
        }
        if (line[0] == '[') {
            if (line.back() != ']' || Trim(line.substr(1, line.size() - 2)).empty()) {
                if (error != nullptr) {
                    *error = "line " + std::to_string(line_number) + ": bad section header";
                }
                return false;
            }
            sections->push_back({Trim(line.substr(1, line.size() - 2)), std::string()});
            continue;
        }
        if (sections->empty() || line.find('=') == std::string::npos) {
            if (error != nullptr) {
                *error = "line " + std::to_string(line_number) +
                         ": expected [section] or key = value";
            }
            return false;
        }
        sections->back().body += line + "\n";
    }
    return true;
}

// Calls fn(key, value, line number) for every setting of a section body.
template <typename Fn>
bool ForEachSetting(const std::string& body, Fn fn) {
    size_t begin = 0;
    int line_number = 0;
    while (begin < body.size()) {
        size_t end = body.find('\n', begin);
        if (end == std::string::npos) {
            end = body.size();
        }
        std::string line = body.substr(begin, end - begin);
        begin = end + 1;
        line_number++;
        if (line.empty()) {
            continue;
        }
        const size_t eq = line.find('=');
        if (!fn(Trim(line.substr(0, eq)), Trim(line.substr(eq + 1)), line_number)) {
            return false;
        }
    }
    return true;
}

bool ParseNumber(const std::string& value, float* out) {
    char* stop = nullptr;
    const float v = strtof(value.c_str(), &stop);
    if (stop == nullptr || *stop != '\0' || !std::isfinite(v)) {
        return false;
    }
    *out = v;
    return true;
}

bool ParseNumberList(const std::string& value, std::vector<float>* out) {
    out->clear();
    size_t begin = 0;
    while (true) {
        size_t end = value.find(',', begin);
        const std::string item = Trim(value.substr(begin, end == std::string::npos
                                                                 ? std::string::npos
                                                                 : end - begin));
        if (!item.empty()) {
            float v;
            if (!ParseNumber(item, &v)) {
                return false;
            }
            out->push_back(v);
        }
        if (end == std::string::npos) {
            return true;
        }
        begin = end + 1;
    }
}

bool ParseSensorSection(const std::string& body, SensorProfile* profile, std::string* error) {
    return ForEachSetting(body, [&](const std::string& key, const std::string& value, int line) {
        const auto fail = [&](const char* why) {
            if (error != nullptr) {
                *error = "line " + std::to_string(line) + ": " + key + ": " + why;
            }
            return false;
        };
        float v;
        if (key == "name") {
            profile->name = value;
        } else if (key == "blackLevel" || key == "whiteLevel" || key == "analogMin" ||
                   key == "analogMax" || key == "analogUnitsPerX" || key == "readNoise" ||
                   key == "shotNoise" || key == "fixedExposureLines" || key == "fixedAnalogGain" ||
                   key == "lineTimeUs") {
            if (!ParseNumber(value, &v)) {
                return fail("not a number");
            }
            if (key == "blackLevel") {
                if (v < 0 || v > 1023) {
                    return fail("outside [0, 1023]");
                }
                profile->black_level = static_cast<int>(std::lround(v));
            } else if (key == "whiteLevel") {
                if (v <= 0 || v > 4096) {
                    return fail("outside (0, 4096]");
                }
                profile->white_level = v;
            } else if (key == "analogMin") {
                profile->analog_min = v;
            } else if (key == "analogMax") {
                profile->analog_max = v;
            } else if (key == "analogUnitsPerX") {
                profile->analog_units_per_x = v;
            } else if (key == "readNoise") {
                profile->read_noise = v;
            } else if (key == "shotNoise") {
                profile->shot_noise = v;
            } else if (key == "fixedExposureLines") {
                profile->fixed_exposure_lines = v;
            } else if (key == "fixedAnalogGain") {
                profile->fixed_analog_gain = v;
            } else {
                profile->line_time_us = v;
            }
        } else if (key == "analogSteps") {
            if (!ParseNumberList(value, &profile->analog_steps)) {
                return fail("not a list of numbers");
            }
        } else {
            return fail("unknown key");
        }
        return true;
    });
}

bool ParseLightSection(const std::string& name, const std::string& body, LightSource* source,
                       std::string* error) {
    *source = LightSource();
    source->name = name;
    bool have_ccm = false;
    const bool ok = ForEachSetting(body, [&](const std::string& key, const std::string& value,
                                             int line) {
        if (key == "rGain" || key == "bGain") {
            float v;
            if (!ParseNumber(value, &v) || v <= 0.0f) {
                if (error != nullptr) {
                    *error = "line " + std::to_string(line) + ": " + key + ": not a positive number";
                }
                return false;
            }
            (key == "rGain" ? source->r_gain : source->b_gain) = v;
            return true;
        }
        if (key == "ccm") {
            std::vector<float> matrix;
            if (!ParseNumberList(value, &matrix) || matrix.size() != 9) {
                if (error != nullptr) {
                    *error = "line " + std::to_string(line) + ": ccm: expected 9 numbers";
                }
                return false;
            }
            for (int i = 0; i < 9; i++) {
                source->ccm[i] = matrix[i];
            }
            have_ccm = true;
            return true;
        }
        if (error != nullptr) {
            *error = "line " + std::to_string(line) + ": unknown key \"" + key + "\"";
        }
        return false;
    });
    return ok && have_ccm;
}

std::string Number(float v) {
    char out[32];
    snprintf(out, sizeof(out), "%.7g", static_cast<double>(v));
    return out;
}

long long NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

}  // namespace

CameraIq DefaultCameraIq(int camera_id) {
    CameraIq iq;
    iq.sensor = DefaultSensorProfile(camera_id);
    iq.tuning = DefaultCameraTuning();
    return iq;
}

bool ParseCameraIq(const std::string& text, const CameraIq& base, CameraIq* out,
                   std::string* error) {
    if (out == nullptr) {
        return false;
    }
    std::vector<Section> sections;
    if (!SplitSections(text, &sections, error)) {
        return false;
    }
    CameraIq iq = base;
    std::vector<LightSource> lights;
    for (const Section& section : sections) {
        if (section.name == "sensor") {
            if (!ParseSensorSection(section.body, &iq.sensor, error)) {
                return false;
            }
        } else if (section.name.rfind("light.", 0) == 0) {
            LightSource source;
            if (!ParseLightSection(section.name.substr(6), section.body, &source, error)) {
                return false;
            }
            lights.push_back(source);
        } else if (section.name == "tuning") {
            if (!ParseCameraTuning(section.body, &iq.tuning, error)) {
                return false;
            }
        } else {
            if (error != nullptr) {
                *error = "unknown section [" + section.name + "]";
            }
            return false;
        }
    }
    // A file that names light sources replaces the list.
    if (!lights.empty()) {
        iq.sensor.light_sources = lights;
    }
    if (iq.sensor.analog_max < iq.sensor.analog_min || iq.sensor.analog_min <= 0.0f) {
        if (error != nullptr) {
            *error = "the analog gain range is empty";
        }
        return false;
    }
    *out = iq;
    return true;
}

std::string FormatCameraIq(const CameraIq& iq, const std::string& header) {
    const SensorProfile& s = iq.sensor;
    std::string out;
    if (!header.empty()) {
        for (size_t begin = 0; begin < header.size();) {
            size_t end = header.find('\n', begin);
            if (end == std::string::npos) {
                end = header.size();
            }
            out += "# " + header.substr(begin, end - begin) + "\n";
            begin = end + 1;
        }
    }
    out += "[sensor]\n";
    out += "name = " + s.name + "\n";
    out += "blackLevel = " + std::to_string(s.black_level) + "\n";
    out += "whiteLevel = " + Number(s.white_level) + "\n";
    out += "analogMin = " + Number(s.analog_min) + "\n";
    out += "analogMax = " + Number(s.analog_max) + "\n";
    out += "analogUnitsPerX = " + Number(s.analog_units_per_x) + "\n";
    out += "analogSteps =";
    for (float step : s.analog_steps) {
        out += " " + Number(step) + ",";
    }
    if (!s.analog_steps.empty()) {
        out.pop_back();
    }
    out += "\n";
    out += "readNoise = " + Number(s.read_noise) + "\n";
    out += "shotNoise = " + Number(s.shot_noise) + "\n";
    out += "fixedExposureLines = " + Number(s.fixed_exposure_lines) + "\n";
    out += "fixedAnalogGain = " + Number(s.fixed_analog_gain) + "\n";
    out += "lineTimeUs = " + Number(s.line_time_us) + "\n\n";
    for (const LightSource& light : s.light_sources) {
        out += "[light." + light.name + "]\n";
        out += "rGain = " + Number(light.r_gain) + "\n";
        out += "bGain = " + Number(light.b_gain) + "\n";
        out += "ccm =";
        for (float value : light.ccm) {
            out += " " + Number(value) + ",";
        }
        out.pop_back();
        out += "\n\n";
    }
    out += "[tuning]\n";
    out += FormatCameraTuning(iq.tuning);
    return out;
}

bool LoadCameraIq(const std::string& path, const CameraIq& base, CameraIq* out,
                  std::string* error) {
    std::string text;
    if (!::android::base::ReadFileToString(path, &text)) {
        if (error != nullptr) {
            *error = "cannot read " + path;
        }
        return false;
    }
    if (!ParseCameraIq(text, base, out, error)) {
        if (error != nullptr) {
            *error = path + ": " + *error;
        }
        return false;
    }
    return true;
}

std::string IqStore::ProductPath(int camera_id) {
    char value[PROPERTY_VALUE_MAX] = {};
    property_get((kProductPropertyPrefix + std::to_string(camera_id)).c_str(), value, "");
    return Trim(value);
}

std::string IqStore::LiveDir() {
    char value[PROPERTY_VALUE_MAX] = {};
    property_get(kLiveDirProperty, value, kDefaultLiveDir);
    std::string dir = Trim(value);
    while (dir.size() > 1 && dir.back() == '/') {
        dir.pop_back();
    }
    return dir.empty() ? std::string(kDefaultLiveDir) : dir;
}

std::string IqStore::LivePath(int camera_id) {
    return LiveDir() + "/rkcam-live-" + std::to_string(camera_id) + ".conf";
}

IqStore::IqStore() = default;

IqStore::~IqStore() = default;

void IqStore::LoadLocked(int camera_id, Entry* entry) {
    CameraIq iq = DefaultCameraIq(camera_id);
    const std::string product = ProductPath(camera_id);
    if (!product.empty()) {
        CameraIq from_file;
        std::string error;
        if (LoadCameraIq(product, iq, &from_file, &error)) {
            ALOGI("camera %d: IQ file %s", camera_id, product.c_str());
            iq = from_file;
        } else {
            ALOGW("camera %d: %s: using the built-in calibration", camera_id, error.c_str());
        }
    } else {
        ALOGI("camera %d: no vendor.camera.iq.%d: using the built-in calibration", camera_id,
              camera_id);
    }
    const std::string live = LivePath(camera_id);
    struct stat st;
    entry->live_applied = false;
    if (stat(live.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        entry->live_mtime = static_cast<long long>(st.st_mtime);
        entry->live_ino = static_cast<long long>(st.st_ino);
        entry->live_size = static_cast<long long>(st.st_size);
        CameraIq with_live;
        std::string error;
        if (LoadCameraIq(live, iq, &with_live, &error)) {
            ALOGI("camera %d: live tuning %s", camera_id, live.c_str());
            iq = with_live;
            entry->live_applied = true;
        } else {
            ALOGW("camera %d: %s: keeping the previous parameters", camera_id, error.c_str());
            entry->live_applied = true;  // not retried until the file changes
        }
    } else {
        entry->live_mtime = entry->live_ino = entry->live_size = 0;
    }
    entry->iq = iq;
    entry->loaded = true;
}

CameraIq IqStore::Get(int camera_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    Entry& entry = entries_[camera_id];
    const long long now = NowMs();
    if (!entry.loaded) {
        LoadLocked(camera_id, &entry);
    } else if (now - entry.live_checked_ms >= kLiveCheckMs) {
        entry.live_checked_ms = now;
        struct stat st;
        const std::string live = LivePath(camera_id);
        const bool exists = stat(live.c_str(), &st) == 0 && S_ISREG(st.st_mode);
        const bool changed =
                exists ? (static_cast<long long>(st.st_mtime) != entry.live_mtime ||
                          static_cast<long long>(st.st_ino) != entry.live_ino ||
                          static_cast<long long>(st.st_size) != entry.live_size)
                       : entry.live_applied;
        if (changed) {
            LoadLocked(camera_id, &entry);
        }
    }
    return entry.iq;
}

}  // namespace aidl::android::hardware::camera::rockchip
