#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepare the QEMU virt machine. Never attach a host disk, NIC or USB device.
set -euo pipefail
umask 077
[[ $# == 4 && $4 =~ ^(2|4|8)$ ]] || exit 2
image=$(realpath "$1")
archive=$(realpath "$2")
log=$(realpath -m "$3")
nr=$4
tmp=$(mktemp -d "${TMPDIR:-$(dirname "$log")}/virt.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
vm=(qemu-system-aarch64 -M virt,gic-version=3 -accel tcg -cpu max
    -m 1536M -smp "$nr" -nodefaults -no-user-config -display none -nic none)
# QEMU max reports split L1 and unified L2 caches. The generated virt
# FDT omits the shared L2 link. This overlay is for the VM only.
timeout 30 "${vm[@]}" -machine dumpdtb=base.dtb >/dev/null 2>&1
test "$(fdtget -ts base.dtb / compatible)" = linux,dummy-virt
cat >cache.dtso <<'DTS'
/dts-v1/;
/plugin/;
&{/cpus/cpu@0} {
    next-level-cache = <&l2>;
    l2: l2-cache {
        compatible = "cache";
        cache-level = <2>;
        cache-unified;
    };
};
DTS
for ((i=1; i<nr; i++)); do
    [[ $(fdtget -tu base.dtb "/cpus/cpu@$i" reg) = "$i" ]]
    printf '&{/cpus/cpu@%d} { next-level-cache = <&l2>; };\n' "$i" >>cache.dtso
done
dtc -@ -I dts -O dtb -o cache.dtbo cache.dtso
fdtoverlay -i base.dtb -o virt.dtb cache.dtbo
args='console=ttyAMA0 rdinit=/init panic=1 ramdisk_size=131072 module.sig_enforce=1'
timeout 210 "${vm[@]}" -no-reboot -serial stdio -dtb virt.dtb -kernel "$image" \
    -initrd "$archive" -append "$args" \
    >"$log" 2>&1 || { tail -n 15 "$log" >&2; exit 1; }
grep -Fq "smp: Brought up 1 node, $nr CPUs" "$log"
grep -Fq 'Loaded X.509 cert' "$log"
if grep -Eq 'Problem (parsing|loading) in-kernel X.509' "$log"; then
    echo 'Failed to load a complete certificate list' >&2
    exit 1
fi
if grep -Eq 'Unable to detect cache hierarchy|Kernel panic|Oops:|WARNING: CPU:|BUG: |J706F FAIL' \
        "$log"; then
    tail -n 25 "$log" >&2; exit 1
fi
