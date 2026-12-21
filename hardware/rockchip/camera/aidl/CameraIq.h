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

#include <map>
#include <mutex>
#include <string>

#include "CameraTuning.h"
#include "SensorProfile.h"

namespace aidl::android::hardware::camera::rockchip {

// What a camera runs with: its sensor's calibration and the pipeline's
// parameters, as an IQ file holds them.
//
// An IQ file is text: "key = value" lines, '#' comments, and sections
//   [sensor]      the calibration (SensorProfile)
//   [light.<name>] a light source: rGain, bGain, ccm (9 numbers)
//   [tuning]      the pipeline parameters (CameraTuning keys)
// A file may hold any of them; what it leaves out stays as it was in the
// file (or the defaults) it is applied on top of.
struct CameraIq {
    SensorProfile sensor;
    CameraTuning tuning;
};

// The built-in values of a camera: the stock calibration and the default
// tuning (camera 0 is the OV8858, camera 1 the GC5035).
CameraIq DefaultCameraIq(int camera_id);

// Applies the IQ file |text| on top of |base|.  Unknown sections and keys,
// and values outside their range, are errors.
bool ParseCameraIq(const std::string& text, const CameraIq& base, CameraIq* out,
                   std::string* error);

// |iq| as a complete IQ file (sensor, light sources, tuning), with the
// comment |header| on top.
std::string FormatCameraIq(const CameraIq& iq, const std::string& header);

// Reads an IQ file.  Returns false (and says why in |error|) when it cannot
// be read or parsed.
bool LoadCameraIq(const std::string& path, const CameraIq& base, CameraIq* out,
                  std::string* error);

// The IQ of every camera: the defaults, then the file the product property
// vendor.camera.iq.<id> names (what the board's makefile installs), then the
// live file of vendor.camera.iq.live_dir (default /data/vendor/camera),
// rkcam-live-<id>.conf, which the tuning tools write and the store reloads
// when it changes.  A missing or broken file costs its layer nothing more
// than a log line: the camera runs on the layers below it.
class IqStore {
  public:
    IqStore();
    ~IqStore();
    IqStore(const IqStore&) = delete;
    IqStore& operator=(const IqStore&) = delete;

    static std::string ProductPath(int camera_id);  // "" when the property is not set
    static std::string LiveDir();
    static std::string LivePath(int camera_id);

    // The IQ of camera |camera_id| (reload the live file if it changed).
    CameraIq Get(int camera_id);

  private:
    struct Entry {
        CameraIq iq;
        bool loaded = false;
        long long live_checked_ms = 0;
        long long live_mtime = 0;
        long long live_ino = 0;
        long long live_size = 0;
        bool live_applied = false;
    };
    static void LoadLocked(int camera_id, Entry* entry);

    std::mutex mutex_;
    std::map<int, Entry> entries_;
};

}  // namespace aidl::android::hardware::camera::rockchip
