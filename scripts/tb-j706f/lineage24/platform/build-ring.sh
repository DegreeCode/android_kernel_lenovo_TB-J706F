#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run on the build VM. The generated header and ELF belong only in the build directory.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath -m "${1:?pass a disposable build directory}")
src=${2:-}
: "${NDK:?set NDK to Android NDK r25c root}"
cc=${BPF_CLANG:-clang}
if [[ $cc == */* ]]; then cc=$(realpath -s "$cc"); fi
inc=${BPF_INCLUDE_DIR:-/usr/include}
test -s "$inc/bpf/bpf_helpers.h"
test -s "$inc/bpf/bpf_helper_defs.h"
sysroot="$(realpath "$NDK")/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include"
test -s "$sysroot/linux/bpf.h"
mkdir -p "$out"
temp=$(mktemp -d)
trap 'rm -rf -- "$temp"' EXIT
cp -r "$inc/bpf" "$temp/bpf"
for f in progs/bpfRingbufProg.c include/defs/android_bpf_defs.h; do
    if [ -n "$src" ]; then
        cp "$src/$f" "$temp/${f##*/}"
    else
        base=https://raw.githubusercontent.com/LineageOS/android_system_bpf
        curl -fsSL --retry 3 "$base/1787201ef62581ee5532fdb1e5b0cbc3fb137dab/$f" -o "$temp/${f##*/}"
    fi
done
cd "$temp"
sha256sum -c <<'CHECKSUM'
42337f99c981fc1be75a0457c7667cec4eed8f271deaf0896daecde11928e7e8  bpfRingbufProg.c
86430a1faf339225bb831b45368cb4c37cbef2c48c21d976ad1c06183153379c  android_bpf_defs.h
CHECKSUM
"$cc" -O2 -g -target bpfel -mcpu=v1 -fno-stack-protector -nostdinc \
    -DENABLE_LIBBPF -D__aarch64__ -D__ANDROID__ -D__ANDROID_API__=30 \
    -I. -I"$sysroot/aarch64-linux-android" -I"$sysroot" \
    -isystem "$("$cc" -print-resource-dir)/include" -fdebug-prefix-map="$temp"=. \
    -c bpfRingbufProg.c -o "$out/bpfRingbufProg.bpf"
python3 -B "$here/check_elf.py" "$out/bpfRingbufProg.bpf" "$out/ringtest-object.h"
