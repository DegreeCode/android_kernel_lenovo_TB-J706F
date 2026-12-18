#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Only the VM loads this module. Never install it on a host or Android device.
set -euo pipefail
umask 077
out=$(realpath "${1:?kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
dir=$(realpath -m "${2:-"$out/module-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/mock.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
cp "$here/vm-bq27541.c" .
printf '%s\n' 'obj-m := vm-bq27541.o' > Kbuild
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
llvm-strip --strip-debug -o unsigned.ko vm-bq27541.ko
cp unsigned.ko signed.ko
"$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
    "$out/certs/signing_key.x509" signed.ko
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I"$out/usr/include" "$here/vm-module-init.c" -o init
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
grep -Fq 'J706F GAUGE PASS no register writes on virtual bus' "$log"
grep -Fq 'J706F MODULE PASS' "$log"
grep -F 'J706F ' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
