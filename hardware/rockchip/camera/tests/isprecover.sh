#!/bin/bash
# Takes an ISP and its IOMMU out of the runtime PM error state after a write
# interface page-fault storm.  With the faults still being retried the
# IOMMU's suspend times out ("Enable stall request timed out", "Disable
# paging request timed out") and both devices end in runtime_status "error",
# from which every resume answers -EINVAL (STREAMON: Invalid argument) until
# the board sleeps or reboots.
#
#   tests/isprecover.sh [0|1]      ISP0 (the default) or ISP1
#
# Pulses the resets of the ISP, which reset its MMU too, while nothing
# streams (regpeek.ko and pmres.ko on the board, tests/regpeek and
# tests/pmres), then marks the two devices suspended, what the PM core does
# when a driver goes away.  Nothing may stream meanwhile.
top=${top:-$(cd "$(dirname "$0")/../../../.." && pwd)}
case ${1:-0} in
0) isp=fdcb0000.isp; mmu=fdcb7f00.iommu; reset_reg=0xfd7c0a60; reset_bits=0x00c0 ;;  # SRST_ISP0, SRST_ISP0_VICAP
1) isp=fdcc0000.isp; mmu=fdcc7f00.iommu; reset_reg=0xfd7c0a60; reset_bits=0x0300 ;;  # SRST_ISP1, SRST_ISP1_VICAP
*) echo "usage: $0 [0|1]" >&2; exit 1 ;;
esac
root() { adb shell "su 0 sh -c '$1'" 2>&1 | tr -d '\r' | sed '/^$/d'; return "${PIPESTATUS[0]}"; }
status() { root "cat /sys/bus/platform/devices/$1/power/runtime_status"; }

for d in $mmu $isp; do
    echo "$d: $(status $d)"
done
if [[ $(status $mmu) != error && $(status $isp) != error ]]; then
    echo "nothing to do"
    exit 0
fi
root "lsmod | grep -q '^regpeek ' || { mount -t debugfs none /sys/kernel/debug 2>/dev/null; insmod /data/local/tmp/regpeek.ko; }" || exit 1
# Assert the resets (the high half is the write mask), then release them.
root "R=/sys/kernel/debug/regpeek/reg; echo 'w! $reset_reg $(printf 0x%08x $((0x10000 | reset_bits)))' > \$R; \
      sleep 0.01; echo 'w! $reset_reg 0x00010000' > \$R" || exit 1
root "insmod /data/local/tmp/pmres.ko names=$mmu,$isp; rmmod pmres" || exit 1
for d in $mmu $isp; do
    echo "$d: $(status $d)"
done
