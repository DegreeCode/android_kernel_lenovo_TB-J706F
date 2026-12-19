#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Only the VM loads this module. Never install it on a host or Android device.
set -euo pipefail
umask 077
[[ ( $# -ge 1 && $# -le 3 ) || ( $# == 4 && $3 == --camera ) ]] || exit 2
out=$(realpath "${1:?kernel output directory}")
here=$(cd "$(dirname "$0")" && pwd)
dir=$(realpath -m "${2:-"$out/module-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/mock.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
mode=module
flags=()
name=vm-bq27541
marker='J706F GAUGE PASS no register writes on virtual bus'
if [[ ${3:-} == --power ]]; then
    mode=power
    flags=(-DVM_POWER)
    name=vm-power
    marker='J706F POWER PASS 12 USB and battery states'
elif [[ ${3:-} == --nvmem ]]; then
    mode=nvmem
    name=vm-nvmem
    marker='J706F NVMEM PASS'
elif [[ ${3:-} == --touch ]]; then
    mode=touch
    name=vm-touch
    marker='J706F TOUCH PASS'
elif [[ ${3:-} == --camera ]]; then
    mode=camera
    name=vm-camera
    marker='J706F CAMERA PASS 8 PM8009 votes'
    cp "$here/../../../drivers/regulator/qcom-rpmh-regulator.c" .
    cp "$here/../../../drivers/media/i2c/tb-j706f-camera.c" .
    python3 -B "$here/vm-camera.py" "${4:?expected a local profile directory}"
elif [[ ${3:-} == --q6 ]]; then
    mode=q6
    name=vm-q6
    marker='J706F Q6 PASS 64 start and stop sequences'
    cp "$here/../../../drivers/remoteproc/qcom_q6v5.h" .
elif [[ $# == 3 ]]; then
    [[ $3 == /* ]] || exit 2
    name=vm-firmware
    marker='J706F FIRMWARE PASS 84 files, 5 split images in virtual RAM'
    python3 -B "$here/vm-firmware.py" "$3"
fi
cp "$here/$name.c" .
printf 'obj-m := %s.o\n' "$name" > Kbuild
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
llvm-strip --strip-debug -o unsigned.ko "$name.ko"
cp unsigned.ko signed.ko
"$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
    "$out/certs/signing_key.x509" signed.ko
clang "${flags[@]}" --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    "-DVM_MODULE=\"${name//-/_}\"" -I"$out/usr/include" "$here/vm-module-init.c" -o init
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
file /unsigned.ko unsigned.ko 0400 0 0
file /signed.ko signed.ko 0400 0 0
SPEC
if [[ -e firmware-spec ]]; then cat firmware-spec >>spec; fi
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2 "$mode"
grep -Fq "$marker" "$log"
if [[ $mode == power ]]; then
    grep -q 'J706F ADC PASS 196608' "$log"
    grep -q 'J706F SYSFS PASS 19 power attributes' "$log"
elif [[ $mode == camera ]]; then
    grep -q 'J706F RAW10 PASS 4 modules, 610 register writes, 627 negative tests' "$log"
    grep -q 'J706F CAMPM PASS active detach, 13 power failures, 2203 changed bytes' "$log"
    test "$(grep -c 'Stop failed (-5), forcing power off' "$log")" = 4
elif [[ $mode == touch ]]; then
    grep -q 'J706F CONTACTS PASS 64' "$log"
    grep -q 'J706F RECOVERY PASS four' "$log"
    grep -q 'J706F DOZE PASS' "$log"
elif [[ $name == vm-bq27541 ]]; then
    grep -q 'J706F GAUGE PASS 32 cable events' "$log"
    grep -q 'J706F GAUGE PASS two thermal flags' "$log"
fi
grep -Fq 'J706F MODULE PASS' "$log"
grep -F 'J706F ' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
