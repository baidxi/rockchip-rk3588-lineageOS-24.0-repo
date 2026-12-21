// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

// Mirror of rknn_mem_size.
@VintfStability
parcelable MemSize {
    long totalWeightSize;
    long totalInternalSize;
    long totalDmaAllocatedSize;
    long totalSramSize;
    long freeSramSize;
}
