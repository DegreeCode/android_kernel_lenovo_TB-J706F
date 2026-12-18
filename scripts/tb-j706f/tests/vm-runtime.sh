#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# ARM64 virt, synthetic userspace, no disks, NIC, USB pass-through or sound.
set -euo pipefail
umask 077
out=$(realpath "${1:?kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
dir=$(realpath -m "${2:-"$out/runtime-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/guest.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
cc=(clang -fuse-ld=lld -ffreestanding -fno-builtin -fno-stack-protector -fno-pie
    -Wl,--build-id=none -static -nostdlib -O2 -Wall -Werror)
"${cc[@]}" --target=aarch64-linux-gnu -I"$out/usr/include" "$here/vm-runtime.c" -o init
"${cc[@]}" --target=armv7-linux-gnueabi "$here/vm-compat.S" -o compat
cat >spec <<'SPEC'
file /init init 0700 0 0
file /compat compat 0700 0 0
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
SPEC
for path in proc sys binder config ffs cgroup;do echo "dir /$path 0755 0 0" >>spec;done
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 8
grep -Fq 'J706F RUNTIME PASS' "$log"
grep -F 'J706F ' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
