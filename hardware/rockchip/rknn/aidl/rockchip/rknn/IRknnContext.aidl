// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

import android.os.ParcelFileDescriptor;
import rockchip.rknn.InputBuffer;
import rockchip.rknn.OutputSpec;
import rockchip.rknn.OutputsResult;
import rockchip.rknn.QueryResult;
import rockchip.rknn.RunResult;
import rockchip.rknn.TensorAttr;

// One loaded model (rknn_context) of a client.  Returned by IRknn.createContext()
// and bound to the caller: the object carries the model's NPU memory, DRM
// file and workspace, and several applications each own their contexts.
@VintfStability
interface IRknnContext {
    // queryCmd is rknn_query_cmd; index is used by the tensor attr commands
    // and RKNN_QUERY_INPUT_DYNAMIC_RANGE.
    QueryResult query(int queryCmd, int index);

    // rknn_inputs_set(): each InputBuffer.data is a memfd with the input bytes.
    int inputsSet(in InputBuffer[] inputs);

    // rknn_run(): synchronously runs the model.  timeoutMs is the
    // rknn_run_extend.timeout_ms (-1 or 0 for the default).
    RunResult run(int timeoutMs);

    // rknn_wait(): returns the last frame id of the context.
    long wait();

    // rknn_outputs_get(): outputs are returned in one shared memory object.
    OutputsResult getOutputs(in OutputSpec[] specs);

    int setCoreMask(int coreMask);
    int setBatchCoreNum(int coreNum);
    int setInputShapes(in TensorAttr[] attrs);

    // rknn_set_io_mem(): data is the client memory's fd; the HAL keeps a
    // mapping of it and synchronizes it around every run.
    int setIoMem(in ParcelFileDescriptor data, long offset, long size, in TensorAttr attr);

    // rknn_set_weight_mem() / rknn_set_internal_mem(): the HAL allocates its
    // own NPU memory of the requested size (the client memory is not mapped
    // to the NPU over the binder boundary).
    int setWeightMem(long size);
    int setInternalMem(long size);

    // rknn_dup_context(): a new context with the same model.
    IRknnContext duplicate();

    // Destroy the context now (rknn_destroy()).  The object stays valid but
    // every operation afterwards fails with RKNN_ERR_CTX_INVALID.
    int close();
}
