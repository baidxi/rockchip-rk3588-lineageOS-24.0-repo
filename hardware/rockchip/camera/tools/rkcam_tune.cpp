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

// rkcam-tune: the tuning of the camera pipeline from the command line (on
// the board, as root).  The parameters are those of CameraTuningParams.h.
//
//   rkcam-tune list [--camera N]                 key, range, default and value of every parameter
//   rkcam-tune get KEY [--camera N]              the value of one
//   rkcam-tune set KEY=VALUE... [--camera N]     changes the live file; the HAL reloads it at once
//   rkcam-tune reset [--camera N]                removes the live file: back to the installed IQ
//   rkcam-tune export FILE [--camera N] [--defaults]   writes a complete IQ file
//   rkcam-tune import FILE [--camera N]          FILE becomes the live file
//   rkcam-tune status [--camera N]               the 3A state the HAL reports
//
// The order of things: `list` shows what the camera runs with (the IQ file
// vendor.camera.iq.N names, or the built-in defaults, and the live file on
// top); `set` tunes; `export` makes the IQ file to install on the board
// (the GUI's "solidify" copies it into the device tree and the makefile).

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <map>
#include <string>
#include <vector>

#include <android-base/file.h>
#include <cutils/properties.h>

#include "CameraIq.h"

using aidl::android::hardware::camera::rockchip::CameraIq;
using aidl::android::hardware::camera::rockchip::CameraParamInfo;
using aidl::android::hardware::camera::rockchip::CameraTuning;
using aidl::android::hardware::camera::rockchip::DefaultCameraIq;
using aidl::android::hardware::camera::rockchip::FormatCameraIq;
using aidl::android::hardware::camera::rockchip::IqStore;
using aidl::android::hardware::camera::rockchip::LoadCameraIq;
using aidl::android::hardware::camera::rockchip::ParseCameraIq;

namespace {

int Usage() {
    fprintf(stderr,
            "usage: rkcam-tune list|get KEY|set KEY=VALUE...|reset|export FILE|import FILE|status\n"
            "                     [--camera N] [--defaults]\n");
    return 2;
}

std::string Trim(const std::string& s) {
    const size_t begin = s.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return std::string();
    }
    return s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
}

// The settings of the [tuning] section of a file, by key.
std::map<std::string, std::string> TuningSettings(const std::string& text) {
    std::map<std::string, std::string> settings;
    bool in_tuning = false;
    size_t begin = 0;
    while (begin < text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::string line = text.substr(begin, end - begin);
        begin = end + 1;
        const size_t comment = line.find('#');
        if (comment != std::string::npos) {
            line.resize(comment);
        }
        line = Trim(line);
        if (line.empty()) {
            continue;
        }
        if (line[0] == '[') {
            in_tuning = line == "[tuning]";
            continue;
        }
        if (!in_tuning) {
            continue;
        }
        const size_t eq = line.find('=');
        if (eq != std::string::npos) {
            settings[Trim(line.substr(0, eq))] = Trim(line.substr(eq + 1));
        }
    }
    return settings;
}

// Writes the live file so that the HAL never sees half of it.
bool WriteLive(int camera, const std::string& text, std::string* error) {
    const std::string path = IqStore::LivePath(camera);
    const std::string temporary = path + ".new";
    if (!::android::base::WriteStringToFile(text, temporary)) {
        *error = "cannot write " + temporary;
        return false;
    }
    if (rename(temporary.c_str(), path.c_str()) != 0) {
        *error = "cannot rename " + temporary;
        unlink(temporary.c_str());
        return false;
    }
    return true;
}

std::string LiveText(int camera, const std::map<std::string, std::string>& settings) {
    std::string out = "# Live tuning of camera " + std::to_string(camera) +
                      ", written by rkcam-tune.  The camera HAL reloads it when it\n"
                      "# changes; it comes on top of the IQ file the board installs.  "
                      "\"rkcam-tune reset\"\n# removes it, \"rkcam-tune export\" makes an IQ "
                      "file of what the camera runs with.\n[tuning]\n";
    size_t count = 0;
    const CameraParamInfo* table =
            aidl::android::hardware::camera::rockchip::CameraTuningTable(&count);
    const CameraTuning defaults =
            aidl::android::hardware::camera::rockchip::DefaultCameraTuning();
    for (size_t i = 0; i < count; i++) {
        const auto it = settings.find(table[i].key);
        if (it == settings.end()) {
            continue;
        }
        // A value that is the built-in default needs no line.
        char value[32];
        snprintf(value, sizeof(value), "%.6g", static_cast<double>(defaults.*(table[i].member)));
        if (it->second == value) {
            continue;
        }
        out += std::string("# ") + table[i].description + "\n" + it->first + " = " + it->second +
               "\n\n";
    }
    return out;
}

