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

#include <cstdint>
#include <map>
#include <mutex>
#include <utility>

#include <aidl/android/hardware/camera/device/StreamBuffer.h>
#include <ui/GraphicBufferMapper.h>

namespace aidl::android::hardware::camera::rockchip {

// bufferId -> imported gralloc buffer cache.
//
// The AIDL contract sends the buffer handle only the first time a bufferId is
// seen for a stream; later requests reference the bufferId alone (with an
// empty NativeHandle).  The framework later removes individual entries via
// BufferCache in processCaptureRequest() and drops a whole stream's cache when
// the stream is no longer part of the stream configuration.
class BufferCache {
  public:
    BufferCache() = default;
    ~BufferCache();

    BufferCache(const BufferCache&) = delete;
    BufferCache& operator=(const BufferCache&) = delete;

    // Resolves one output buffer of a capture request.  If the StreamBuffer
    // carries a handle it is imported and cached; otherwise the cached handle
    // for |streamId|/|bufferId| is returned.  Returns false on failure.
    bool Resolve(const ::aidl::android::hardware::camera::device::StreamBuffer& buffer,
                 buffer_handle_t* handle);

    // Removes and frees one cached buffer.
    void Remove(int32_t stream_id, int64_t buffer_id);

    // Removes and frees every cached buffer of a stream, or all of them when
    // |stream_id| is negative.
    void RemoveStream(int32_t stream_id);
    void Clear();

  private:
    using Key = std::pair<int32_t, int64_t>;

    std::map<Key, buffer_handle_t> buffers_;
    std::mutex mutex_;
};

}  // namespace aidl::android::hardware::camera::rockchip
