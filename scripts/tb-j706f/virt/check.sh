#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Private ARM64 virt guest. Never deploy this ramdisk to a physical board.
set -euo pipefail
umask 077
here=$(cd "$(dirname "$0")" && pwd)
: "${NDK:?Set NDK to the Android NDK r25c root}"
image=$(realpath "${1:?Expected path to the verified ARM64 Image}")
cc="$(realpath "$NDK")/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
if [[ -n "${J706F_BPF_OBJECTS:-}" ]]; then
    objects=$(realpath "$J706F_BPF_OBJECTS")
fi
tools=$(realpath "$here/../../..")
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
export LC_ALL=C
mkdir -p include/linux
cp "$tools"/include/uapi/linux/{close_range,dma-buf,dma-heap,memfd}.h \
    include/linux/
flags=(-std=c11 -Wall -Wextra -Werror -O2 -static -Iinclude)
units=("$here/init.c" "$here/netcheck.c" "$here/maptest.c" "$here/phase3test.c")
if [[ -n "${J706F_BPF_OBJECTS:-}" ]]; then
    suite="$here/../lineage24"
    python3 -B "$suite/platform/check_elf.py" "$objects/bpfRingbufProg.bpf" ringtest-object.h
    python3 -B "$suite/objects/qa/check_elf.py" "$objects"
    python3 -B "$suite/objects/runtime/generate.py" "$objects" object-fixture.h
    cp "$tools"/include/uapi/linux/{bpf.h,bpf_common.h,btf.h} include/linux/
    flags+=(-DJ706F_ANDROID17_OBJECTS -I.)
    units+=("$suite/btf/btftest.c" "$suite/socket/socktest.c"
            "$suite/platform/ringtest.c" "$suite/objects/runtime/objecttest.c"
            "$suite/objects/runtime/traffic.c")
fi
if [[ ${J706F_FCM7:-n} == y ]]; then
    memory="$here/../fcm7/guest"
    mkdir -p include/linux/android
    cp "$tools"/include/uapi/linux/{openat2,time_types,stat,userfaultfd,wireguard}.h include/linux/
    cp "$tools"/include/uapi/linux/android/{binder,binderfs}.h include/linux/android/
    "${cc%/*}/armv7a-linux-androideabi30-clang" "${flags[@]}" "$here/compat32.c" -o compat32
    units+=("$here/phase22test.c" "$here/binderstress.c" "$here/mmstress.c" "$here/wgtunnel.c")
    flags+=(-DJ706F_FCM7)
    if [[ ${J706F_HEADLESS:-n} == y ]]; then
        [[ ${J706F_LOCKDEP:-n} == n ]] || exit 2
        flags+=(-DJ706F_HEADLESS)
    fi
    if [[ ${J706F_LOCKDEP:-n} == y ]]; then
        flags+=(-DJ706F_LOCKDEP)
    fi
    units+=("$memory"/{movetest,sampling,mmtest,uffdtest,unix_dgram}.c)
    secilc -c 33 -U deny -o guest.policy -f /dev/null "$memory/guest.cil"
    # Older host secilc lacks the name of Android's memfd_class bit.
    # Set it only in this disposable fixture, after checking the entire
    # policy header and its one-word open_perms capability bitmap.
    python3 - <<'GUEST'
from pathlib import Path
import struct
p = Path("guest.policy")
policy = bytearray(p.read_bytes())
header = struct.pack("<II8s8IQ", 0xf97cff8c, 8, b"SE Linux", 33, 0, 8, 9,
                     64, 64, 1, 0, 1 << 1)
if not policy.startswith(header):
    raise SystemExit("Unexpected SELinux fixture header or capabilities")
struct.pack_into("<Q", policy, len(header) - 8, (1 << 1) | (1 << 13))
p.write_bytes(policy)
GUEST
fi
"$cc" "${flags[@]}" -o init "${units[@]}"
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
if [[ ${J706F_FCM7:-n} == y ]]; then
    echo 'file /compat32 compat32 0755 0 0' >>init.list
    echo 'file /guest.policy guest.policy 0400 0 0' >>init.list