int List(int camera) {
    size_t count = 0;
    const CameraParamInfo* table =
            aidl::android::hardware::camera::rockchip::CameraTuningTable(&count);
    const CameraIq effective = IqStore().Get(camera);
    const CameraTuning defaults =
            aidl::android::hardware::camera::rockchip::DefaultCameraTuning();
    const std::string product = IqStore::ProductPath(camera);
    printf("# camera %d (%s), IQ file: %s\n", camera, effective.sensor.name.c_str(),
           product.empty() ? "none, the built-in defaults" : product.c_str());
    printf("#%-15s %-10s %-10s %-10s %-10s %s\n", "key", "min", "max", "default", "value",
           "description");
    for (size_t i = 0; i < count; i++) {
        printf("%-16s %-10.6g %-10.6g %-10.6g %-10.6g %s\n", table[i].key,
               static_cast<double>(table[i].min), static_cast<double>(table[i].max),
               static_cast<double>(defaults.*(table[i].member)),
               static_cast<double>(effective.tuning.*(table[i].member)), table[i].description);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    int camera = 0;
    bool defaults = false;
    std::vector<std::string> args;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--camera") && i + 1 < argc) {
            camera = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--defaults")) {
            defaults = true;
        } else {
            args.push_back(argv[i]);
        }
    }
    if (args.empty() || camera < 0 || camera > 9) {
        return Usage();
    }
    const std::string& command = args[0];
    std::string error;

    if (command == "list") {
        return List(camera);
    }
    if (command == "get" && args.size() == 2) {
        size_t count = 0;
        const CameraParamInfo* table =
                aidl::android::hardware::camera::rockchip::CameraTuningTable(&count);
        const CameraTuning tuning = IqStore().Get(camera).tuning;
        for (size_t i = 0; i < count; i++) {
            if (args[1] == table[i].key) {
                printf("%.6g\n", static_cast<double>(tuning.*(table[i].member)));
                return 0;
            }
        }
        fprintf(stderr, "rkcam-tune: unknown parameter %s\n", args[1].c_str());
        return 1;
    }
    if (command == "set" && args.size() >= 2) {
        std::string text;
        if (!::android::base::ReadFileToString(IqStore::LivePath(camera), &text)) {
            text.clear();
        }
        std::map<std::string, std::string> settings = TuningSettings(text);
        size_t count = 0;
        const CameraParamInfo* table =
                aidl::android::hardware::camera::rockchip::CameraTuningTable(&count);
        for (size_t a = 1; a < args.size(); a++) {
            const size_t eq = args[a].find('=');
            if (eq == std::string::npos) {
                fprintf(stderr, "rkcam-tune: %s is not KEY=VALUE\n", args[a].c_str());
                return 1;
            }
            const std::string key = Trim(args[a].substr(0, eq));
            const std::string value = Trim(args[a].substr(eq + 1));
            bool known = false;
            for (size_t i = 0; i < count; i++) {
                if (key == table[i].key) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                fprintf(stderr, "rkcam-tune: unknown parameter %s\n", key.c_str());
                return 1;
            }
            settings[key] = value;
        }
        // What the camera would run with must parse.
        CameraIq base = DefaultCameraIq(camera);
        std::string product_error;
        if (!IqStore::ProductPath(camera).empty()) {
            LoadCameraIq(IqStore::ProductPath(camera), base, &base, &product_error);
        }
        CameraIq check = base;
        if (!ParseCameraIq(LiveText(camera, settings), base, &check, &error)) {
            fprintf(stderr, "rkcam-tune: %s\n", error.c_str());
            return 1;
        }
        if (!WriteLive(camera, LiveText(camera, settings), &error)) {
            fprintf(stderr, "rkcam-tune: %s\n", error.c_str());
            return 1;
        }
        return 0;
    }
    if (command == "reset") {
        if (unlink(IqStore::LivePath(camera).c_str()) != 0 && errno != ENOENT) {
            fprintf(stderr, "rkcam-tune: cannot remove %s: %s\n", IqStore::LivePath(camera).c_str(),
                    strerror(errno));
            return 1;
        }
        return 0;
    }
    if (command == "export" && args.size() == 2) {
        const CameraIq iq = defaults ? DefaultCameraIq(camera) : IqStore().Get(camera);
        const std::string header =
                "IQ file of camera " + std::to_string(camera) + " (" + iq.sensor.name +
                "), written by rkcam-tune.  The board's makefile names it in "
                "vendor.camera.iq." + std::to_string(camera) + "; without it the camera "
                "runs on the built-in defaults, which are the stock calibration and the "
                "default tuning.";
        if (!::android::base::WriteStringToFile(FormatCameraIq(iq, header), args[1])) {
            fprintf(stderr, "rkcam-tune: cannot write %s\n", args[1].c_str());
            return 1;
        }
        return 0;
    }
    if (command == "import" && args.size() == 2) {
        std::string text;
        if (!::android::base::ReadFileToString(args[1], &text)) {
            fprintf(stderr, "rkcam-tune: cannot read %s\n", args[1].c_str());
            return 1;
        }
        // It must make a working camera on top of the installed IQ file.
        CameraIq base = DefaultCameraIq(camera);
        if (!IqStore::ProductPath(camera).empty()) {
            LoadCameraIq(IqStore::ProductPath(camera), base, &base, &error);
        }
        CameraIq check;
        if (!ParseCameraIq(text, base, &check, &error)) {
            fprintf(stderr, "rkcam-tune: %s: %s\n", args[1].c_str(), error.c_str());
            return 1;
        }
        // The live file carries the tuning; the calibration comes from the installed file.
        if (!WriteLive(camera, LiveText(camera, TuningSettings(text)), &error)) {
            fprintf(stderr, "rkcam-tune: %s\n", error.c_str());
            return 1;
        }
        return 0;
    }
    if (command == "status") {
        std::string text;
        if (!::android::base::ReadFileToString(
                    IqStore::LiveDir() + "/rkcam-status-" + std::to_string(camera) + ".txt",
                    &text)) {
            fprintf(stderr, "rkcam-tune: camera %d is not streaming\n", camera);
            return 1;
        }
        fputs(text.c_str(), stdout);
        return 0;
    }
    return Usage();
}
