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

#define LOG_TAG "RockchipComponentFactory"
// #define LOG_NDEBUG 0

#include "RockchipComponentFactory.h"

#include <utility>
#include <vector>

#include <C2Config.h>
#include <SimpleC2Interface.h>
#include <log/log.h>

#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/DecodeInterface.h>
#include <v4l2_codec2/components/EncodeInterface.h>

#include "RockchipDecodeComponent.h"
#include "RockchipEncodeComponent.h"
#include "RockchipEncodeInterface.h"

namespace android::hardware::rockchip::media {

const std::string RockchipComponentFactory::kAvcDecoder = "c2.rk.avc.decoder";
const std::string RockchipComponentFactory::kHevcDecoder = "c2.rk.hevc.decoder";
const std::string RockchipComponentFactory::kAv1Decoder = "c2.rk.av1.decoder";
const std::string RockchipComponentFactory::kAvcEncoder = "c2.rk.avc.encoder";
const std::string RockchipComponentFactory::kHevcEncoder = "c2.rk.hevc.encoder";

namespace {

// What the H.264 decoder of the SoC takes: 8-bit 4:2:0 up to level 5.2.
std::unique_ptr<SupportedCapabilities> avcCapabilities() {
    auto caps = std::make_unique<SupportedCapabilities>();
    caps->codec = VideoCodec::H264;
    caps->defaultProfile = C2Config::PROFILE_AVC_HIGH;
    caps->defaultLevel = C2Config::LEVEL_AVC_4_1;
    for (C2Config::profile_t profile :
         {C2Config::PROFILE_AVC_BASELINE, C2Config::PROFILE_AVC_MAIN, C2Config::PROFILE_AVC_HIGH}) {
        SupportedProfile supported;
        supported.profile = profile;
        supported.min_resolution = ui::Size(64, 64);
        supported.max_resolution = ui::Size(4096, 2304);
        caps->supportedProfiles.push_back(supported);
    }
    caps->supportedLevels = {
            C2Config::LEVEL_AVC_1,   C2Config::LEVEL_AVC_1B,  C2Config::LEVEL_AVC_1_1,
            C2Config::LEVEL_AVC_1_2, C2Config::LEVEL_AVC_1_3, C2Config::LEVEL_AVC_2,
            C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2, C2Config::LEVEL_AVC_3,
            C2Config::LEVEL_AVC_3_1, C2Config::LEVEL_AVC_3_2, C2Config::LEVEL_AVC_4,
            C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2, C2Config::LEVEL_AVC_5,
            C2Config::LEVEL_AVC_5_1, C2Config::LEVEL_AVC_5_2,
    };
    return caps;
}

// What the H.264 encoder of the SoC makes: Constrained Baseline, which the
// decoders of the other profiles take as well, 8-bit 4:2:0 up to level 5.1.
std::unique_ptr<SupportedCapabilities> avcEncoderCapabilities() {
    auto caps = std::make_unique<SupportedCapabilities>();
    caps->codec = VideoCodec::H264;
    caps->defaultProfile = C2Config::PROFILE_AVC_BASELINE;
    caps->defaultLevel = C2Config::LEVEL_AVC_4_1;
    for (C2Config::profile_t profile :
         {C2Config::PROFILE_AVC_BASELINE, C2Config::PROFILE_AVC_MAIN}) {
        SupportedProfile supported;
        supported.profile = profile;
        supported.min_resolution = ui::Size(64, 64);
        supported.max_resolution = ui::Size(4096, 4096);
        caps->supportedProfiles.push_back(supported);
    }
    caps->supportedLevels = {
            C2Config::LEVEL_AVC_1,   C2Config::LEVEL_AVC_1B,  C2Config::LEVEL_AVC_1_1,
            C2Config::LEVEL_AVC_1_2, C2Config::LEVEL_AVC_1_3, C2Config::LEVEL_AVC_2,
            C2Config::LEVEL_AVC_2_1, C2Config::LEVEL_AVC_2_2, C2Config::LEVEL_AVC_3,
            C2Config::LEVEL_AVC_3_1, C2Config::LEVEL_AVC_3_2, C2Config::LEVEL_AVC_4,
            C2Config::LEVEL_AVC_4_1, C2Config::LEVEL_AVC_4_2, C2Config::LEVEL_AVC_5,
            C2Config::LEVEL_AVC_5_1,
    };
    return caps;
}

// What the H.265 encoder of the SoC makes: Main profile, one reference
// picture and no B frames, 8-bit 4:2:0.
std::unique_ptr<SupportedCapabilities> hevcEncoderCapabilities() {
    auto caps = std::make_unique<SupportedCapabilities>();
    caps->codec = VideoCodec::HEVC;
    caps->defaultProfile = C2Config::PROFILE_HEVC_MAIN;
    caps->defaultLevel = C2Config::LEVEL_HEVC_MAIN_4_1;
    SupportedProfile supported;
    supported.profile = C2Config::PROFILE_HEVC_MAIN;
    supported.min_resolution = ui::Size(64, 64);
    supported.max_resolution = ui::Size(4096, 4096);
    caps->supportedProfiles.push_back(supported);
    caps->supportedLevels = {
            C2Config::LEVEL_HEVC_MAIN_1,   C2Config::LEVEL_HEVC_MAIN_2,
            C2Config::LEVEL_HEVC_MAIN_2_1, C2Config::LEVEL_HEVC_MAIN_3,
            C2Config::LEVEL_HEVC_MAIN_3_1, C2Config::LEVEL_HEVC_MAIN_4,
            C2Config::LEVEL_HEVC_MAIN_4_1, C2Config::LEVEL_HEVC_MAIN_5,
            C2Config::LEVEL_HEVC_MAIN_5_1, C2Config::LEVEL_HEVC_MAIN_5_2,
            C2Config::LEVEL_HEVC_MAIN_6,   C2Config::LEVEL_HEVC_MAIN_6_1,
            C2Config::LEVEL_HEVC_MAIN_6_2,
    };
    return caps;
}

// What the AV1 decoder of the SoC takes: Main profile, 8-bit 4:2:0, up to
// 4096x4096 (the Verisilicon VPU981 on the av1d node).
std::unique_ptr<SupportedCapabilities> av1Capabilities() {
    auto caps = std::make_unique<SupportedCapabilities>();
    caps->codec = VideoCodec::AV1;
    caps->defaultProfile = C2Config::PROFILE_AV1_0;
    caps->defaultLevel = C2Config::LEVEL_AV1_4_1;
    SupportedProfile supported;
    supported.profile = C2Config::PROFILE_AV1_0;
    supported.min_resolution = ui::Size(64, 64);
    supported.max_resolution = ui::Size(4096, 4096);
    caps->supportedProfiles.push_back(supported);
    // Up to level 6.3 only: MediaCodecInfo's VideoCapabilities has no
    // estimates for AV1 level 7.x (its switch stops at AV1Level63), and
    // Codec2InfoBuilder advertises the last level of this list.  With a 7.x
    // level the framework marks the codec ERROR_UNRECOGNIZED, keeps its
    // default 512x512 limit, isFormatSupported(1280x720) is false, and
    // MediaCodecList.findDecoderForFormat("video/av01") answers the software
    // dav1d decoder (Firefox then never uses this decoder).
    caps->supportedLevels = {
            C2Config::LEVEL_AV1_2,   C2Config::LEVEL_AV1_2_1, C2Config::LEVEL_AV1_2_2,
            C2Config::LEVEL_AV1_2_3, C2Config::LEVEL_AV1_3,   C2Config::LEVEL_AV1_3_1,
            C2Config::LEVEL_AV1_3_2, C2Config::LEVEL_AV1_3_3, C2Config::LEVEL_AV1_4,
            C2Config::LEVEL_AV1_4_1, C2Config::LEVEL_AV1_4_2, C2Config::LEVEL_AV1_4_3,
            C2Config::LEVEL_AV1_5,   C2Config::LEVEL_AV1_5_1, C2Config::LEVEL_AV1_5_2,
            C2Config::LEVEL_AV1_5_3, C2Config::LEVEL_AV1_6,   C2Config::LEVEL_AV1_6_1,
            C2Config::LEVEL_AV1_6_2, C2Config::LEVEL_AV1_6_3,
    };
    return caps;
}

// What the H.265 decoder of the SoC takes: 8-bit 4:2:0 up to level 5.1.
std::unique_ptr<SupportedCapabilities> hevcCapabilities() {
    auto caps = std::make_unique<SupportedCapabilities>();
    caps->codec = VideoCodec::HEVC;
    caps->defaultProfile = C2Config::PROFILE_HEVC_MAIN;
    caps->defaultLevel = C2Config::LEVEL_HEVC_MAIN_4_1;
    SupportedProfile supported;
    supported.profile = C2Config::PROFILE_HEVC_MAIN;
    supported.min_resolution = ui::Size(64, 64);
    supported.max_resolution = ui::Size(4096, 2304);
    caps->supportedProfiles.push_back(supported);
    caps->supportedLevels = {
            C2Config::LEVEL_HEVC_MAIN_1,   C2Config::LEVEL_HEVC_MAIN_2,
            C2Config::LEVEL_HEVC_MAIN_2_1, C2Config::LEVEL_HEVC_MAIN_3,
            C2Config::LEVEL_HEVC_MAIN_3_1, C2Config::LEVEL_HEVC_MAIN_4,
            C2Config::LEVEL_HEVC_MAIN_4_1, C2Config::LEVEL_HEVC_MAIN_5,
            C2Config::LEVEL_HEVC_MAIN_5_1,
    };
    return caps;
}

bool isEncoder(const std::string& componentName) {
    return componentName == RockchipComponentFactory::kAvcEncoder ||
           componentName == RockchipComponentFactory::kHevcEncoder;
}

bool isDecoder(const std::string& componentName) {
    return componentName == RockchipComponentFactory::kAvcDecoder ||
           componentName == RockchipComponentFactory::kHevcDecoder ||
           componentName == RockchipComponentFactory::kAv1Decoder;
}

}  // namespace

// static
std::unique_ptr<RockchipComponentFactory> RockchipComponentFactory::create(
        const std::string& componentName, std::shared_ptr<C2ReflectorHelper> reflector) {
    if ((!isDecoder(componentName) && !isEncoder(componentName)) || reflector == nullptr) {
        return nullptr;
    }
    return std::make_unique<RockchipComponentFactory>(componentName, std::move(reflector));
}

RockchipComponentFactory::RockchipComponentFactory(const std::string& componentName,
                                                   std::shared_ptr<C2ReflectorHelper> reflector)
      : mComponentName(componentName), mReflector(std::move(reflector)) {}

const SupportedCapabilities& RockchipComponentFactory::capabilities() {
    if (!mCapabilities) {
        mCapabilities = mComponentName == kAvcEncoder      ? avcEncoderCapabilities()
                        : mComponentName == kHevcEncoder ? hevcEncoderCapabilities()
                        : mComponentName == kHevcDecoder ? hevcCapabilities()
                        : mComponentName == kAv1Decoder  ? av1Capabilities()
                                                         : avcCapabilities();
    }
    return *mCapabilities;
}

c2_status_t RockchipComponentFactory::createComponent(
        c2_node_id_t id, std::shared_ptr<C2Component>* const component,
        ComponentDeleter deleter) {
    if (isEncoder(mComponentName)) {
        std::shared_ptr<android::EncodeInterface> intfImpl;
        c2_status_t status = createEncodeInterface(&intfImpl);
        if (status != C2_OK) {
            return status;
        }
        *component = RockchipEncodeComponent::create(mComponentName, id, std::move(intfImpl),
                                                     deleter);
    } else {
        std::shared_ptr<android::DecodeInterface> intfImpl;
        c2_status_t status = createDecodeInterface(&intfImpl);
        if (status != C2_OK) {
            return status;
        }
        *component = RockchipDecodeComponent::create(mComponentName, id, std::move(intfImpl),
                                                     deleter);
    }
    return *component ? C2_OK : C2_NO_MEMORY;
}

c2_status_t RockchipComponentFactory::createInterface(
        c2_node_id_t id, std::shared_ptr<C2ComponentInterface>* const interface,
        InterfaceDeleter deleter) {
    if (isEncoder(mComponentName)) {
        std::shared_ptr<android::EncodeInterface> intfImpl;
        c2_status_t status = createEncodeInterface(&intfImpl);
        if (status != C2_OK) {
            return status;
        }
        *interface = std::shared_ptr<C2ComponentInterface>(
                new ::android::SimpleInterface<android::EncodeInterface>(
                        mComponentName.c_str(), id, std::move(intfImpl)),
                deleter);
        return C2_OK;
    }

    std::shared_ptr<android::DecodeInterface> intfImpl;
    c2_status_t status = createDecodeInterface(&intfImpl);
    if (status != C2_OK) {
        return status;
    }

    *interface = std::shared_ptr<C2ComponentInterface>(
            new ::android::SimpleInterface<android::DecodeInterface>(
                    mComponentName.c_str(), id, std::move(intfImpl)),
            deleter);
    return C2_OK;
}

c2_status_t RockchipComponentFactory::createDecodeInterface(
        std::shared_ptr<android::DecodeInterface>* intfImpl) {
    *intfImpl = std::make_shared<android::DecodeInterface>(mComponentName, mReflector,
                                                           capabilities());
    return (*intfImpl)->status();
}

c2_status_t RockchipComponentFactory::createEncodeInterface(
        std::shared_ptr<android::EncodeInterface>* intfImpl) {
    *intfImpl = std::make_shared<RockchipEncodeInterface>(mComponentName, mReflector,
                                                          capabilities());
    return (*intfImpl)->status();
}

}  // namespace android::hardware::rockchip::media
