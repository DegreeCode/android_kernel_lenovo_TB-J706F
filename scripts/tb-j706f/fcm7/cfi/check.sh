#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run on the build VM after verification of all staged module signatures.
set -euo pipefail
umask 077
here=$(cd "$(dirname "$0")" && pwd)
: "${NDK:?set the NDK r25c path}"
kernel=$(realpath "${1:?kernel source root}")
out=$(realpath "${2:?kbuild output root}")
job=$(realpath "${3:?phase job with Image and stage}")
release=$(cat "$out/include/config/kernel.release")
[[ "$release" =~ ^4\.14\.357[.-]revanta\.[0-9]+\.[0-9]+\.[0-9]+$ ]]
test "$(cat "$job/passed")" = "$release"
cmp "$job/Image" "$out/arch/arm64/boot/Image"
mod="$job/stage/lib/modules/$release/kernel/kernel/kheaders.ko"
test -s "$mod"
grep -qFx 'CONFIG_MODULE_UNLOAD=y' "$out/.config"
grep -qFx 'CONFIG_IKHEADERS=m' "$out/.config"
python3 -B "$here/verify.py" "$out"
tmp=$(mktemp -d)
cd "$tmp"
"$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang" \
    -O2 -std=c11 -Wall -Wextra -Werror -static "-DEXPECT_RELEASE=\"$release\"" "$here/init.c" -o init
cat > init.list <<LIST
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/null 0666 0 0 c 1 3
file /init init 0755 0 0
file /kheaders.ko $mod 0400 0 0
LIST
gcc -O2 "$kernel/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn >initrd.gz
sha256sum "$job/Image"
timeout 120 qemu-system-aarch64 -machine virt,gic-version=2,virtualization=on -cpu cortex-a57 \
    -smp 2 -m 1536 -monitor none -serial stdio -display none -no-reboot -nic none \
    -kernel "$job/Image" -initrd initrd.gz \
    -append 'console=ttyAMA0 earlycon=pl011,0x9000000 rdinit=/init loglevel=5 panic=5 cma=32M' >guest.log 2>&1
grep '^VIRT ' guest.log || true
grep -q '^VIRT PASS protected_tasks' guest.log
grep -q '^VIRT PASS cross_module_load_callback_unload rounds=2' guest.log
if grep -Eiq 'BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|VIRT FAIL|VIRT SKIP|CFI failure|module verification failed|disagrees about version' guest.log; then
    echo "Guest runtime failure" >&2
    exit 1
fi
if grep 'WARNING: CPU:' guest.log | grep -qvE 'drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+'; then
    exit 1
fi
echo 'PASS arm64 SCS accounting and signed module callbacks'
