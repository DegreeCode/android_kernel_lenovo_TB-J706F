#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Linux/ARM64 smoke test only. No Android init, board DTB or physical disk.
set -euo pipefail
out=$(realpath "${1:?pass a built ARM64 kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
test -r "$out/usr/include/linux/bpf.h"
test -f "$out/arch/arm64/boot/Image"
dir="$out/pearl-vm"
mkdir -p "$dir/root"/{dev,proc,sys,tmp,bpf,binder,cgroup}
export TMPDIR="$dir"
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I"$out/usr/include" "$here/vm-init.c" -o "$dir/root/init"
cd "$dir"
printf 'file /init %s/root/init 0755 0 0\n' "$dir" > spec
for d in dev proc sys tmp bpf binder cgroup; do echo "dir /$d 0755 0 0" >>spec; done
echo "nod /dev/console 0600 0 0 c 5 1" >>spec
"$out/usr/gen_init_cpio" spec >initramfs.cpio
timeout 180 qemu-system-aarch64 -M virt,gic-version=3 -accel tcg -cpu max \
    -m 1536M -smp 2 -nodefaults -no-user-config -display none -serial stdio \
    -no-reboot -nic none -kernel "$out/arch/arm64/boot/Image" -initrd initramfs.cpio \
    -append "console=ttyAMA0 rdinit=/init panic=1" > boot.log 2>&1
tr -d '\r' <boot.log | grep -E 'J706F |^6\.[0-9]+\.'
grep -q 'J706F VM PASS' boot.log
grep -Fq "Loaded X.509 cert" boot.log
if grep -Eq 'Problem (parsing|loading) in-kernel X.509|J706F FAIL|Kernel panic|Oops:|WARNING: CPU:|BUG: ' boot.log; then
    exit 1
fi
(cd "$out"; sha256sum arch/arm64/boot/Image arch/arm64/boot/Image.gz .config \
    arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dtb \
    modules.order Module.symvers pearl-vm/initramfs.cpio pearl-vm/boot.log >pearl-vm/checked.sha256)
