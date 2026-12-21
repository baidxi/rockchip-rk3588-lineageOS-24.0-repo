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

#include <C2ComponentFactory.h>
#include <util/C2InterfaceHelper.h>

#include <v4l2_codec2/common/Common.h>

namespace android {
class DecodeInterface;
class EncodeInterface;
}  // namespace android

namespace android::hardware::rockchip::media {

// The factory of the Rockchip codec components: what the component store
// declares them with.
class RockchipComponentFactory : public C2ComponentFactory {
  public:
    // The H.264 and the H.265 decoder, on rkvdec, and the AV1 decoder, on the
    // Verisilicon VPU981 (av1d).
    static const std::string kAvcDecoder;
    static const std::string kHevcDecoder;
    static const std::string kAv1Decoder;
    // The H.264 and the H.265 encoder, on VEPU580.
    static const std::string kAvcEncoder;
    static const std::string kHevcEncoder;

    // The factory of |componentName|, or nullptr when it is none of ours.
    static std::unique_ptr<RockchipComponentFactory> create(const std::string& componentName,
                                                            std::shared_ptr<C2ReflectorHelper> reflector);

    RockchipComponentFactory(const std::string& componentName,
                             std::shared_ptr<C2ReflectorHelper> reflector);
    ~RockchipComponentFactory() override = default;

    // Implementation of C2ComponentFactory.
    c2_status_t createComponent(c2_node_id_t id, std::shared_ptr<C2Component>* const component,
                                ComponentDeleter deleter) override;
    c2_status_t createInterface(c2_node_id_t id,
                                std::shared_ptr<C2ComponentInterface>* const interface,
                                InterfaceDeleter deleter) override;

  private:
    // The capabilities of this component's codec, made on first use.
    const SupportedCapabilities& capabilities();
    c2_status_t createDecodeInterface(std::shared_ptr<android::DecodeInterface>* intfImpl);
    c2_status_t createEncodeInterface(std::shared_ptr<android::EncodeInterface>* intfImpl);

    const std::string mComponentName;
    std::shared_ptr<C2ReflectorHelper> mReflector;
    std::unique_ptr<SupportedCapabilities> mCapabilities;
};

}  // namespace android::hardware::rockchip::media
