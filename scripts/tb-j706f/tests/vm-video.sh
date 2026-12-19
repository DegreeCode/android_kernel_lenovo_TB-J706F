#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Load the codecs without a physical device and exercise V4L2 with vim2m.
set -euo pipefail
umask 077
[[ $# == 1 || $# == 2 ]] || exit 2
out=$(realpath "$1")
dir=$(realpath -m "${2:-"$out/video-tests"}")
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$here/../../..")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/video.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
venus="$out/drivers/media/platform/qcom/venus"
cp "$src/drivers/media/test-drivers/vim2m.c" .
printf 'obj-m := vim2m.o\n' >Kbuild
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
SPEC
llvm-readelf -p .modinfo "$venus/venus-core.ko" | grep -F 'alias=of:N*T*Cqcom,sm7150-venus'
for name in venus-core venus-dec venus-enc vim2m; do
    file="$venus/$name.ko"
    if [[ $name == vim2m ]]; then file=vim2m.ko; fi
    llvm-strip --strip-debug -o "signed-$name.ko" "$file"
    "$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
        "$out/certs/signing_key.x509" "signed-$name.ko"
    printf 'file /%s.ko signed-%s.ko 0400 0 0\n' "$name" "$name" >>spec
done
mkdir sys
printf 'struct timeval { long tv_sec, tv_usec; };\nstruct timespec { long tv_sec, tv_nsec; };\n' >sys/time.h
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I. -I"$out/usr/include" "$here/vm-video.c" -o init
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2
grep -F 'J706F VIDEO PASS 16' "$log" |tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
