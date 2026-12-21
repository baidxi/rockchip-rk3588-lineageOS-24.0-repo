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

#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <C2Buffer.h>
#include <C2Component.h>
#include <base/memory/weak_ptr.h>

#include <v4l2_codec2/components/EncodeComponent.h>
#include <v4l2_codec2/components/BitstreamBuffer.h>
#include <v4l2_codec2/components/EncodeInterface.h>

namespace android::hardware::rockchip::media {

// The encoder component, H.264 or H.265: AOSP's EncodeComponent around an
// RkvencEncoder.
//
// The frames come from an input surface. Their format, stride and the offset
// of their planes are read from the buffer's metadata (the mapper of the
// graphics allocator), as the base class cannot: it maps the first frame for
// the CPU to learn that, which fails for the IMPLEMENTATION_DEFINED buffers
// a virtual display renders into. Each frame comes with a fence too, which
// the encoder waits for before the core reads the frame.
class RockchipEncodeComponent : public android::EncodeComponent {
  public:
    // The component |name|, or nullptr if the encoder cannot be made.
    static std::shared_ptr<C2Component> create(const std::string& name, c2_node_id_t id,
                                               std::shared_ptr<android::EncodeInterface> intfImpl,
                                               C2ComponentFactory::ComponentDeleter deleter);

    c2_status_t queue_nb(std::list<std::unique_ptr<C2Work>>* const items) override;

  protected:
    bool initializeEncoder() override;

  private:
    RockchipEncodeComponent(const std::string& name, c2_node_id_t id,
                            std::shared_ptr<android::EncodeInterface> intfImpl);
    ~RockchipEncodeComponent() override;

    // The encoder thread: the frame of the work item goes to the encoder and
    // the work item into the queue; what the base class' queueTask() does.
    void queueTask(std::unique_ptr<C2Work> work);
    // The encoder thread: the frame of |block| goes to the encoder.
    bool encode(const C2ConstGraphicBlock& block, uint64_t index, int64_t timestamp);
    // The fence the frame |index| came with, and forgets it.
    ::C2Fence takeInputFence(uint64_t index);
    // The bit stream of a frame from the encoder. For H.265 the VPS, SPS and
    // PPS that open the first buffer become the CSD before the base class
    // takes the frame: its own extraction knows H.264 only.
    void onEncoderOutput(size_t dataSize, int64_t timestamp, bool keyFrame,
                          std::unique_ptr<::android::BitstreamBuffer> buffer);

    std::mutex mFenceLock;
    std::map<uint64_t, ::C2Fence> mInputFences;
    // The format of the first frame is logged once.
    bool mFormatLogged = false;
    // The standard the component encodes in, H.265 or else H.264.
    bool mHevc = false;

    // The tasks of the encoder thread of this class, dropped with the
    // component.
    ::base::WeakPtrFactory<RockchipEncodeComponent> mWeakThisFactory{this};
    ::base::WeakPtr<RockchipEncodeComponent> mWeakThis;
};

}  // namespace android::hardware::rockchip::media
