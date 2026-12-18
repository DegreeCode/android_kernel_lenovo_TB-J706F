#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Use the pinned ARM64 compatibility snapshot from AOSP prebuilts/runtime.
set -euo pipefail
[[ $# == 3 ]] || exit 2
umask 077
out=$(realpath "$1")
apex=$(realpath "$2")
dir=$(realpath -m "$3")
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/runtime.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
python3 -B - "$apex" <<'PY'
import hashlib
from pathlib import Path
import sys
import zipfile
raw = Path(sys.argv[1]).read_bytes()
expected = '83bf0dce249728dae48149b80d28b48115c54adad95a352120d58a6ac669d1fc'
if hashlib.sha256(raw).hexdigest() != expected:
    raise SystemExit('unexpected runtime snapshot')
with zipfile.ZipFile(sys.argv[1]) as apex:
    Path('apex.img').write_bytes(apex.read('apex_payload.img'))
PY
cc=(clang -fuse-ld=lld -ffreestanding -fno-builtin -fno-stack-protector
    -Wl,--build-id=none -nostdlib -O2 -Wall -Werror)
"${cc[@]}" --target=aarch64-linux-gnu -static -fno-pie -I"$out/usr/include" \
    "$here/vm-bionic-init.c" -o init
cat >ld.config.txt <<'CONFIG'
dir.vm = /system/bin
[vm]
namespace.default.isolated = true
namespace.default.search.paths = /apex/com.android.runtime/${LIB}/bionic
namespace.default.search.paths += /apex/com.android.runtime/${LIB}
namespace.default.permitted.paths = /apex/com.android.runtime
CONFIG
cat >spec <<'SPEC'
dir /linkerconfig 0755 0 0
file /linkerconfig/ld.config.txt ld.config.txt 0444 0 0
file /init init 0700 0 0
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
SPEC
for path in proc sys binder tmp system system/bin apex apex/com.android.runtime \
    apex/com.android.runtime/bin;do echo "dir /$path 0755 0 0" >>spec;done
for abi in 64 32; do
    if [[ $abi == 64 ]]; then
        target=(--target=aarch64-linux-android34)
        lib=lib64
        loader=linker64
    else
        target=(--target=armv7a-linux-androideabi34 -marm -mfloat-abi=softfp)
        lib=lib
        loader=linker
    fi
    prefix=/apex/com.android.runtime
    mkdir -p "$lib/bionic" bin
    echo "dir $prefix/$lib 0755 0 0" >>spec
    echo "dir $prefix/$lib/bionic 0755 0 0" >>spec
    for path in "bin/$loader" "$lib/ld-android.so" \
                "$lib/bionic"/{libc,libdl,libm,libdl_android}.so;do
        debugfs -R "cat /$path" apex.img >"$path" 2>/dev/null
        test -s "$path"
        echo "file $prefix/$path $path 0755 0 0" >>spec
    done
    echo "slink /system/bin/$loader $prefix/bin/$loader 0777 0 0" >>spec
    "${cc[@]}" "${target[@]}" -fPIE -pie -Wl,--dynamic-linker,"$prefix/bin/$loader" \
        -Wl,--allow-shlib-undefined -Wl,--hash-style=both -L"$lib/bionic" \
        "$here/vm-bionic-app.c" -lc -ldl -o "probe$abi"
    echo "file /system/bin/probe$abi probe$abi 0755 0 0" >>spec
done
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 4
grep -Fq 'J706F ARM64 Bionic linker' "$log"
grep -Fq 'J706F ARMv7 Bionic linker' "$log"
grep -Fq 'J706F BIONIC PASS' "$log"
grep -F 'J706F ' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
