#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Private ARM64 virt guest. Never deploy this ramdisk to a physical board.
set -euo pipefail
umask 077
here=$(cd "$(dirname "$0")" && pwd)
: "${NDK:?Set NDK to the Android NDK r25c root}"
image=$(realpath "${1:?Expected path to the verified ARM64 Image}")
cc="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
tools=$(realpath "$here/../../..")
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
export LC_ALL=C
flags=(-std=c11 -Wall -Wextra -Werror -O2 -static)
"$cc" "${flags[@]}" -o init "$here/init.c" "$here/netcheck.c" "$here/maptest.c"
# In the guest CMA comes from the command line instead of the Pearl DT.
sed 's@/dev/dma_heap/linux,cma@/dev/dma_heap/reserved@g' "$here/../compat-probe.c" >probe.c
"$cc" "${flags[@]}" -o probe probe.c
mkdir tree
python3 - <<'PY'
from pathlib import Path
data = b'0123456789abcdef' * 1536
payload = b''.join(str(i).encode() + b' tested boundary ' + data for i in range(98))
Path('tree/payload').write_bytes(payload)
Path('expected').write_bytes(payload)
PY
mkfs.erofs -zlz4 -C4096 erofs.img tree
fsck.erofs erofs.img
test "$(stat -c %s erofs.img)" -lt "$(stat -c %s expected)"
cat >init.list <<'LIST'
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/null 0666 0 0 c 1 3
file /init init 0755 0 0
file /probe probe 0755 0 0
file /expected expected 0644 0 0
file /erofs.img erofs.img 0644 0 0
LIST
gcc -O2 "$tools/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn >initrd.gz
sha256sum "$image"
timeout 240 qemu-system-aarch64 -machine virt,gic-version=2,virtualization=on -cpu cortex-a57 \
    -smp 2 -m 1536 -monitor none -serial stdio -display none -no-reboot -nic none \
    -kernel "$image" -initrd initrd.gz \
    -append 'console=ttyAMA0 earlycon=pl011,0x9000000 rdinit=/init loglevel=5 panic=5 cma=32M' | tee guest.log
grep -q '^VIRT DONE failures=0 skips=0' guest.log
if grep -Eq 'BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|VIRT FAIL|VIRT SKIP' guest.log; then
    echo "Guest kernel or functional failure" >&2
    exit 1
fi
# virt lacks the Qualcomm socinfo shared memory. Report all warnings and
# fail if any other site is involved. No exception applies to the tablet.
grep 'WARNING: CPU:' guest.log || true
if grep 'WARNING: CPU:' guest.log | grep -vE 'drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+'; then
    exit 1
fi
