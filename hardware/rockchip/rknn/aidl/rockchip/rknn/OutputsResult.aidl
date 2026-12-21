// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

import android.os.ParcelFileDescriptor;
import rockchip.rknn.OutputInfo;

// Result of IRknnContext.getOutputs().  data is a shared memory object
// (memfd) holding all outputs back to back at the offsets in outputs.
// data is always a valid descriptor (possibly of size 0 on error).
@VintfStability
parcelable OutputsResult {
    int status;
    ParcelFileDescriptor data;
    OutputInfo[] outputs;
}
