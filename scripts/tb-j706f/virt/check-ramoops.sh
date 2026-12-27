#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Standalone ARM64 QEMU guest only. No host RAM emulation file or physical DT.
set -euo pipefail
umask 077
export LC_ALL=C
here=$(cd "$(dirname "$0")" && pwd)
kernel=$(realpath "${1:?Expected kernel source root}")
image=$(realpath "${2:?Expected uncompressed Image}")
release=${3:?Expected exact Revanta kernel release}
[[ $release =~ ^4\.14\.357\.revanta\.[0-9]{4}\.[0-9]{1,2}\.[0-9]+$ ]]
mode=${4:-dt}
case "$mode" in
    dt|params) ;;
    *) echo 'Expected dt or params for the guest frontend' >&2; exit 2 ;;
esac
: "${NDK:?Set NDK to r25c root}"
cc="$(realpath "$NDK")/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
test -x "$cc"
for tool in qemu-system-aarch64 fdtget fdtput gcc python3 gzip timeout; do
    command -v "$tool" >/dev/null || { echo "Missing tool $tool" >&2; exit 1; }
done
# Fresh run ID is passed only as an unprinted DT property and compiled into
# this synthetic initrd. A kernel command line must never satisfy the check.
id=$(python3 -c 'import secrets; print(secrets.token_hex(8))')
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
"$cc" -O2 -std=c11 -Wall -Wextra -Werror -static \
    "-DEXPECT_RELEASE=\"$release\"" "-DRUN_ID=\"$id\"" "$here/ramoops-init.c" -o init
cat >init.list <<'LIST'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/null 0666 0 0 c 1 3
nod /dev/kmsg 0200 0 0 c 1 11
file /init init 0755 0 0
LIST
gcc -O2 "$kernel/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn >initrd.gz

machine=virt,gic-version=2,virtualization=on
options=(-cpu cortex-a57 -smp 2 -m 1536 -monitor none -serial stdio -display none
         -nic none -kernel "$image" -initrd initrd.gz)
args='console=ttyAMA0 earlycon=pl011,0x9000000 rdinit=/init loglevel=7 panic=0 cma=32M enforcing=1'
timeout 15 qemu-system-aarch64 -machine "$machine,dumpdtb=guest.dtb" "${options[@]}" \
    -append "$args" >dump.log 2>&1
[[ $(fdtget -t s guest.dtb / compatible) == linux,dummy-virt ]]
[[ $(fdtget -t x guest.dtb / '#address-cells') == 2 ]]
[[ $(fdtget -t x guest.dtb / '#size-cells') == 2 ]]
[[ $(fdtget -t x guest.dtb /memory@40000000 reg) == '0 40000000 0 60000000' ]]
if fdtget -l guest.dtb /reserved-memory &>/dev/null; then
    echo 'Unexpected reserved-memory. Require a fresh QEMU virt DT.' >&2
    exit 1
fi
# QEMU's only RAM bank spans [0x40000000,0xa0000000). Reserve a MiB
# well above boot inputs and below the upper CMA area, only in this guest.
root=/reserved-memory
if [[ $mode == dt ]]; then
    node=$root/ramoops@98000000
else
    # Reserve without a compatible binding. The synthetic module parameters
    # alone instantiate the platform device in this second configuration.
    node=$root/pearl-log@98000000
fi
fdtput -t s guest.dtb /chosen pearl-test-id "$id"
fdtput -c guest.dtb "$root"
fdtput -t x guest.dtb "$root" '#address-cells' 2
fdtput -t x guest.dtb "$root" '#size-cells' 2
fdtput guest.dtb "$root" ranges
fdtput -c guest.dtb "$node"
fdtput -t x guest.dtb "$node" reg 0 98000000 0 100000
if [[ $mode == dt ]]; then
    fdtput -t s guest.dtb "$node" compatible ramoops
    for name in record console ftrace pmsg; do
        fdtput -t x guest.dtb "$node" "$name-size" 40000
    done
else
    fdtput guest.dtb "$node" no-map
    args+=' ramoops.mem_address=0x98000000 ramoops.mem_size=0x100000'
    for name in record console ftrace pmsg; do
        args+=" ramoops.${name}_size=0x40000"
    done
fi

# Keep both boots inside one QEMU instance to retain the synthetic RAM.
# A timeout or a second seed is a test failure, even if some lines match.
status=0
timeout 90 qemu-system-aarch64 -machine "$machine" "${options[@]}" -dtb guest.dtb \
    -append "$args" >serial.log 2>&1 || status=$?
python3 - "$status" "$release" "$mode" <<'PY'
import re
import sys
from pathlib import Path

lines = Path('serial.log').read_text(errors='replace').splitlines()
events = [s for s in lines if s.startswith('VIRT ')]
expected = ['VIRT START ramoops', 'VIRT RAMOOPS fresh=1 seeded=1',
            'VIRT START ramoops', 'VIRT PASS ramoops prior=1 early=1 late=1 order=1']
warnings = sum('WARNING: CPU:' in s and not re.search(
    r'drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+', s) for s in lines)
fatal = sum(bool(re.search('BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|CFI failure',
                           s)) for s in lines)
prefix = 'pearl-audit release=' + sys.argv[2] + ' stage='
markers = [sum(prefix + stage in s for s in lines) for stage in ('early', 'late')]
param_boots = sum('ramoops: using module parameters' in s for s in lines)
if (int(sys.argv[1]) or events != expected or warnings or fatal or markers != [2, 2]
        or param_boots != (2 if sys.argv[3] == 'params' else 0)):
    # Do not print serial log contents, command lines or memory addresses.
    print('VIRT FAIL ramoops status=%s starts=%d seeds=%d early=%d late=%d warnings=%d fatal=%d module_boots=%d' %
          (sys.argv[1], events.count(expected[0]), events.count(expected[1]), *markers,
           warnings, fatal, param_boots))
    for s in events:
        if re.fullmatch(r'VIRT FAIL ramoops step=[a-z_]+ errno=[0-9]+', s):
            print(s)
    sys.exit(1)
print(events[-1], 'mode=' + sys.argv[3])
PY
