// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

import android.os.ParcelFileDescriptor;
import rockchip.rknn.IRknnContext;
import rockchip.rknn.SdkVersion;

// RKNN HAL: loads a model from client-provided bytes (a file descriptor or
// a memfd) and returns an IRknnContext.  The service is registered as
// "rockchip.rknn.IRknn/default".
@VintfStability
interface IRknn {
    // model is an fd open at the model file (size == 0 means to the end of
    // the file) or a memfd with the in-memory model (size = byte count).
    IRknnContext createContext(in ParcelFileDescriptor model, long offset, long size, int flags);

    // Runtime versions the service was built with.
    SdkVersion getVersion();

    // Number of live model contexts (all clients).
    int getContextCount();
}
