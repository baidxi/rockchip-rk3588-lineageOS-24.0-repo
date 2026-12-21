// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

// Mirror of rknn_tensor_attr from rknn_api.h.  The fields keep the C names
// (camelCase here) so the shim and the HAL only copy values.
@VintfStability
parcelable TensorAttr {
    int index;
    int nDims;
    int[] dims;             // RKNN_MAX_DIMS (16) entries, zero padded
    String name;            // up to RKNN_MAX_NAME_LEN - 1 bytes
    int nElems;
    int size;
    int fmt;                // rknn_tensor_format
    int type;               // rknn_tensor_type
    int qntType;            // rknn_tensor_qnt_type
    byte fl;
    int zp;
    float scale;
    int wStride;
    int sizeWithStride;
    boolean passThrough;
    int hStride;
}
