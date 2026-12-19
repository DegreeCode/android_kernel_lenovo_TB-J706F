#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build a synthetic logical partition and two encryption reference blocks.
set -euo pipefail
umask 077
ulimit -c 0
[[ $# -ge 1 && $# -le 2 ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath "$1")
dir=$(realpath -m "${2:-"$out/dm-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/guest.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
export TMPDIR="$tmp"
mkdir content
python3 -B - <<'PY'
from pathlib import Path
data = bytes((n * 37 + n // 4096 + 23) & 255 for n in range(700 * 1024 + 37))
Path('content/marker').write_bytes(data)
PY
mkfs.erofs -T 0 -b 4096 image.erofs content >erofs.log 2>&1 || { tail erofs.log; exit 1; }
"${HOSTCC:-cc}" -Wall -Werror -O2 "$here/vm-dm-xts.c" -lcrypto -o xts
python3 -B - <<'PY'
from hashlib import sha256
import os
from pathlib import Path
import subprocess

size = 4096
salt = os.urandom(32)


def hash_blocks(data):
    return b''.join(sha256(salt + data[i:i+size]).digest() for i in range(0, len(data), size))


content = Path('image.erofs').read_bytes()
if not 128 * size < len(content) <= 256 * size:
    raise ValueError('expected the EROFS marker to cross two linear extents')
data = content.ljust(256 * size, b'\0')
bottom = hash_blocks(data)
top = hash_blocks(bottom).ljust(size, b'\0')
root = hash_blocks(top)
assert len(bottom) == 8192 and len(root) == 32
Path('logical.img').write_bytes(data + top + bottom)
key = os.urandom(64)
plain = os.urandom(size) * 2
cipher = subprocess.check_output(['./xts'], input=key + plain)
assert len(cipher) == len(plain) and cipher[:size] != cipher[size:]
Path('xts.img').write_bytes(plain + cipher)
with open('data.h', 'x') as output:
    for name, value in (('DM_DIGEST', root), ('DM_SALT', salt), ('DM_TEST_KEY', key)):
        output.write(f'#define {name} "{value.hex()}"\n')
PY
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /volume 0755 0 0
dir /trace 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
file /logical.img logical.img 0400 0 0
file /xts.img xts.img 0400 0 0
SPEC
logs=()
for mode in ram ufs mcq; do
    flags=()
    opts=()
    if [[ $mode != ram ]]; then
        flags+=(-DTEST_UFS)
        opts+=("$mode")
    fi
    clang --target=aarch64-linux-gnu -fuse-ld=lld "${flags[@]}" -ffreestanding -fno-builtin \
        -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
        -I"$out/usr/include" -I. "$here/vm-dm.c" -o init
    "$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
    log="$dir/$mode.log"
    logs+=("$log")
    bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2 "${opts[@]}"
    grep -Fq 'J706F DM PASS' "$log"
    grep -Fq 'J706F PASS reject damaged data block' "$log"
    grep -Fq 'J706F PASS reject damaged hash tree' "$log"
    grep -Fq 'J706F PASS independent XTS ciphertext' "$log"
    if [[ $mode != ram ]]; then
        grep -Fq 'PASS UFS guest writes verified' "$log"
        grep -Fq 'dev_state: UFS_SLEEP_PWR_MODE, link_state: UIC_LINK_HIBERN8_STATE, err 0' "$log"
        grep -Fq 'dev_state: UFS_POWERDOWN_PWR_MODE, link_state: UIC_LINK_OFF_STATE, err 0' "$log"
        test "$(grep -Fc 'ufshcd_system_suspend:' "$log")" = 2
        test "$(grep -Fc 'ufshcd_system_resume:' "$log")" = 2
        test "$(grep -Fc 'J706F PASS encrypted readback after UFS wake' "$log")" = 2
        test "$(grep -Ec 'Resume caused by IRQ [0-9]+, rtc-pl031' "$log")" = 2
        grep -Eq 'ufshcd_profile_hibern8: .* enter: .*err 0' "$log"
        grep -Eq 'ufshcd_profile_hibern8: .* exit: .*err 0' "$log"
        if grep -E 'MCQ mode is disabled|failed to resume|Host init failed|I/O error, dev sd' \
            "$log"; then exit 1; fi
        if [[ $mode == mcq ]]; then
            grep -Fq 'MCQ configured' "$log"
        elif grep -Fq 'MCQ configured' "$log"; then
            exit 1
        fi
    fi
    echo "Guest storage model $mode"
    grep -E 'J706F (DM |PASS (dm-linear|reject damaged|independent XTS|default-key readback))' \
        "$log" | tr -d '\r'
done
sha256sum "$out/arch/arm64/boot/Image" "${logs[@]}" >"$dir/verified.sha256"
