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

#include <algorithm>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace aidl::android::hardware::camera::rockchip {

// A fixed set of worker threads for jobs that split into independent lanes
// (bands of rows of an image).  Run() returns when every lane is done.
class ThreadPool {
  public:
    explicit ThreadPool(int workers);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    int workers() const { return static_cast<int>(threads_.size()); }
    // The lanes a job should be split into: the workers and the caller.
    int lanes() const { return static_cast<int>(threads_.size()) + 1; }

    // Calls fn(0 .. lanes - 1), some of them on the calling thread.
    void Run(int lanes, const std::function<void(int)>& fn);

    // fn(begin, end) over bands of |rows| rows: all but the last band are
    // multiples of two rows from an even row (a 2x2 chroma of a YCbCr image
    // is never split), as many bands as make the lanes worth their while.
    template <typename Fn>
    void RunRows(int rows, Fn fn) {
        const int count = std::max(1, std::min((rows + 63) / 64, lanes()));
        Run(count, [rows, count, fn](int lane) {
            const int blocks = (rows + 1) / 2;
            const int per_lane = (blocks + count - 1) / count;
            const int begin = std::min(rows, lane * per_lane * 2);
            const int end = std::min(rows, (lane + 1) * per_lane * 2);
            if (end > begin) {
                fn(begin, end);
            }
        });
    }

  private:
    void WorkerLoop();

    std::mutex mutex_;
    std::condition_variable work_cv_;
    std::condition_variable done_cv_;
    const std::function<void(int)>* job_ = nullptr;  // guarded by mutex_
    int lanes_ = 0;
    int next_lane_ = 0;
    int completed_ = 0;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

}  // namespace aidl::android::hardware::camera::rockchip
