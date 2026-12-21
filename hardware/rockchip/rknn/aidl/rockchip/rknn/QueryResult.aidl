// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

import rockchip.rknn.InOutNum;
import rockchip.rknn.InputRange;
import rockchip.rknn.MemSize;
import rockchip.rknn.SdkVersion;
import rockchip.rknn.TensorAttr;

// Result of IRknnContext.query(): one container for all rknn_query_cmd
// outputs, like the void *info of rknn_query().
@VintfStability
parcelable QueryResult {
    int status;
    InOutNum inOutNum;
    TensorAttr attr;
    SdkVersion sdkVersion;
    long runDuration;
    MemSize memSize;
    String customString;
    InputRange dynamicRange;
}
