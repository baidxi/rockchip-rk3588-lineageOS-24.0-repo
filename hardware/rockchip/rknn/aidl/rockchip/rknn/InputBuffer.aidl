// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

import android.os.ParcelFileDescriptor;

// One rknn_input.  data is a shared memory object (memfd) holding the raw
// bytes the caller passed to rknn_inputs_set(); size is the valid length.
@VintfStability
parcelable InputBuffer {
    int index;
    long size;
    boolean passThrough;
    int type;               // rknn_tensor_type
    int fmt;                // rknn_tensor_format
    ParcelFileDescriptor data;
}
