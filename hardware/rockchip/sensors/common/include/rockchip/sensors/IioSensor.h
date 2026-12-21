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

#include <array>
#include <memory>
#include <string>

namespace rockchip::sensors {

enum class IioChannelKind {
    kAccelerometer,
    kGyroscope,
    kMagneticField,
    kLight,
};

struct IioVec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

// One measurement channel group of an IIO device: the three axes of an
// accelerometer, gyroscope or magnetometer, or the illuminance of an
// ambient light sensor.  The kernel of these boards exposes the channels
// through the generic IIO sysfs attributes only (the mma7660 has no buffer),
// so every read is a sysfs read of the raw values, scaled by the channel's
// *_scale attribute.
class IioChannel {
  public:
    // Returns the IIO device under /sys/bus/iio/devices that is the chip
    // |device_name| ("mpu6500", "ak8963", ...) and that exposes the channels
    // of |kind|.  A device is the chip when its "name" attribute or one of
    // the compatible strings in its "uevent" file says so.
    static std::unique_ptr<IioChannel> Create(const std::string& device_name,
                                              IioChannelKind kind);

    // Reads the raw values, in counts: the three axes of a vector channel,
    // or the single value of a scalar channel (the other two are 0).
    bool ReadRaw(int out[3]) const;
    // Reads the three axes scaled to SI units: m/s^2, rad/s or µT.
    bool Read(IioVec3* out) const;
    // Reads the value of a scalar channel scaled to its SI unit: lux.
    bool ReadScalar(float* out) const;

    IioChannelKind kind() const { return kind_; }
    const std::string& device_name() const { return device_name_; }
    const std::string& device_path() const { return device_path_; }
    // SI units per count of an axis (0 for a scalar channel).
    float scale(size_t axis = 0) const { return scale_[axis]; }

  private:
    IioChannel(std::string device_path, std::string device_name, IioChannelKind kind,
               const std::array<float, 3>& scale);

    std::string device_path_;
    std::string device_name_;
    IioChannelKind kind_;
    std::array<float, 3> scale_;
};

// Returns the board's accelerometer, gyroscope, magnetometer or ambient
// light sensor.  The accelerometer uses the MPU6500 and falls back to the
// MMA7660 (the device tree has both); the gyroscope only exists on the
// MPU6500.  The returned object is owned by the process and remains valid
// until exit.
const IioChannel* GetIioChannel(IioChannelKind kind);

// The board mounted the MPU6500 (accelerometer and gyroscope, BSP layout 8),
// the MMA7660 (accelerometer, BSP layout 5) and the AK8963 magnetometer (BSP
// layout 6) rotated relative to the Android sensor coordinate system.  The
// upstream IIO drivers return the chip's native axes, so apply the same
// matrices the BSP device tree names.
IioVec3 ApplyBoardOrientation(IioChannelKind kind, const std::string& device_name,
                              const IioVec3& value);

}  // namespace rockchip::sensors
