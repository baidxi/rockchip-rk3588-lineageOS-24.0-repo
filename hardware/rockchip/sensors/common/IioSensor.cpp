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

#include "rockchip/sensors/IioSensor.h"

#include <dirent.h>
#include <unistd.h>

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

namespace rockchip::sensors {

namespace {

constexpr const char* kIioDevicesPath = "/sys/bus/iio/devices";
constexpr const char* kIioDevicePrefix = "iio:device";

constexpr const char* kMpu6500Device = "mpu6500";
constexpr const char* kMma7660Device = "mma7660";
constexpr const char* kAk8963Device = "ak8963";
constexpr const char* kEm30918Device = "em30918";

constexpr std::array<const char*, 3> kAxisNames = {"x", "y", "z"};

// The IIO scale of a magnetometer is in gauss; Android reports µT.
constexpr float kGaussToMicroTesla = 100.0f;

const char* ChannelPrefix(IioChannelKind kind) {
    switch (kind) {
        case IioChannelKind::kAccelerometer:
            return "in_accel_";
        case IioChannelKind::kGyroscope:
            return "in_anglvel_";
        case IioChannelKind::kMagneticField:
            return "in_magn_";
        case IioChannelKind::kLight:
            return "in_illuminance_";
    }
    return "";
}

// Illuminance is a single value, the other channels have three axes.
size_t AxisCount(IioChannelKind kind) {
    return kind == IioChannelKind::kLight ? 1 : 3;
}

float UnitFactor(IioChannelKind kind) {
    return kind == IioChannelKind::kMagneticField ? kGaussToMicroTesla : 1.0f;
}

// Name of the raw attribute of an axis; a scalar channel has one without
// the axis name.
std::string RawAttribute(IioChannelKind kind, size_t axis) {
    const std::string prefix = ChannelPrefix(kind);
    return AxisCount(kind) == 1 ? prefix + "raw" : prefix + kAxisNames[axis] + "_raw";
}

bool ReadAttribute(const std::string& path, std::string* value) {
    if (!::android::base::ReadFileToString(path, value)) {
        return false;
    }
    *value = ::android::base::Trim(*value);
    return !value->empty();
}

// Whether an IIO device is the chip |device_name| (mpu6500, ak8963, ...): its
// "name" attribute, or else one of the compatible strings the kernel lists in
// the "uevent" file of the device, without the vendor prefix.  A driver may
// name the IIO device after the bus address when the chip comes from the
// device tree (ak8975 does).
bool IsDevice(const std::string& device_path, const std::string& device_name) {
    std::string name;
    if (ReadAttribute(device_path + "/name", &name) && name == device_name) {
        return true;
    }

    std::string uevent;
    if (!ReadAttribute(device_path + "/uevent", &uevent)) {
        return false;
    }

    // One "KEY=value" per line; the compatible strings are OF_COMPATIBLE_<n>.
    size_t start = 0;
    while (start < uevent.size()) {
        size_t end = uevent.find('\n', start);
        if (end == std::string::npos) {
            end = uevent.size();
        }
        const std::string line = uevent.substr(start, end - start);
        start = end + 1;

        static constexpr char kCompatiblePrefix[] = "OF_COMPATIBLE_";
        const size_t equals = line.find('=');
        if (equals == std::string::npos ||
            line.compare(0, std::strlen(kCompatiblePrefix), kCompatiblePrefix) != 0) {
            continue;
        }

        std::string compatible = line.substr(equals + 1);
        const size_t comma = compatible.find(',');
        if (comma != std::string::npos) {
            compatible.erase(0, comma + 1);
        }
        if (compatible == device_name) {
            return true;
        }
    }

    return false;
}

float ReadScaleFile(const std::string& path, const std::string& device_path) {
    std::string contents;
    if (ReadAttribute(path, &contents)) {
        char* end = nullptr;
        errno = 0;
        const float value = std::strtof(contents.c_str(), &end);
        if (errno == 0 && end != contents.c_str() && *end == '\0' && value > 0.0f) {
            return value;
        }
        LOG(WARNING) << "Ignoring invalid scale '" << contents << "' in " << path;
    }

    // Every driver in this kernel exposes a scale attribute, so this is
    // only a fallback for an unexpected driver change; keep the raw counts.
    LOG(WARNING) << "No scale " << path << " of " << device_path;
    return 1.0f;
}

float ReadAxisScale(const std::string& device_path, IioChannelKind kind, size_t axis) {
    const std::string prefix = ChannelPrefix(kind);
    std::string path = device_path + "/" + prefix + "scale";

    // A driver may give every axis its own scale (in_magn_x_scale).
    if (AxisCount(kind) == 3) {
        const std::string axis_scale = device_path + "/" + prefix + kAxisNames[axis] + "_scale";
        if (access(axis_scale.c_str(), R_OK) == 0) {
            path = axis_scale;
        }
    }

    return ReadScaleFile(path, device_path);
}

}  // namespace

IioChannel::IioChannel(std::string device_path, std::string device_name, IioChannelKind kind,
                       const std::array<float, 3>& scale)
    : device_path_(std::move(device_path)),
      device_name_(std::move(device_name)),
      kind_(kind),
      scale_(scale) {
    const float unit = UnitFactor(kind);
    for (auto& value : scale_) {
        value *= unit;
    }
}

std::unique_ptr<IioChannel> IioChannel::Create(const std::string& device_name,
                                               IioChannelKind kind) {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(kIioDevicesPath), closedir);
    if (!dir) {
        PLOG(ERROR) << "Cannot open " << kIioDevicesPath;
        return nullptr;
    }

