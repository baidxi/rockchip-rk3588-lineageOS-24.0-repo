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

#include <memory>

#include <C2Config.h>
#include <C2Param.h>
#include <util/C2InterfaceHelper.h>

#include <v4l2_codec2/common/Common.h>
#include <v4l2_codec2/components/EncodeInterface.h>

namespace android::hardware::rockchip::media {

// What the store declares the encoders with, beyond AOSP's
// EncodeInterface: the input surface is RGBA_8888, which the core converts
// itself, and what it makes of that, a BT.709 picture in limited range.
class RockchipEncodeInterface : public android::EncodeInterface {
  public:
    RockchipEncodeInterface(const C2String& name, std::shared_ptr<C2ReflectorHelper> helper,
                            const android::SupportedCapabilities& caps);

  private:
    std::shared_ptr<C2StreamPixelFormatInfo::input> mInputPixelFormat;
    std::shared_ptr<C2StreamColorAspectsTuning::output> mColorAspects;
};

}  // namespace android::hardware::rockchip::media
