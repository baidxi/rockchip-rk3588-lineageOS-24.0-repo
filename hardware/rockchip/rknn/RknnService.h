/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <aidl/rockchip/rknn/BnRknn.h>

#include <memory>

#include "RknnContext.h"

namespace aidl::rockchip::rknn {

// The service object behind "rockchip.rknn.IRknn/default".  It owns no model
// state itself: each createContext() hands out an IRknnContext binder object,
// so applications and processes do not share NPU memory or locks beyond the
// kernel's NPU scheduler.
class RknnService : public BnRknn {
  public:
    RknnService();

    ndk::ScopedAStatus createContext(const ndk::ScopedFileDescriptor& model, int64_t offset,
                                     int64_t size, int32_t flags,
                                     std::shared_ptr<IRknnContext>* _aidl_return) override;
    ndk::ScopedAStatus getVersion(SdkVersion* _aidl_return) override;
    ndk::ScopedAStatus getContextCount(int32_t* _aidl_return) override;

  private:
    std::shared_ptr<ContextTracker> tracker_;
};

}  // namespace aidl::rockchip::rknn
