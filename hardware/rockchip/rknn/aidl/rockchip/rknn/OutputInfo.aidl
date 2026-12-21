// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

// Placement of one requested output in the shared buffer of OutputsResult.
@VintfStability
parcelable OutputInfo {
    int status;
    int index;
    long offset;
    long size;
}
