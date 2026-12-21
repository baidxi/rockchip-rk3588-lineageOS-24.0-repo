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

#include <drm/drm_fourcc.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <tuple>

#include "backend/GenericBackend.h"
#include "compositor/CompositionPlanner.h"
#include "compositor/GenericCompositionPlanner.h"
#include "compositor/ICompositorDisplay.h"
#include "compositor/LayerData.h"
#include "hwc/HwcLayer.h"

namespace android::drm_hwcomposer {

namespace {

/* VOP2 scans no layer out of a plane that is thinner than this many pixels
 * in either direction: rockchip_drm_vop2.c rejects the commit ("Invalid
 * size: ..., min size is 4x4"), source crop and destination alike.
 */
constexpr int32_t kVop2MinPlaneSize = 4;

bool IsAfbcModifier(uint64_t modifier) {
  return ((modifier >> 56) & 0xFF) == DRM_FORMAT_MOD_VENDOR_ARM &&
         ((modifier >> 52) & 0xF) == DRM_FORMAT_MOD_ARM_TYPE_AFBC;
}

bool FitsVop2Plane(const HwcLayer *layer) {
  const auto &pi = layer->GetLayerData().pi;
  /* No crop or no frame means the whole buffer and display. */
  if (!pi.source_crop.f_rect || !pi.display_frame.i_rect) {
    return true;
  }
  /* The kernel takes the integer part of the source crop. */
  const auto src_width = static_cast<int32_t>(pi.source_crop.f_rect->Width());
  const auto src_height = static_cast<int32_t>(pi.source_crop.f_rect->Height());
  const auto &dst = *pi.display_frame.i_rect;
  return src_width >= kVop2MinPlaneSize && src_height >= kVop2MinPlaneSize &&
         dst.Width() >= kVop2MinPlaneSize && dst.Height() >= kVop2MinPlaneSize;
}

/* The generic rules, plus the size limit of VOP2.  A layer the controller
 * cannot scan out used to be put on a plane all the same, which failed the
 * validation; the planner answers a failed validation by handing the whole
 * frame to the GPU, video layers included.  A divider or a progress bar a
 * couple of pixels high is now composited by the client on its own.
 */
class Vop2CompositionPlanner : public GenericCompositionPlanner {
 protected:
  bool IsClientLayer(const ICompositorDisplay *display,
                     const HwcLayer *layer) const override {
    if (GenericCompositionPlanner::IsClientLayer(display, layer) ||
        !FitsVop2Plane(layer)) {
      return true;
    }

    /* The rotation and mirror registers of a VOP2 window are in its AFBC
     * decoder: a linear buffer cannot be rotated or mirrored by the
     * controller.  The panel is mounted rotated (every layer of the
     * landscape UI carries ROT_90), so a linear layer has to be composed
     * by the GPU, while an AFBC one can stay on a plane.
     */
    const LayerData &layer_data = layer->GetLayerData();
    const LayerTransform &transform = layer_data.pi.transform;
    if (!transform.rotate90 && !transform.hflip && !transform.vflip) {
      return false;
    }
    if (!layer_data.bi) {
      return true;
    }
    return !IsAfbcModifier(layer_data.bi->modifiers[0]);
  }

  /* Whether the layer needs one of the VOP2 windows that rotate: its AFBC
   * cluster windows.  Only they decode AFBC at all and only they turn the
   * picture; the Esmart windows take a linear buffer and mirror it
   * vertically at most.  With more layers of that kind than cluster
   * windows (a dialog over an activity, the status bar, the taskbar...) the
   * validation fails and the generic planner hands the whole frame to the
   * GPU; hand the cheapest of them to the client here instead, keeping the
   * client layers one contiguous range of z-order (the client target is a
   * single layer at the z-order of the lowest client layer).
   */
  std::tuple<size_t, size_t> AdjustClientRange(
      const ICompositorDisplay *display,
      const std::vector<const HwcLayer *> &layers, size_t client_start,
      size_t client_size) const override {
    auto needs_cluster = [](const HwcLayer *layer) {
      const LayerData &data = layer->GetLayerData();
      const LayerTransform &transform = data.pi.transform;
      if (transform.rotate90 || transform.hflip) {
        return true;
      }
      return data.bi && IsAfbcModifier(data.bi->modifiers[0]);
    };
    const size_t cluster_planes = display->GetNumRotationPlanes();
    const size_t n = layers.size();
    auto fits = [&](size_t start, size_t size) {
      size_t cluster = 0;
      for (size_t i = 0; i < n; i++) {
        if (i >= start && i < start + size) {
          continue;
        }
        if (needs_cluster(layers[i])) {
          cluster++;
        }
      }
      return cluster <= cluster_planes;
    };
    if (fits(client_start, client_size)) {
      return {client_start, client_size};
    }

    auto pixops = [](const HwcLayer *layer) -> uint64_t {
      const auto &frame = layer->GetLayerData().pi.display_frame.i_rect;
      if (!frame) {
        return 0;
      }
      return static_cast<uint64_t>(frame->Width()) *
             static_cast<uint64_t>(frame->Height());
    };
    const bool has_range = client_size > 0;
    const size_t range_end = client_start + client_size;
    size_t best_start = 0;
    size_t best_size = n;
    uint64_t best_cost = std::numeric_limits<uint64_t>::max();
    for (size_t start = 0; start <= n; start++) {
      for (size_t end = start; end <= n; end++) {
        if (has_range && (start > client_start || end < range_end)) {
          continue;
        }
        if (!has_range && start == end) {
          continue;
        }
        if (!fits(start, end - start)) {
          continue;
        }
        uint64_t cost = 0;
        for (size_t i = start; i < end; i++) {
          cost += pixops(layers[i]);
        }
        if (cost < best_cost) {
          best_cost = cost;
          best_start = start;
          best_size = end - start;
        }
      }
    }
    return {best_start, best_size};
  }
};

}  // namespace

/*
 * drm_hwcomposer looks a backend up by the DRM driver name, so this one
 * serves rockchip-drm; other devices keep the generic backend. The display
 * pipeline is the generic one on top of the upstream KMS API. The planner is
 * the generic one with the limits of VOP2; tuning the window assignment
 * (Cluster and Esmart planes) is still to do.
 */
class RockchipBackend : public GenericBackend {
 public:
  RockchipBackend() : GenericBackend("rockchip") {}

 protected:
  std::unique_ptr<CompositionPlanner> CreateCompositionPlanner() override {
    return std::make_unique<Vop2CompositionPlanner>();
  }
};

// Registered on construction, like GenericBackend::instance. Lives outside an
// anonymous namespace so that the link keeps it.
RockchipBackend rockchip_backend;

}  // namespace android::drm_hwcomposer
