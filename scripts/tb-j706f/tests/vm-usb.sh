#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# FFS and USBFS endpoints meet on a software-only dummy_hcd inside QEMU.
set -euo pipefail
umask 077
[[ $# -ge 1 && $# -le 2 ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$here/../../..")
out=$(realpath "$1")
dir=$(realpath -m "${2:-"$out/usb-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/bus.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
# Restrict the throwaway copy before signing it with this VM build's test key.
python3 -B - "$src/drivers/usb/gadget/udc/dummy_hcd.c" <<'PY'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_text()
entry = 'static int __init dummy_hcd_init(void)'
pos = data.index('if (usb_disabled())', data.index(entry))
guard = 'if (!of_machine_is_compatible("linux,dummy-virt"))\n\t\treturn -ENODEV;\n\t'
data = data[:pos] + guard + data[pos:]
Path('dummy_hcd.c').write_text(data.replace('#include <linux/module.h>',
                                          '#include <linux/module.h>\n#include <linux/of.h>', 1))
PY
printf 'obj-m := dummy_hcd.o\n' >Kbuild
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
llvm-strip --strip-debug -o test.ko dummy_hcd.ko
"$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
    "$out/certs/signing_key.x509" test.ko
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /config 0755 0 0
dir /ffs 0755 0 0
dir /imaging 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
file /test.ko test.ko 0400 0 0
SPEC
logs=()
for speed in high super; do
    opts=()
    if [[ $speed == super ]]; then opts+=(-DTEST_SS=1); fi
    clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
        -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
        "${opts[@]}" -I"$out/usr/include" "$here/vm-usb-init.c" -o init
    "$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
    log="$dir/$speed.log"
    logs+=("$log")
    bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2
    grep -Fq "J706F USB PASS $speed" "$log"
    test "$(grep -Fc 'J706F USB adb bulk echo x6' "$log")" = 5
    for marker in 'mtp bulk' 'ptp bulk' 'RNDIS init' 'NCM transfer'; do
        grep -Fq "J706F USB $marker" "$log"
    done
    grep -F 'J706F USB ' "$log" | tr -d '\r'
done
sha256sum "$out/arch/arm64/boot/Image" "${logs[@]}" >"$dir/verified.sha256"
