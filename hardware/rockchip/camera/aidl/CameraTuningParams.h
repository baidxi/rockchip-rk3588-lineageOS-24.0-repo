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

// The parameters of the camera pipeline, between the marks in
// CameraTuningDefaults.cpp ("solidify" rewrites only the values there).
// X(member, key, min, max, description)
#define CAMERA_TUNING_PARAMS(X)                                                 \
    /* Auto exposure: the mean luma of the crop region is brought to the      \
     * target with the sensor exposure time first, then the analog gain,      \
     * then digital gain. */                                                    \
    X(ae_target, "ae.target", 0.05f, 0.80f,                                     \
      "mean linear luma, as a fraction of the white level, that AE aims at")    \
    X(ae_max_exposure_ms, "ae.maxExposureMs", 2.0f, 500.0f,                     \
      "longest sensor exposure AE asks for, in milliseconds (the fps range of " \
      "the request may be shorter)")                                            \
    X(ae_min_exposure_ms, "ae.minExposureMs", 0.05f, 10.0f,                     \
      "shortest sensor exposure AE asks for, in milliseconds")                  \
    X(ae_max_digital_gain, "ae.maxDigitalGain", 1.0f, 64.0f,                    \
      "most digital gain AE applies (x)")                                       \
    X(ae_speed, "ae.speed", 0.02f, 1.0f,                                        \
      "fraction of the remaining exposure error AE corrects per frame")         \
    X(ae_ev_comp, "ae.evComp", -4.0f, 4.0f, "exposure compensation in stops")   \
    X(ae_flicker_hz, "ae.flickerHz", 0.0f, 240.0f,                              \
      "mains frequency the exposure time is made a multiple of (0: free)")      \
    /* Auto white balance: grey world, smoothed. */                             \
    X(awb_auto, "awb.auto", 0.0f, 1.0f,                                         \
      "1: grey-world auto white balance, 0: the manual gains")                  \
    X(awb_r, "awb.r", 0.5f, 3.0f, "manual red gain")                            \
    X(awb_b, "awb.b", 0.5f, 4.0f, "manual blue gain")                           \
    X(awb_speed, "awb.speed", 0.02f, 1.0f,                                      \
      "fraction of the remaining white balance error corrected per frame")      \
    X(awb_min_r, "awb.minR", 0.5f, 3.0f, "least red gain AWB sets")             \
    X(awb_max_r, "awb.maxR", 0.5f, 3.0f, "most red gain AWB sets")              \
    X(awb_min_b, "awb.minB", 0.5f, 4.0f, "least blue gain AWB sets")            \
    X(awb_max_b, "awb.maxB", 0.5f, 4.0f, "most blue gain AWB sets")             \
    /* Black level and noise reduction. */                                      \
    X(black_level, "black.level", -1.0f, 256.0f,                                \
      "raw10 counts subtracted from every sample (-1: the sensor profile's)")   \
    X(tnr_strength, "nr.temporal", 0.0f, 0.97f,                                 \
      "blend factor of the temporal noise filter in static areas")              \
    X(tnr_sigma, "nr.temporalSigma", 1.0f, 8.0f,                                \
      "noise sigmas at which the temporal filter follows motion instead")       \
    X(tnr_full_gain, "nr.temporalFullGain", 1.0f, 64.0f,                        \
      "exposure (x of base) at which the temporal filter reaches full strength") \
    /* Demosaic and scaling: chroma (red and blue) is averaged over a box of  \
     * chromaRadius output pixels around each output pixel, luma (green) over \
     * the output pixel itself. */                                              \
    X(chroma_radius, "pipe.chromaRadius", 1.0f, 4.0f,                           \
      "radius of the chroma low-pass, in output pixels")                        \
    /* Colour. */                                                               \
    X(saturation, "color.saturation", 0.0f, 1.6f,                               \
      "strength of the stock colour matrices (1: as calibrated, 0: greyscale "  \
      "matrix)")                                                                \
    X(toe, "color.toe", 0.0f, 0.1f,                                             \
      "black point lift, as a fraction of the white level (hides noise in "     \
      "the shadows)")                                                           \
    X(gamma, "color.gamma", 0.0f, 1.0f,                                         \
      "0: the sRGB curve, else the exponent of a power law")                    \
    X(sharpen, "pipe.sharpen", 0.0f, 2.0f, "unsharp mask amount on luma")       \
    X(debug_log, "debug.log", 0.0f, 1.0f, "1: log the AE/AWB state of every frame")
