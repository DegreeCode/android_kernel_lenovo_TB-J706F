#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A mock I2C bus and input listener exist only inside the QEMU guest.
set -euo pipefail
umask 077
[[ $# -ge 1 && $# -le 3 ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath "$1")
dir=$(realpath -m "${2:-"$out/cover-tests"}")
layout=
if [[ $# = 3 ]]; then layout=$(realpath "$3"); fi
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/mock.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
python3 -B "$here/vm-cover.py" "$layout" >cover-data.h
cp "$here/vm-cover.c" .
printf 'obj-m := vm-cover.o\n' > Kbuild
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
llvm-strip --strip-debug -o unsigned.ko vm-cover.ko
cp unsigned.ko signed.ko
"$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
    "$out/certs/signing_key.x509" signed.ko
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    '-DVM_MODULE="vm_cover"' -I"$out/usr/include" "$here/vm-module-init.c" -o init
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
file /unsigned.ko unsigned.ko 0400 0 0
file /signed.ko signed.ko 0400 0 0
SPEC
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2
grep -q 'J706F KEYS PASS 64' "$log"
# Four negative outcomes for each device are intentional.
test "$(grep -c 'Cover resume failed: -6$' <(tr -d '\r' < "$log"))" = 4
test "$(grep -c 'Cover resume failed: -110$' <(tr -d '\r' < "$log"))" = 2
test "$(grep -c 'Cover resume failed: -5$' <(tr -d '\r' < "$log"))" = 2
grep -q 'J706F COVER PASS' "$log"
grep -q 'J706F MODULE PASS' "$log"
if [[ -n $layout ]]; then
    grep -q 'hid-multitouch .*04F3:3164' "$log"
    grep -q 'original layouts=1' "$log"
fi
grep -q 'lenovo-j706f-cover .*17EF:610B' "$log"
grep -F 'J706F ' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
