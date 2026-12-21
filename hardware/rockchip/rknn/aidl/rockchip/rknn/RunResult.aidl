// SPDX-License-Identifier: Apache-2.0
package rockchip.rknn;

// Result of IRknnContext.run().
@VintfStability
parcelable RunResult {
    int status;
    long frameId;
    long durationUs;
}
