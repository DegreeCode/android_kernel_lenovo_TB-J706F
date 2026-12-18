#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# No connection to the host RTC or a physical power device.
set -euo pipefail
umask 077
out=$(realpath "${1:?kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
dir=$(realpath -m "${2:-"$out/sleep-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/guest.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I"$out/usr/include" "$here/vm-sleep.c" -o init
cat >spec <<'SPEC'
file /init init 0700 0 0
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
nod /dev/console 0600 0 0 c 5 1
SPEC
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 4
grep -Fq 'J706F SLEEP PASS' "$log"
test "$(grep -c 'J706F PASS successful PM cycle' "$log")" -eq 3
test "$(grep -c 'PM: suspend entry (s2idle)' "$log")" -eq 3
test "$(grep -c 'PM: suspend exit' "$log")" -eq 3
test "$(grep -Ec 'Resume caused by IRQ [0-9]+, rtc-pl031' "$log")" -eq 3
grep -E 'PM: suspend (entry|exit)|Resume caused by IRQ |J706F (SLEEP|PASS (RTC|s2idle))' \
    "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
