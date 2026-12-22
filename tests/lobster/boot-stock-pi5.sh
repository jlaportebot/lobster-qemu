#!/usr/bin/env bash
#
# Boot an unmodified Raspberry Pi OS kernel on raspi5b and check the serial log.
#
# usage: boot-stock-pi5.sh <image-dir>
#   <image-dir> holds kernel_2712.img, bcm2712-rpi-5-b.dtb and initramfs_2712
#   copied from the boot partition of an official image.
#        boot-stock-pi5.sh --disk <image> --work <dir> [--accel tcg|kvm]
#   The second form boots the whole SD image to a login; see stock_pi5_disk.py.
#
# Environment:
#   QEMU           emulator binary (default: <source>/build/qemu-system-aarch64)
#   ACCEL          tcg (default) or kvm
#   BOOT_TIMEOUT   seconds to wait for the initramfs (default: 600)
#   SETTLE         seconds to watch for late oopses and stalls (default: 45)
#   SERIAL_LOG     where to keep the serial log (default: a temporary file)
#
# SPDX-License-Identifier: GPL-2.0-or-later

set -u

readonly POLL_SECONDS=2
readonly CMDLINE="earlycon=pl011,0x107d001000,115200n8 \
console=ttyAMA10,115200 keep_bootcon"
# initramfs-tools: its shell prompt, or the wait for the root device
readonly INITRAMFS_RE='\(initramfs\)|[Ww]aiting for root (file system|device)'
readonly FAILURE_RE='Internal error|Oops|Kernel panic|BUG: '\
'|soft lockup|hung task|Unable to handle kernel|rcu.*(stall|detected)'

die() {
    echo "boot-stock-pi5: $*" >&2
    exit 2
}

if [ "${1:-}" = --disk ]; then
    shift
    exec python3 "$(dirname "$0")/stock_pi5_disk.py" "$@"
fi

[ $# -eq 1 ] || die "usage: $0 <image-dir> | --disk <image> --work <dir>"
image_dir=$1
for file in kernel_2712.img bcm2712-rpi-5-b.dtb initramfs_2712; do
    [ -r "$image_dir/$file" ] || die "missing $image_dir/$file"
done

src_dir=$(cd "$(dirname "$0")/../.." && pwd)
qemu=${QEMU:-$src_dir/build/qemu-system-aarch64}
[ -x "$qemu" ] || die "no QEMU binary at $qemu (set QEMU)"

case ${ACCEL:-tcg} in
    tcg) accel_args=(-accel tcg) ;;
    kvm) accel_args=(-accel kvm -cpu host) ;;
    *) die "ACCEL must be tcg or kvm" ;;
esac

log=${SERIAL_LOG:-$(mktemp "${TMPDIR:-/var/tmp}/stock-pi5.XXXXXX")}
: > "$log" || die "cannot write $log"

"$qemu" -M raspi5b -m 4G "${accel_args[@]}" \
    -kernel "$image_dir/kernel_2712.img" \
    -dtb "$image_dir/bcm2712-rpi-5-b.dtb" \
    -initrd "$image_dir/initramfs_2712" \
    -append "$CMDLINE" \
    -display none -monitor none -no-reboot -serial "file:$log" &
qemu_pid=$!
trap 'kill "$qemu_pid" 2>/dev/null; wait "$qemu_pid" 2>/dev/null' EXIT

seen() {
    grep -aqE "$1" "$log"
}

start=$SECONDS
reached=
while kill -0 "$qemu_pid" 2>/dev/null; do
    seen "$FAILURE_RE" && break
    if [ -z "$reached" ]; then
        seen "$INITRAMFS_RE" && reached=$SECONDS
        [ $((SECONDS - start)) -ge "${BOOT_TIMEOUT:-600}" ] && break
    elif [ $((SECONDS - reached)) -ge "${SETTLE:-45}" ]; then
        break
    fi
    sleep "$POLL_SECONDS"
done

# The verdict is only worth something if the emulator survived the window
emulator_alive=false
kill -0 "$qemu_pid" 2>/dev/null && emulator_alive=true

status=0
# check <name> <command...>
check() {
    local name=$1
    shift
    if "$@"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        status=1
    fi
}

# shellcheck disable=SC2317  # called through check
not_seen() {
    ! seen "$1"
}

check "emulator still running" "$emulator_alive"
check "A kernel log on uart10" seen "Linux version"
check "B four processors online" seen "SMP: Total of 4 processors activated"
check "C initramfs reached" seen "$INITRAMFS_RE"
check "C no oops, panic or stall" not_seen "$FAILURE_RE"
check "C no kernel warning" not_seen 'WARNING: CPU'
echo "accel=${ACCEL:-tcg} seconds=$((SECONDS - start)) log=$log"
exit $status
