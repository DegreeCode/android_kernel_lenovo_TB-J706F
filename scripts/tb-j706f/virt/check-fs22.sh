#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Disposable ARM64 QEMU virt filesystem smoke suite. Never deploy this
# ramdisk to a physical board. Host only writes image files; guest mounts
# RAM-backed loop images and never touches a host mount or real disk.
set -euo pipefail
umask 077
export LC_ALL=C
here=$(cd "$(dirname "$0")" && pwd)
: "${NDK:?Set NDK to the Android NDK r25c root}"
image=$(realpath "${1:?Expected path to the verified ARM64 Image}")
cc="$(realpath "$NDK")/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
test -x "$cc"
tools=$(realpath "$here/../../..")

for tool in qemu-system-aarch64 mkfs.erofs fsck.erofs mkfs.f2fs \
            awk gcc gzip python3 timeout truncate; do
    command -v "$tool" >/dev/null || {
        echo "Missing required host tool: $tool" >&2
        exit 1
    }
done

erofs_version=$(mkfs.erofs --version 2>&1 | awk 'NR==1 {print $NF}')
if ! [[ $erofs_version =~ ^([0-9]+)\.([0-9]+) ]]; then
    echo "Cannot parse mkfs.erofs version: $erofs_version" >&2
    exit 1
fi
erofs_major=${BASH_REMATCH[1]}
erofs_minor=${BASH_REMATCH[2]}
if (( erofs_major < 1 || (erofs_major == 1 && erofs_minor < 8) )); then
    echo "mkfs.erofs 1.8 or newer required (found $erofs_version)" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"

flags=()
if [[ ${J706F_LOCKDEP:-n} == y ]]; then flags+=(-DJ706F_LOCKDEP); fi
"$cc" "${flags[@]}" -std=c11 -Wall -Wextra -Werror -O2 -static \
    "$here/fs22.c" "$here/fuse22.c" -o init

mkdir -p tree fixtures
python3 - <<'PY'
from pathlib import Path

def payload(size, seed):
    out = bytearray()
    i = 0
    while len(out) < size:
        line = (f"fs22 synthetic {seed:02d} {i:06d} "
                + "compressible RAM fixture pattern " * 2 + "\n")
        out.extend(line.encode())
        i += 1
    return bytes(out[:size])

files = {
    "alpha.txt": 131073,
    "beta.dat": 65537,
    "tiny.txt": 3001,
    "frag.bin": 100003,
}
for index, (name, size) in enumerate(files.items()):
    data = payload(size, index + 1)
    if name == "beta.dat":
        # Force non-contiguous deduplicated chunks across readahead.
        data = data[:8192] + data[:4096] + data[12288:]
    Path("tree", name).write_bytes(data)
    Path("fixtures", name).write_bytes(data)
Path("fixture-size").write_text(str(sum(files.values())) + "\n")
PY

# Standard compressed EROFS images.
mkfs.erofs -zlz4 -C4096 erofs-lz4.img tree
mkfs.erofs -zzstd -C4096 erofs-zstd.img tree
# Features requiring newer on-disk formats (compressed tail, fragments,
# and single-device chunked inodes with no --blobdev).
mkfs.erofs -zlz4 -C4096 -Eztailpacking erofs-ztail.img tree
mkfs.erofs -zlz4 -C4096 -Efragments erofs-fragments.img tree
mkfs.erofs --chunksize=4096 erofs-chunked.img tree
for img in erofs-lz4.img erofs-zstd.img erofs-ztail.img \
           erofs-fragments.img erofs-chunked.img; do
    fsck.erofs "$img"
done

# F2FS image with compression and casefold superblock features, UTF-8 12.1.
truncate -s 128M f2fs.img
mkfs.f2fs -f -O extra_attr,compression,casefold -C utf8 f2fs.img

# Static checks on generated images so a missing mkfs feature cannot turn
# an intended coverage test into an ordinary-image test.
python3 - <<'PY'
from pathlib import Path
import struct

def erofs_incompat(path):
    data = Path(path).read_bytes()
    assert len(data) >= 2048, path
    assert data[1024:1028] == struct.pack("<I", 0xE0F5E1E2), path
    return struct.unpack_from("<I", data, 1024 + 80)[0], data

for name, bit in (
    ("erofs-ztail.img", 0x10),
    ("erofs-fragments.img", 0x20),
    ("erofs-chunked.img", 0x04),
):
    feature, _ = erofs_incompat(name)
    assert feature & bit, (name, hex(feature))

feature, zstd_image = erofs_incompat("erofs-zstd.img")
algorithms = struct.unpack_from("<H", zstd_image, 1024 + 84)[0]
assert feature & 0x02 and algorithms & 0x08, (hex(feature), hex(algorithms))

raw_size = int(Path("fixture-size").read_text())
for name in ("erofs-lz4.img", "erofs-zstd.img"):
    assert Path(name).stat().st_size < raw_size, name

