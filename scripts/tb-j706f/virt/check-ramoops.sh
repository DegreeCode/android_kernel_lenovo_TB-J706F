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
[[ $release =~ ^4\.14\.357[.-]revanta\.[0-9]{4}\.[0-9]{1,2}\.[0-9]+$ ]]
mode=${4:-dt}
profile=${5:-audit}
case "$profile" in
    audit) audit=1 ;;
    production) audit=0 ;;
    *) echo 'Expected audit or production' >&2; exit 2 ;;
esac
memory=3584
address=0x98000000
case "$mode" in
    dt|params) memory=1536 ;;
    pearl) address=0xfff00000 ;;
    override) ;;
    reusable|mapped|wrong-size|zero) address=0 ;;
    *) echo 'Unknown ramoops test mode' >&2; exit 2 ;;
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
    "-DEXPECT_AUDIT=$audit" "-DEXPECT_ADDRESS=$address" \
    "-DEXPECT_RELEASE=\"$release\"" "-DRUN_ID=\"$id\"" "$here/ramoops-init.c" -o init
cat >init.list <<'LIST'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/null 0666 0 0 c 1 3
nod /dev/kmsg 0600 0 0 c 1 11
file /init init 0755 0 0
LIST
gcc -O2 "$kernel/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn >initrd.gz

machine=virt,gic-version=2,virtualization=on
set -- -cpu cortex-a57 -smp 2 -m "$memory" -monitor none -display none \
    -nic none -kernel "$image" -initrd initrd.gz
args='rdinit=/init loglevel=7 panic=0 cma=32M enforcing=1 printk.devkmsg=on'
if ((audit)); then
    args+=" console=ttyAMA0 earlycon=pl011,0x9000000"
    set -- "$@" -serial stdio
else
    set -- "$@" -serial none
fi
timeout 15 qemu-system-aarch64 -machine "$machine,dumpdtb=guest.dtb" "$@" \
    -append "$args" >dump.log 2>&1
[[ $(fdtget -t s guest.dtb / compatible) == linux,dummy-virt ]]
[[ $(fdtget -t x guest.dtb / '#address-cells') == 2 ]]
[[ $(fdtget -t x guest.dtb / '#size-cells') == 2 ]]
[[ $(fdtget -t x guest.dtb /memory@40000000 reg) == "0 40000000 0 $(printf '%x' "$((memory << 20))")" ]]
if fdtget -l guest.dtb /reserved-memory &>/dev/null; then
    echo 'Unexpected reserved-memory. Require a fresh QEMU virt DT.' >&2
    exit 1
fi
root=/reserved-memory
fdtput -t s guest.dtb /chosen pearl-test-id "$id"
fdtput -c guest.dtb "$root"
fdtput -t x guest.dtb "$root" '#address-cells' 2
fdtput -t x guest.dtb "$root" '#size-cells' 2
fdtput guest.dtb "$root" ranges
if ((memory == 3584)); then
    # Only the synthetic virt bank [0x40000000,0x120000000) includes Pearl.
    fdtput -t s guest.dtb / compatible linux,dummy-virt qcom,sdmmagpiep
    # Provide the identity without probing a real board GPIO driver.
    fdtput -c guest.dtb /chosen/hardware-info
    fdtput -t s guest.dtb /chosen/hardware-info compatible lenovo,hardware_info
    node=$root/pstore_reserve_mem_region@fff00000
    fdtput -c guest.dtb "$node"
    fdtput -t s guest.dtb "$node" compatible removed-dma-pool
    size=100000
    if [[ $mode == wrong-size ]]; then size=80000; fi
    fdtput -t x guest.dtb "$node" reg 0 fff00000 0 "$size"
    if [[ $mode != mapped ]]; then fdtput guest.dtb "$node" no-map; fi
    if [[ $mode == reusable ]]; then fdtput guest.dtb "$node" reusable; fi
    if [[ $mode == zero ]]; then args+=' ramoops.mem_size=0'; fi
fi
if [[ $mode == dt ]]; then
    node=$root/ramoops@98000000
    fdtput -c guest.dtb "$node"
    fdtput -t x guest.dtb "$node" reg 0 98000000 0 100000
    fdtput -t s guest.dtb "$node" compatible ramoops
    for name in record console ftrace pmsg; do
        fdtput -t x guest.dtb "$node" "$name-size" 40000
    done
