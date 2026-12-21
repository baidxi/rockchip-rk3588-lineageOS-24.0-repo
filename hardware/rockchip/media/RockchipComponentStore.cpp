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

#include "RockchipComponentStore.h"

#include <utility>

#include <v4l2_codec2/common/VideoTypes.h>
#include <v4l2_codec2/components/ComponentStore.h>

#include "RockchipComponentFactory.h"

namespace android::hardware::rockchip::media {

std::shared_ptr<C2ComponentStore> RockchipComponentStore::Create() {
    // The component store of AOSP's V4L2 Codec 2 HAL.  Its Builder hands out a
    // C2ComponentStore that creates the components through the factories
    // declared on it: the three decoders and the two encoders.
    auto builder = ::android::ComponentStore::Builder("android.componentStore.rockchip");
    builder.decoder(RockchipComponentFactory::kAvcDecoder, VideoCodec::H264,
                    &RockchipComponentFactory::create);
    builder.decoder(RockchipComponentFactory::kHevcDecoder, VideoCodec::HEVC,
                    &RockchipComponentFactory::create);
    builder.decoder(RockchipComponentFactory::kAv1Decoder, VideoCodec::AV1,
                    &RockchipComponentFactory::create);
    builder.encoder(RockchipComponentFactory::kAvcEncoder, VideoCodec::H264,
                    &RockchipComponentFactory::create);
    builder.encoder(RockchipComponentFactory::kHevcEncoder, VideoCodec::HEVC,
                    &RockchipComponentFactory::create);
    return std::shared_ptr<C2ComponentStore>(std::move(builder).build());
}

}  // namespace android::hardware::rockchip::media
