#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
umask 077
[[ $# == 1 || $# == 2 ]] || exit 2
out=$(realpath "$1")
dir=$(realpath -m "${2:-"$out/display-tests"}")
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/frame.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I"$out/usr/include" "$here/vm-display.c" -o init
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
SPEC
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2 display
grep -q 'J706F KMS PASS' "$log"
grep -q 'J706F DISPLAY PASS' "$log"
grep 'J706F .*PASS' "$log" |tail -6 |tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
