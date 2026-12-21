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

#include "BufferCache.h"

#include <cinttypes>
#include <cstring>

#include <aidlcommonsupport/NativeHandle.h>
#include <log/log.h>

namespace aidl::android::hardware::camera::rockchip {

using ::aidl::android::hardware::camera::device::StreamBuffer;

BufferCache::~BufferCache() {
    Clear();
}

bool BufferCache::Resolve(const StreamBuffer& buffer, buffer_handle_t* handle) {
    if (handle == nullptr || buffer.streamId < 0 || buffer.bufferId == 0) {
        return false;
    }

    const Key key(buffer.streamId, buffer.bufferId);

    if (!::android::isAidlNativeHandleEmpty(buffer.buffer)) {
        native_handle_t* raw = ::android::makeFromAidl(buffer.buffer);
        if (raw == nullptr) {
            ALOGE("camera: stream %d buffer %" PRId64 ": invalid native handle",
                  buffer.streamId, buffer.bufferId);
            return false;
        }
        buffer_handle_t imported = nullptr;
        const ::android::status_t status =
                ::android::GraphicBufferMapper::get().importBufferNoValidate(raw, &imported);
        native_handle_delete(raw);
        if (status != ::android::OK || imported == nullptr) {
            ALOGE("camera: stream %d buffer %" PRId64 ": importBufferNoValidate failed (%d)",
                  buffer.streamId, buffer.bufferId, status);
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = buffers_.find(key);
        if (it != buffers_.end()) {
            // The framework should not resend a known buffer id with a new
            // handle, but keep the cache consistent if it does.
            ALOGW("camera: stream %d buffer %" PRId64 ": replacing cached buffer",
                  buffer.streamId, buffer.bufferId);
            ::android::GraphicBufferMapper::get().freeBuffer(it->second);
            it->second = imported;
        } else {
            buffers_.emplace(key, imported);
        }
        *handle = imported;
        return true;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = buffers_.find(key);
    if (it == buffers_.end()) {
        ALOGE("camera: stream %d buffer %" PRId64 ": no cached handle",
              buffer.streamId, buffer.bufferId);
        return false;
    }
    *handle = it->second;
    return true;
}

void BufferCache::Remove(int32_t stream_id, int64_t buffer_id) {
    buffer_handle_t handle = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = buffers_.find(Key(stream_id, buffer_id));
        if (it == buffers_.end()) {
            return;
        }
        handle = it->second;
        buffers_.erase(it);
    }
    ::android::GraphicBufferMapper::get().freeBuffer(handle);
}

void BufferCache::RemoveStream(int32_t stream_id) {
    std::map<Key, buffer_handle_t> removed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = buffers_.begin(); it != buffers_.end();) {
            if (stream_id < 0 || it->first.first == stream_id) {
                removed.emplace(it->first, it->second);
                it = buffers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& entry : removed) {
        ::android::GraphicBufferMapper::get().freeBuffer(entry.second);
    }
}

void BufferCache::Clear() {
    RemoveStream(-1);
}

}  // namespace aidl::android::hardware::camera::rockchip
