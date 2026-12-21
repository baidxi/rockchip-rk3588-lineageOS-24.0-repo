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

#include "RockchipEncodeInterface.h"

#include <system/graphics.h>

namespace android::hardware::rockchip::media {

RockchipEncodeInterface::RockchipEncodeInterface(const C2String& name,
                                                 std::shared_ptr<C2ReflectorHelper> helper,
                                                 const android::SupportedCapabilities& caps)
      : android::EncodeInterface(name, std::move(helper), caps) {
    // The framework allocates the input surface in this format. The core
    // takes it as it is, R, G, B, A in memory.
    addParameter(DefineParam(mInputPixelFormat, C2_PARAMKEY_PIXEL_FORMAT)
                     .withConstValue(new C2StreamPixelFormatInfo::input(
                             0u, static_cast<uint32_t>(HAL_PIXEL_FORMAT_RGBA_8888)))
                     .build());

    // A display shows sRGB; the core converts with the BT.709 matrix to
    // limited range.
    addParameter(DefineParam(mColorAspects, C2_PARAMKEY_COLOR_ASPECTS)
                     .withConstValue(new C2StreamColorAspectsTuning::output(
                             0u, C2Color::RANGE_LIMITED, C2Color::PRIMARIES_BT709,
                             C2Color::TRANSFER_SRGB, C2Color::MATRIX_BT709))
                     .build());
}

}  // namespace android::hardware::rockchip::media
