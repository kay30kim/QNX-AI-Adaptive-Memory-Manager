#!/bin/sh
umask 077
dir=/dev/shmem
[ -d /persist/reports ] && dir=/persist/reports
report="$dir/validation-$(date +%Y%m%d-%H%M%S)-$$.txt"
failed=0
run() {
    echo
    echo "+ $*"
    "$@" || { echo "FAILED ($?)"; failed=1; }
}
{
    run uname -a
    run pidin info
    run pidin syspage=cpuinfo
    run pidin syspage=asinfo
    run pidin ar
    run pidin mem
    run pci-tool -v
    run usb
    run ifconfig -a
    run netstat -rn
    run ping -c 1 127.0.0.1
    if [ -n "$1" ]; then run ping -c 2 "$1"; else echo "External connectivity untested: supply a peer IP"; fi
    run mount
    run df
    if [ "$dir" = /dev/shmem ]; then echo "USB reports unavailable"; failed=1; fi
    run slog2info
    run /usr/bin/smoke_test
} > "$report" 2>&1
echo "$report"
exit "$failed"