fi
# No PL011 console in the production image. Route the disposable
# guest's standard streams to devkmsg before starting PID 1.
if [[ ${J706F_HEADLESS:-n} == y ]]; then
    echo 'nod /dev/guest-kmsg 0200 0 0 c 1 11' >>init.list
fi
gcc -O2 "$tools/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn >initrd.gz
sha256sum "$image"
if [[ ${J706F_HEADLESS:-n} == y ]]; then
    bash "$here/run-module-guest.sh" "$image" initrd.gz |
        sed -E 's/^\[ *[0-9]+[.][0-9]+\] //' | tee guest.log
else
    timeout 240 qemu-system-aarch64 -machine virt,gic-version=2,virtualization=on -cpu cortex-a57 \
        -smp 2 -m 1536 -monitor none -serial stdio -display none -no-reboot -nic none \
        -kernel "$image" -initrd initrd.gz \
        -append 'console=ttyAMA0 earlycon=pl011,0x9000000 rdinit=/init loglevel=5 panic=5 cma=32M enforcing=1' | tee guest.log
fi
grep -q '^VIRT DONE failures=0 skips=0' guest.log
grep -q '^VIRT PASS phase3 ' guest.log
if [[ -n "${J706F_BPF_OBJECTS:-}" ]]; then
    for test in ringtest btftest objecttest socktest; do
        grep -q "^VIRT PASS $test " guest.log
    done
    grep -q '^VIRT PLATFORM skfilter_ringbuf_test records=257 wrap=ok' guest.log
    grep -q '^VIRT CONNECTIVITY JIT=27' guest.log
    grep -q '^VIRT CONNECTIVITY attached=14 detached=14' guest.log
fi
if [[ ${J706F_FCM7:-n} == y ]]; then
    audit=(move_tables kfence)
    if [[ ${J706F_HEADLESS:-n} == y ]]; then
        audit=(move_data)
        grep -q '^kfence: initialized - using ' guest.log
        grep -q '^VIRT AUDIT_ONLY move_counters kfence_counters' guest.log
    fi
    for test in memory_pressure "${audit[@]}" uffd unix_dgram phase22 wgtunnel \
                binderstress mmstress phase22_uffd; do
        grep -q "^VIRT PASS $test " guest.log
    done
    grep -q '^VIRT PHASE22 policy=33 memfd_class=13 write=ok read=denied' guest.log
    grep -q '^VIRT COMPAT32 openat2 epoll_pwait2 ok' guest.log
    grep -q '^VIRT PHASE22 uffd_move=tested' guest.log
    grep -q '^VIRT WGTUNNEL .*handshakes=2 .*step=ok errno=0' guest.log
    grep -q '^VIRT BINDERSTRESS rounds=32 ' guest.log
    grep -q '^VIRT MMSTRESS move=64 continue=64 dontunmap=64 total=192 failures=0' guest.log
    if [[ ${J706F_LOCKDEP:-n} == y ]]; then
        grep -q '^VIRT PASS psi_reopen ' guest.log
        grep -q '^VIRT PASS lockdep_start ' guest.log
        grep -q '^VIRT PASS lockdep_end ' guest.log
        if grep -Eiq 'possible circular locking|inconsistent lock state|sleeping function called from invalid context|turning off the locking correctness validator' guest.log; then
            exit 1
        fi
    fi
fi
if grep -Eq 'BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|VIRT FAIL|VIRT SKIP|CFI failure' guest.log; then
    echo "Guest kernel or functional failure" >&2
    exit 1
fi
# virt lacks the Qualcomm socinfo shared memory. Report all warnings and
# fail if any other site is involved. No exception applies to the tablet.
grep 'WARNING: CPU:' guest.log || true
if grep 'WARNING: CPU:' guest.log | grep -vE 'drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+'; then
    exit 1
fi