with Path("f2fs.img").open("rb") as f:
    block = f.read(4096)
assert len(block) == 4096
sb = block[1024:]
assert struct.unpack_from("<I", sb, 0)[0] == 0xF2F52010
feature = struct.unpack_from("<I", sb, 2180)[0]
encoding = struct.unpack_from("<H", sb, 2758)[0]
assert feature & 0x3000 == 0x3000, hex(feature)
assert encoding == 1, encoding
PY

cat >init.list <<'LIST'
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/null 0666 0 0 c 1 3
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /tmp 0755 0 0
dir /mnt 0755 0 0
dir /images 0755 0 0
dir /fixtures 0755 0 0
file /init init 0755 0 0
file /images/erofs-lz4.img erofs-lz4.img 0644 0 0
file /images/erofs-zstd.img erofs-zstd.img 0644 0 0
file /images/erofs-ztail.img erofs-ztail.img 0644 0 0
file /images/erofs-fragments.img erofs-fragments.img 0644 0 0
file /images/erofs-chunked.img erofs-chunked.img 0644 0 0
file /images/f2fs.img f2fs.img 0644 0 0
LIST
for name in alpha.txt beta.dat tiny.txt frag.bin; do
    echo "file /fixtures/$name tree/$name 0644 0 0" >>init.list
done

# No PL011 console in the production image. Route the disposable
# guest's standard streams to devkmsg before starting PID 1.
if [[ ${J706F_HEADLESS:-n} == y ]]; then
    echo 'nod /dev/guest-kmsg 0200 0 0 c 1 11' >>init.list
fi
gcc -O2 "$tools/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn >initrd.gz
sha256sum "$image"

status=0
if [[ ${J706F_HEADLESS:-n} == y ]]; then
    bash "$here/run-module-guest.sh" "$image" initrd.gz |
        sed -E 's/^\[ *[0-9]+[.][0-9]+\] //' | tee guest.log || status=$?
else
    timeout 240 qemu-system-aarch64 \
        -machine virt,gic-version=2,virtualization=on -cpu cortex-a57 \
        -smp 2 -m 1536 -monitor none -serial stdio -display none -no-reboot \
        -nic none -kernel "$image" -initrd initrd.gz \
        -append 'console=ttyAMA0 earlycon=pl011,0x9000000 rdinit=/init loglevel=5 panic=5 cma=32M enforcing=1' \
        | tee guest.log || status=$?
fi

if [[ ${J706F_LOCKDEP:-n} == y ]]; then
    grep -q '^VIRT PASS lockdep_start ' guest.log
    grep -q '^VIRT PASS lockdep_end ' guest.log
fi
python3 - "$status" <<'PY'
import re
import sys
from pathlib import Path

lines = Path("guest.log").read_text(errors="replace").splitlines()
expected = [
    "erofs_lz4", "erofs_zstd", "erofs_tail", "erofs_fragments",
    "erofs_chunked", "f2fs_features", "f2fs_lz4", "f2fs_casefold",
    "f2fs_zstd", "f2fs_remount", "incfs_mount", "incfs_features", "incfs_v2",
    "incfs_verity", "fuse_passthrough_aio_nowait",
]
done = [s for s in lines if re.fullmatch(
    r"VIRT DONE failures=[0-9]+ skips=[0-9]+", s)]
events = [s for s in lines if s.startswith("VIRT ")]
result = {}
fail_lines = []
for s in events:
    m = re.fullmatch(r"VIRT (PASS|FAIL|SKIP) (\S+) errno=([0-9]+)", s)
    if m:
        result[m.group(2)] = m.group(1)
        if m.group(1) != "PASS":
            fail_lines.append(s)
    elif s.startswith(("VIRT FAIL ", "VIRT SKIP ")):
        fail_lines.append(s)
missing = [name for name in expected if result.get(name) != "PASS"]
warnings = [
    s for s in lines
    if "WARNING: CPU:" in s and not re.search(
        r"drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+", s)
]
fatal = [
    s for s in lines
    if re.search(r"BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|"
                 r"CFI failure|possible circular locking|inconsistent lock state|releasing a pinned lock", s)
]
okay = (
    int(sys.argv[1]) == 0
    and done == ["VIRT DONE failures=0 skips=0"]
    and not missing
    and not fail_lines
    and not warnings
    and not fatal
)
if not okay:
    print("FS22 FAIL qemu=%s done=%d missing=%d failures=%d warnings=%d "
          "fatal=%d" % (sys.argv[1], len(done), len(missing),
                        len(fail_lines), len(warnings), len(fatal)))
    for s in fail_lines:
        print(s)
    for name in missing:
        print("VIRT MISSING %s" % name)
    sys.exit(1)
print("FS22 PASS tests=%d" % len(expected))
for s in events:
    if s.startswith(("VIRT F2FS ", "VIRT INCFS ")):
        print(s)
PY
