// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

// What rknn_outputs_get() asks for: an output index and whether the float
// (dequantized) form is wanted instead of the quantized bytes.
@VintfStability
parcelable OutputSpec {
    int index;
    boolean wantFloat;
}
