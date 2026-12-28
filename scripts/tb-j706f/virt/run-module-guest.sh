#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run the production Image without adding PL011 or the board audit driver.
# The guest's only output channel is a fresh, emulated ramoops console.
set -euo pipefail
umask 077
export LC_ALL=C
image=$(realpath "${1:?Expected Image}")
initrd=$(realpath "${2:?Expected disposable guest initramfs}")
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"

machine=virt,gic-version=2,virtualization=on
args=(-cpu cortex-a57 -smp 2 -m 1536 -monitor none -serial none -display none
      -no-reboot -nic none -kernel "$image" -initrd "$initrd"
      -append 'rdinit=/init loglevel=8 panic=5 cma=32M enforcing=1 initcall_debug=1 printk.devkmsg=on')
timeout 20 qemu-system-aarch64 -machine "$machine,dumpdtb=guest.dtb" "${args[@]}" >dump.log 2>&1
[[ $(fdtget -t s guest.dtb / compatible) == linux,dummy-virt ]]
[[ $(fdtget -t x guest.dtb /memory@40000000 reg) == '0 40000000 0 60000000' ]]
root=/reserved-memory
node=$root/ramoops@98000000
fdtput -c guest.dtb "$root"
fdtput -t x guest.dtb "$root" '#address-cells' 2
fdtput -t x guest.dtb "$root" '#size-cells' 2
fdtput guest.dtb "$root" ranges
fdtput -c guest.dtb "$node"
fdtput -t x guest.dtb "$node" reg 0 98000000 0 200000
fdtput -t s guest.dtb "$node" compatible ramoops
fdtput -t x guest.dtb "$node" record-size 100000
fdtput -t x guest.dtb "$node" console-size 100000
status=0
timeout 180 qemu-system-aarch64 -machine "$machine,memory-backend=ram" \
    -object memory-backend-file,id=ram,size=1536M,mem-path="$tmp/ram",share=on \
    "${args[@]}" -dtb guest.dtb || status=$?
python3 - <<'PY'
import struct
import sys

# One MiB of records precedes the console. Reject wrap or a partial log.
with open("ram", "rb") as f:
    f.seek(0x98000000 - 0x40000000 + 0x100000)
    magic, start, length = struct.unpack("<III", f.read(12))
    if magic != 0x43474244 or not 0 < length < 0x100000 - 12 or start != length:
        raise SystemExit("Missing or truncated guest ramoops console")
    sys.stdout.buffer.write(f.read(length))
PY
exit "$status"
