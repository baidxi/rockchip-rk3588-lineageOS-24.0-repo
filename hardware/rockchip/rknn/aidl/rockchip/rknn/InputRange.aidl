// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

// Mirror of rknn_input_range.  dims is flattened: shapeNumber rows of
// RKNN_MAX_DIMS (16) entries.
@VintfStability
parcelable InputRange {
    int index;
    int shapeNumber;
    int fmt;
    String name;
    int nDims;
    int[] dims;
}
