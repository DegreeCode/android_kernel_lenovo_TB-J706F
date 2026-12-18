#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Only the VM loads this module. Never install it on a host or Android device.
set -euo pipefail
umask 077
[[ $# -ge 1 && $# -le 3 ]] || exit 2
out=$(realpath "${1:?kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
dir=$(realpath -m "${2:-"$out/module-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/mock.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
name=vm-bq27541
marker='J706F GAUGE PASS no register writes on virtual bus'
if [[ $# == 3 ]]; then
    [[ $3 == /* ]] || exit 2
    name=vm-firmware
    marker='J706F FIRMWARE PASS 84 files, 5 split images in virtual RAM'
    python3 -B "$here/vm-firmware.py" "$3"
fi
cp "$here/$name.c" .
printf 'obj-m := %s.o\n' "$name" > Kbuild
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
llvm-strip --strip-debug -o unsigned.ko "$name.ko"
cp unsigned.ko signed.ko
"$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
    "$out/certs/signing_key.x509" signed.ko
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    "-DVM_MODULE=\"${name//-/_}\"" -I"$out/usr/include" "$here/vm-module-init.c" -o init
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
file /unsigned.ko unsigned.ko 0400 0 0
file /signed.ko signed.ko 0400 0 0
SPEC
if [[ -e firmware-spec ]]; then cat firmware-spec >>spec; fi
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2
grep -Fq "$marker" "$log"
grep -Fq 'J706F MODULE PASS' "$log"
grep -F 'J706F ' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