    const std::string channel_prefix = ChannelPrefix(kind);
    struct dirent* entry;
    while ((entry = readdir(dir.get())) != nullptr) {
        if (std::strncmp(entry->d_name, kIioDevicePrefix, std::strlen(kIioDevicePrefix)) != 0) {
            continue;
        }

        const std::string device_path = std::string(kIioDevicesPath) + "/" + entry->d_name;
        if (!IsDevice(device_path, device_name)) {
            continue;
        }

        const size_t axes = AxisCount(kind);
        size_t axis;
        for (axis = 0; axis < axes; ++axis) {
            if (access((device_path + "/" + RawAttribute(kind, axis)).c_str(), R_OK) != 0) {
                break;
            }
        }
        if (axis != axes) {
            continue;
        }

        std::array<float, 3> scale = {0.0f, 0.0f, 0.0f};
        for (axis = 0; axis < axes; ++axis) {
            scale[axis] = ReadAxisScale(device_path, kind, axis);
        }

        LOG(INFO) << "Found IIO device " << device_name << " at " << device_path << " ("
                  << channel_prefix << "*_scale " << scale[0] << ")";
        return std::unique_ptr<IioChannel>(
                new IioChannel(device_path, device_name, kind, scale));
    }

    LOG(WARNING) << "No IIO device named " << device_name << " with " << channel_prefix
                 << " channels";
    return nullptr;
}

bool IioChannel::ReadRaw(int out[3]) const {
    const size_t axes = AxisCount(kind_);
    for (size_t axis = 0; axis < 3; ++axis) {
        out[axis] = 0;
    }

    for (size_t axis = 0; axis < axes; ++axis) {
        const std::string path = device_path_ + "/" + RawAttribute(kind_, axis);
        std::string contents;
        if (!ReadAttribute(path, &contents)) {
            PLOG(ERROR) << "Failed to read " << path;
            return false;
        }

        int raw = 0;
        if (!::android::base::ParseInt(contents, &raw)) {
            LOG(ERROR) << "Invalid value '" << contents << "' in " << path;
            return false;
        }
        out[axis] = raw;
    }
    return true;
}

bool IioChannel::Read(IioVec3* out) const {
    int raw[3];
    if (!ReadRaw(raw)) {
        return false;
    }

    out->x = static_cast<float>(raw[0]) * scale_[0];
    out->y = static_cast<float>(raw[1]) * scale_[1];
    out->z = static_cast<float>(raw[2]) * scale_[2];
    return true;
}

bool IioChannel::ReadScalar(float* out) const {
    int raw[3];
    if (!ReadRaw(raw)) {
        return false;
    }

    *out = static_cast<float>(raw[0]) * scale_[0];
    return true;
}

const IioChannel* GetIioChannel(IioChannelKind kind) {
    // Intentionally leaked: sensor worker threads must never observe a channel
    // being destroyed during static destruction at process exit.
    static std::mutex* init_lock = new std::mutex();
    static std::map<IioChannelKind, std::unique_ptr<IioChannel>>* channels = nullptr;

    std::lock_guard<std::mutex> lock(*init_lock);
    if (channels == nullptr) {
        channels = new std::map<IioChannelKind, std::unique_ptr<IioChannel>>();

        auto accel = IioChannel::Create(kMpu6500Device, IioChannelKind::kAccelerometer);
        if (!accel) {
            LOG(INFO) << "MPU6500 accelerometer not found, trying " << kMma7660Device;
            accel = IioChannel::Create(kMma7660Device, IioChannelKind::kAccelerometer);
        }
        if (accel) {
            (*channels)[IioChannelKind::kAccelerometer] = std::move(accel);
        }

        auto gyro = IioChannel::Create(kMpu6500Device, IioChannelKind::kGyroscope);
        if (gyro) {
            (*channels)[IioChannelKind::kGyroscope] = std::move(gyro);
        }

        auto magn = IioChannel::Create(kAk8963Device, IioChannelKind::kMagneticField);
        if (magn) {
            (*channels)[IioChannelKind::kMagneticField] = std::move(magn);
        }

        auto light = IioChannel::Create(kEm30918Device, IioChannelKind::kLight);
        if (light) {
            (*channels)[IioChannelKind::kLight] = std::move(light);
        }
    }

    auto it = channels->find(kind);
    return it == channels->end() ? nullptr : it->second.get();
}

IioVec3 ApplyBoardOrientation(IioChannelKind kind, const std::string& device_name,
                              const IioVec3& value) {
    IioVec3 out = value;

    if (device_name == kMpu6500Device) {
        // BSP layout 8 for both MPU6500 accelerometer and gyroscope:
        //   x' =  y
        //   y' =  x
        //   z' = -z
        out.x = value.y;
        out.y = value.x;
        out.z = -value.z;
    } else if (device_name == kMma7660Device) {
        // BSP layout 5 for the MMA7660 accelerometer:
        //   x' =  x
        //   y' = -y
        //   z' = -z
        out.x = value.x;
        out.y = -value.y;
        out.z = -value.z;
    } else if (kind == IioChannelKind::kMagneticField && device_name == kAk8963Device) {
        // BSP layout 6 for the AK8963 magnetometer:
        //   x' = -y
        //   y' = -x
        //   z' = -z
        out.x = -value.y;
        out.y = -value.x;
        out.z = -value.z;
    }

    return out;
}

}  // namespace rockchip::sensors
