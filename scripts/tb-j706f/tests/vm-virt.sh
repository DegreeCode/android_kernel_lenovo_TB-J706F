#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Prepare the QEMU virt machine. Never attach a host disk, NIC or USB device.
set -euo pipefail
umask 077
[[ ( $# == 4 || $# == 5 ) && $4 =~ ^(2|4|8)$ ]] || exit 2
wrapper=()
if [[ $# == 5 ]]; then
    here=$(cd "$(dirname "$0")" && pwd)
    case "$5" in
        display) wrapper=(python3 -B "$here/vm-display.py") ;;
        ufs|mcq) wrapper=(python3 -B "$here/vm-ufs.py" "$5" "$PWD") ;;
        audio|module|power|q6|camera|touch|nvmem) ;;
        *) exit 2 ;;
    esac
fi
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
case "${5:-}" in
    audio|power|q6|camera|touch|nvmem|display) cat "$here/vm-$5.dtsi" >>cache.dtso ;;
esac
dtc -@ -I dts -O dtb -o cache.dtbo cache.dtso
fdtoverlay -i base.dtb -o virt.dtb cache.dtbo
if [[ ${5:-} == display || ${5:-} == nvmem ]]; then
    # Supply the identity mapping once the real parent cell sizes are known.
    test "$(fdtget -tu virt.dtb / '#address-cells' / '#size-cells')" = $'2\n2'
    fdtput virt.dtb /reserved-memory ranges
elif [[ ${5:-} == touch ]]; then
    gpio=$(fdtget -tx virt.dtb /pl061@9030000 phandle)
    fdtput -tx virt.dtb /virtual-touch/touchscreen@5d reset-gpios "$gpio" 0 1
    fdtput -tx virt.dtb /virtual-touch/touchscreen@5d enable-gpios "$gpio" 1 0
elif [[ ${5:-} == camera ]]; then
    gpio=$(fdtget -tx virt.dtb /pl061@9030000 phandle)
    # GPIO 3 already belongs to the virtual power key.
    pins=(36 3f 10 2d)
    lines=(0 1 2 4)
    for i in 0 1 2 3; do
        fdtput -tx virt.dtb "/virtual-camera/camera@${pins[$i]}" reset-gpios "$gpio" "${lines[$i]}" 1
    done
elif [[ ${5:-} == audio ]]; then
    gpio=$(fdtget -tx virt.dtb /pl061@9030000 phandle)
    for i in 0 1 2 3; do
        fdtput -tx virt.dtb "/amp-bank/amplifier@4$i" reset-gpios "$gpio" 0 1
    done
fi
if [[ ${5:-} == nvmem ]]; then
    # Synthetic constants in guest RAM only. There is no host device mapping.
    vm+=(-device loader,addr=0x97000000,data=0xa5a5a5a5,data-len=4
         -device loader,addr=0x97001000,data=0xa5a5a1a5,data-len=4)
    index=0
    for word in a005a5a5 b005a5a5 b245a5a5 b4e5a5a5 b585a5a5 bfe5a5a5; do
        addr=$(printf '0x%x' "$((0x970021a0 + 4 * index))")
        vm+=(-device "loader,addr=$addr,data=0x$word,data-len=4")
        index=$((index + 1))
    done
fi
args='console=ttyAMA0 rdinit=/init panic=1 ramdisk_size=131072'
# The module check must prove the kernel policy independently of boot arguments.
if [[ ${5:-} != module && ${5:-} != power ]]; then args+=' module.sig_enforce=1'; fi
limit=210
config="${image%/arch/arm64/boot/Image}/.config"
if [[ -f $config ]] && grep -qx CONFIG_KASAN_GENERIC=y "$config" &&
        grep -qx CONFIG_PROVE_LOCKING=y "$config"; then
    limit=1200
fi
timeout "$limit" "${wrapper[@]}" "${vm[@]}" -no-reboot -serial stdio -dtb virt.dtb -kernel "$image" \
    -initrd "$archive" -append "$args" \
    >"$log" 2>&1 || { tail -n 15 "$log" >&2; exit 1; }
grep -Fq "smp: Brought up 1 node, $nr CPUs" "$log"
grep -Fq 'Loaded X.509 cert' "$log"
if grep -Eq 'Problem (parsing|loading) in-kernel X.509' "$log"; then
    echo 'Failed to load a complete certificate list' >&2
    exit 1
fi
if grep -Eq 'Unable to detect cache hierarchy|Kernel panic|Oops:|WARNING: CPU:|BUG: |KASAN:|UBSAN:|possible (circular|recursive) locking|suspicious RCU|J706F FAIL' \
        "$log"; then
    tail -n 25 "$log" >&2; exit 1
fi
