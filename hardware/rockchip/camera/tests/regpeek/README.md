# regpeek

SoC registers from the shell, for bring-up: a debugfs file that reads or
writes 32-bit words of the register space.  Build it against the kernel the
board runs and load it as a module while debugging; it is not part of any
image.

    tests/regpeek/build.sh            # regpeek.ko, with the soong kernel build directory
    adb push regpeek.ko /data/local/tmp/
    adb shell "su 0 sh -c 'mount -t debugfs none /sys/kernel/debug; insmod /data/local/tmp/regpeek.ko'"
    adb shell "su 0 sh -c 'echo \"r 0xfdcb0400 4\" > /sys/kernel/debug/regpeek/reg; cat /sys/kernel/debug/regpeek/reg'"
    adb shell "su 0 sh -c 'echo \"w 0xfdcb0400 0x205\" > /sys/kernel/debug/regpeek/reg'"

`r ADDR COUNT` selects a range, reading the file prints it; `w ADDR VALUE`
writes one word.  The file is root only (0600): everything goes through
`su 0`.  For an access the platform device whose memory resource holds the
address is resumed (runtime PM of its driver), so a block is powered while
it is read; an address that no bound platform device owns is refused unless
the command is `r!` / `w!`.  That guard is there because a read of a register
in a domain that is off is a synchronous external abort, with `panic_on_oops`
a panic and the crash dump (2026-12-20: a script read ISP registers longer
than the stream that powered them lasted; the board needed a power cycle).
A script that reads registers during a `rkisp-probe --hold` stream has to
finish well before the hold ends; do not read the write interface while the
IOMMU is in a page-fault storm.

`kanalyze.sh`-style static analysis: clang's analyzer over a kernel object
with the kernel's own flags, from the build directory:

    head -1 $O/DIR/.FILE.o.cmd | sed -e "s/^[^:]*:= //" -e "s| -c | --analyze -Xclang -analyzer-output=text |" \
        -e "s| -o [^ ]* | -o /dev/null |" -e "s| -MD -MF [^ ]* | |" -e "s|-Wp,-MMD,[^ ]*||" > cmd.sh
    (cd $O && PATH=$CLANG bin:$PATH bash cmd.sh)
