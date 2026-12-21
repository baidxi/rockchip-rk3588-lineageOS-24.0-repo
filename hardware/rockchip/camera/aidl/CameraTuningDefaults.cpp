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

#include "CameraTuning.h"

namespace aidl::android::hardware::camera::rockchip {

// The values a build ships with.  `rkcam-tune solidify FILE` replaces the
// assignments between the two marks with the parameters of FILE.
CameraTuning DefaultCameraTuning() {
    CameraTuning t;
    // ---- tuning defaults ----
    t.ae_target = 0.25;
    t.ae_max_exposure_ms = 66;
    t.ae_min_exposure_ms = 0.1;
    t.ae_max_digital_gain = 24;
    t.ae_speed = 0.35;
    t.ae_ev_comp = 0;
    t.ae_flicker_hz = 50;
    t.awb_auto = 1;
    t.awb_r = 1.5;
    t.awb_b = 1.6;
    t.awb_speed = 0.25;
    t.awb_min_r = 0.8;
    t.awb_max_r = 2;
    t.awb_min_b = 1;
    t.awb_max_b = 3;
    t.black_level = -1;
    t.tnr_strength = 0.9;
    t.tnr_sigma = 3;
    t.tnr_full_gain = 8;
    t.chroma_radius = 3;
    t.saturation = 1;
    t.toe = 0;
    t.gamma = 0;
    t.sharpen = 0.5;
    t.debug_log = 0;
    // ---- tuning defaults end ----
    return t;
}

}  // namespace aidl::android::hardware::camera::rockchip