elif [[ $mode == params || $mode == override ]]; then
    node=$root/pearl-log@98000000
    fdtput -c guest.dtb "$node"
    fdtput -t x guest.dtb "$node" reg 0 98000000 0 100000
    fdtput guest.dtb "$node" no-map
    args+=' ramoops.mem_address=0x98000000 ramoops.mem_size=0x100000'
    for name in record console ftrace pmsg; do
        args+=" ramoops.${name}_size=0x40000"
    done
fi

# Keep both boots inside one QEMU instance to retain the synthetic RAM.
# A timeout or a second seed is a test failure, even if some lines match.
status=0
set -- qemu-system-aarch64 -machine "$machine" "$@" -dtb guest.dtb -append "$args"
if ((audit)); then
    timeout 90 "$@" >serial.log 2>&1 || status=$?
else
    # Production has no PL011. PID 1 checks the logs and powers off only
    # on success. Subscribe before starting the CPUs, keeping QMP open.
    timeout 90 python3 - "$@" -S -qmp stdio >serial.log 2>qemu.log <<'QMP' || status=$?
import subprocess
import sys

with subprocess.Popen(sys.argv[1:], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
    vm.stdin.write(b'{"execute":"qmp_capabilities"}\n{"execute":"cont"}\n')
    vm.stdin.flush()
    for line in vm.stdout:
        sys.stdout.buffer.write(line)
    sys.exit(vm.wait())
QMP
fi
python3 - "$status" "$release" "$mode" "$profile" <<'PY'
import json
import re
import sys
from pathlib import Path

lines = Path('serial.log').read_text(errors='replace').splitlines()
mode = sys.argv[3]
negative = mode in ('reusable', 'mapped', 'wrong-size', 'zero')
boots = 1 if negative else 2
if sys.argv[4:] == ['production']:
    messages = [json.loads(line) for line in lines]
    events = [(m['event'], m.get('data', {}).get('guest')) for m in messages
              if m.get('event') in ('RESET', 'SHUTDOWN')]
    expected = [('RESET', True)] * (boots - 1) + [('SHUTDOWN', True)]
    if int(sys.argv[1]) or events != expected or any('error' in m for m in messages):
        sys.exit('VIRT FAIL ramoops production')
    print('VIRT PASS ramoops production mode=' + mode)
    sys.exit(0)

events = [s for s in lines if s.startswith('VIRT ')]
expected = ['VIRT START ramoops', 'VIRT RAMOOPS fresh=1 seeded=1',
            'VIRT START ramoops', 'VIRT PASS ramoops prior=1 early=1 late=1 order=1']
if negative:
    expected = ['VIRT START ramoops', 'VIRT PASS ramoops unclaimed=1']
warnings = sum('WARNING: CPU:' in s and not re.search(
    r'drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+', s) for s in lines)
fatal = sum(bool(re.search('BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|CFI failure',
                           s)) for s in lines)
prefix = 'pearl-audit release=' + sys.argv[2] + ' stage='
# Each START ends that boot's kernel log. Keep the last partial segment
# to reject extra markers after the final START as well.
stage = re.compile(r'(?<!\S)' + re.escape(prefix) + r'((?:early|late)\S*)')
param = re.compile(r'(?<!\S)ramoops: using module parameters\s*$')
segments = []
stages = []
params = 0
for line in lines:
    if line == expected[0]:
        segments.append((stages, params))
        stages, params = [], 0
        continue
    matches = stage.findall(line)
    if matches:
        # Compare complete tokens and require separate, ordered records.
        stages.append(' '.join(matches))
    if param.search(line):
        params += 1
need_params = 1 if mode in ('params', 'pearl', 'override') else 0
if (int(sys.argv[1]) or events != expected or warnings or fatal or stages or params
        or segments != [(['early', 'late'], need_params)] * boots):
    # Do not print serial log contents, command lines or memory addresses.
    markers = [s for group, _ in segments for s in group] + stages
    param_boots = sum(count for _, count in segments) + params
    print('VIRT FAIL ramoops status=%s starts=%d seeds=%d early=%d late=%d warnings=%d fatal=%d module_boots=%d' %
          (sys.argv[1], len(segments), events.count(expected[1]), markers.count('early'),
           markers.count('late'), warnings, fatal, param_boots))
    for s in events:
        if re.fullmatch(r'VIRT FAIL ramoops step=[a-z_]+ errno=[0-9]+', s):
            print(s)
    sys.exit(1)
print(events[-1], 'mode=' + sys.argv[3])
PY
