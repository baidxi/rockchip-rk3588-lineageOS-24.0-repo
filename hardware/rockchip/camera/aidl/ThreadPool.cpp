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

#include "ThreadPool.h"

namespace aidl::android::hardware::camera::rockchip {

ThreadPool::ThreadPool(int workers) {
    if (workers < 0) {
        workers = 0;
    }
    threads_.reserve(workers);
    for (int i = 0; i < workers; i++) {
        threads_.emplace_back(&ThreadPool::WorkerLoop, this);
    }
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    work_cv_.notify_all();
    for (std::thread& thread : threads_) {
        thread.join();
    }
}

void ThreadPool::WorkerLoop() {
    while (true) {
        // The job cannot change between taking a lane and finishing it:
        // Run() waits for every lane before it returns.
        const std::function<void(int)>* job;
        int lane;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            work_cv_.wait(lock, [this] { return stop_ || next_lane_ < lanes_; });
            if (stop_) {
                return;
            }
            lane = next_lane_++;
            job = job_;
        }
        (*job)(lane);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            completed_++;
        }
        done_cv_.notify_all();
    }
}

void ThreadPool::Run(int lanes, const std::function<void(int)>& fn) {
    if (lanes <= 0) {
        return;
    }
    if (lanes == 1 || threads_.empty()) {
        for (int lane = 0; lane < lanes; lane++) {
            fn(lane);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        job_ = &fn;
        lanes_ = lanes;
        next_lane_ = 0;
        completed_ = 0;
    }
    work_cv_.notify_all();
    while (true) {
        int lane;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (next_lane_ >= lanes_) {
                break;
            }
            lane = next_lane_++;
        }
        fn(lane);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            completed_++;
        }
    }
    {
        std::unique_lock<std::mutex> lock(mutex_);
        done_cv_.wait(lock, [this, lanes] { return completed_ >= lanes; });
        lanes_ = 0;
        job_ = nullptr;
    }
}

}  // namespace aidl::android::hardware::camera::rockchip
