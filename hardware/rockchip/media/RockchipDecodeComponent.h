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
#include <string>

#include <C2Component.h>
#include <base/synchronization/waitable_event.h>

#include <v4l2_codec2/components/DecodeComponent.h>
#include <v4l2_codec2/components/DecodeInterface.h>

namespace android::hardware::rockchip::media {

// The decoder component, H.264 or H.265: the DecodeComponent of AOSP's V4L2
// Codec 2 HAL around an H264Decoder or an HevcDecoder.
class RockchipDecodeComponent : public android::DecodeComponent {
  public:
    // The component |name|, or nullptr if the interface cannot be made.
    static std::shared_ptr<C2Component> create(const std::string& name, c2_node_id_t id,
                                               std::shared_ptr<android::DecodeInterface> intfImpl,
                                               C2ComponentFactory::ComponentDeleter deleter);

  protected:
    void startTask(c2_status_t* status, ::base::WaitableEvent* done) override;

  private:
    RockchipDecodeComponent(uint32_t debugStreamId, const std::string& name, c2_node_id_t id,
                            std::shared_ptr<android::DecodeInterface> intfImpl,
                            VideoCodec codec);

    const VideoCodec mCodec;
};

}  // namespace android::hardware::rockchip::media
