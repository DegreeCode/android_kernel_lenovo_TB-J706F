#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# No host block or USB devices. QEMU receives only a kernel and synthetic RAM files.
set -euo pipefail
umask 077
ulimit -c 0
out=$(realpath "${1:?kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
logs=$(realpath -m "${2:-"$out/storage-tests"}")
mkdir -p "$logs"
tmp=$(mktemp -d "$logs/guest.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp" PYTHONDONTWRITEBYTECODE=1
cd "$tmp"
mkdir content
python3 -B - <<'PY'
from pathlib import Path
from hashlib import sha256
import struct

data = bytes((i * 17 + i // 4096 + 7) & 255 for i in range(3*4096+37))
Path('content/probe').write_bytes(data)
# For four data pages, the SHA-256 Merkle tree has one tree block.
leaves = [sha256(data[i:i+4096].ljust(4096, bytes(1))).digest()
          for i in range(0, len(data), 4096)]
root = sha256(b''.join(leaves).ljust(4096, bytes(1))).digest()
descriptor = struct.pack('<4BIQ64s32x144x', 1, 1, 12, 0, 0, len(data), root)
assert len(descriptor) == 256
digest = ', '.join(map(str, sha256(descriptor).digest()))
Path('expected.h').write_text('static const unsigned char expected[] = {' + digest + '};\n')
PY
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I"$out/usr/include" -include expected.h "$here/vm-storage.c" -o init
truncate -s 48M ext4.img
truncate -s 128M f2fs.img
mke2fs -q -F -t ext4 -b 4096 -L vm-ext4 -O encrypt,verity ext4.img
mkfs.f2fs -f -O extra_attr,inode_checksum,sb_checksum,encrypt,verity \
    -l vm-f2fs f2fs.img >mkfs.log 2>&1 || {
    tail -n 15 mkfs.log >&2; exit 1;
}
mkfs.erofs -T 0 -zlz4 erofs.img content >erofs.log 2>&1 || {
    tail -n 15 erofs.log >&2;exit 1;
}
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /volume 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
SPEC
python3 -B - <<'PY'
from pathlib import Path
import struct
with open('spec', 'a') as spec:
    for minor, name in enumerate(('ext4', 'f2fs', 'erofs')):
        with open(name + '.img', 'rb') as image, open(name + '.seed', 'xb') as seed:
            block = 0
            while page := image.read(4096):
                if page != bytes(4096):
                    seed.write(struct.pack('<I4096s', block, page))
                block += 1
        print(f'file /{name}.seed {name}.seed 0400 0 0', file=spec)
        print(f'nod /ram{minor} 0600 0 0 b 1 {minor}', file=spec)
PY
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$logs/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 4
if ! grep -q 'J706F STORAGE PASS' "$log"; then
    tail -n 35 "$log" >&2;exit 1
fi
grep -Fq 'J706F METADATA PASS' "$log"
grep -Fq 'J706F ICE-v1 policy' "$log"
grep -E -e '^J706F (METADATA|ICE-v1|STORAGE)' \
    -e '^J706F PASS (ext4|f2fs|erofs|digest after|key evicted|plaintext|sealed)' \
    "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$logs/verified.sha256"
