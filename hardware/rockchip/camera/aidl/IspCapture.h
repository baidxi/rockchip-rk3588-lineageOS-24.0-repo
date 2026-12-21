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

// The nodes of the rkisp3 driver (the Rockchip RK3588 ISP written for this
// port, device/rockchip/common/kernel/patches/0010): one media device per
// ISP, "rkisp0" and "rkisp1", each with the subdevice the sensor feeds and
// the mainpath video node that delivers NV12.

#pragma once

#include <cstdint>
#include <string>

#include <linux/v4l2-controls.h>

#include "V4l2Controls.h"

namespace aidl::android::hardware::camera::rockchip {

// The image parameters of the ISP, controls of the mainpath node (the
// board kernel's include/uapi/linux/rkisp3-config.h; bionic's headers do
// not have them).
constexpr uint32_t kIspControlBase = V4L2_CID_USER_BASE + 0x1260;
enum IspControlId : uint32_t {
    kIspBlackLevel = kIspControlBase,        // 4 x int32, raw counts of the four bayer cells (all zero: off)
    kIspWbGain = kIspControlBase + 1,        // 4 x uint16 in 8.8 (R, Gr, Gb, B), 256 is 1x, at most 1023
    kIspCcm = kIspControlBase + 2,           // 9 x int32 in 7.0, rows R, G, B; a diagonal coefficient goes in without its one
    kIspCcmOffsets = kIspControlBase + 3,    // 3 x int32, added after the matrix
    kIspCcmLumaAlpha = kIspControlBase + 4,  // 17 x uint16 in 10.0: how much of the matrix each luma level takes
    kIspGammaOut = kIspControlBase + 5,      // 49 x uint16, 0..4095, the output of 49 input levels from black to white
    kIspGammaOutEnable = kIspControlBase + 6,
};

struct IspNodes {
    std::string media_node;   // /dev/mediaN
    std::string video_node;   // rkisp3_mainpath: NV12, and the sensor's and the ISP's controls
    std::string sensor_name;  // the entity name of the sensor, "ov8858 5-0036"
};

// Finds the ISP |index| (0: rkisp0, 1: rkisp1) among the media devices: its
// mainpath node and the sensor feeding it.  The sensor's mode is chosen with
// the mainpath's format (the driver asks the sensor for a mode that covers
// it), so the subdevice node is not needed.
bool FindIsp(int index, IspNodes* nodes);

}  // namespace aidl::android::hardware::camera::rockchip
