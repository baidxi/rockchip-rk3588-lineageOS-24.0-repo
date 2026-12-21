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

#include <C2Component.h>

#include <memory>

namespace android::hardware::rockchip::media {

// The Codec 2 component store of the platform, the service
// android.hardware.media.c2.IComponentStore/default.  The components on the
// SoC's video decoders are declared here: the H.264 decoder on rkvdec.
class RockchipComponentStore {
  public:
    // The store, called once by the service.
    static std::shared_ptr<C2ComponentStore> Create();

    RockchipComponentStore() = delete;
};

}  // namespace android::hardware::rockchip::media
