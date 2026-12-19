#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Build an Android 17 ACK development kernel. No image installation or device IO.
set -euo pipefail
[[ $# -ge 1 && $# -le 2 ]] || {
    echo "Usage: $0 OUT [config|dtbs|full|verify|vm]" >&2; exit 2
}
here=$(cd "$(dirname "$0")" && pwd -P)
src=$(realpath "$here/../..")
out=$(realpath -m "$1")
mode=${2:-full}
[[ $out != "$src" && $out != "$src/"* && $out != *[[:space:]:]* ]] ||
    { echo 'Choose an output directory outside the source tree without whitespace or colons.' >&2; exit 2; }
case "$mode" in config|dtbs|full|verify|vm) ;; *) echo 'Unknown build mode' >&2; exit 2;; esac
export ARCH=arm64 LLVM=1 LC_ALL=C PYTHONDONTWRITEBYTECODE=1
export KBUILD_GENDWARFKSYMS_STABLE=1
export LOCALVERSION= KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=localhost KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_TIMESTAMP='2026-12-19 00:00:00 UTC'
export TMPDIR="${TMPDIR:-$out/tmp}"
mkdir -p "$out" "$TMPDIR"
cd "$src"
check=(python3 -B "$here/check.py" "$out")
if [[ "$mode" == verify || "$mode" == vm ]]; then
    "${check[@]}"
    if [[ "$mode" == vm ]]; then
        bash "$here/tests/vm.sh" "$out"
    else
        board="$out/arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dtb"
        python3 -B "$here/tests/module-abi.py" "$out"
        python3 -B "$here/tests/board-negative.py" "$board" "$out/tests"
        python3 -B "$here/tests/usb-c.py" "$out/tests" \
            --object "$out/drivers/usb/typec/qcom-pm6150-cc.o"
        python3 -B "$here/tests/qusb2.py" "$board" "$out/tests"
        python3 -B "$here/tests/pm6150.py" "$out/tests" \
            --object "$out/drivers/power/supply/qcom_pm6150_usbin.o"
        python3 -B "$here/tests/ac108.py" "$out/tests" \
            --object "$out/sound/soc/codecs/tb-j706f-ac108.o"
        python3 -B "$here/tests/qmp-ufs.py" \
            "$out/drivers/phy/qualcomm/phy-qcom-qmp-ufs.o" --host "$out/drivers/ufs/host/ufs-qcom.o"
        python3 -B "$here/tests/qmp-combo.py" \
            --object "$out/drivers/phy/qualcomm/phy-qcom-qmp-combo.o"
    fi
    exit 0
fi
configs="$src/arch/arm64/configs"
version=$(grep '^CONFIG_LOCALVERSION=' "$configs/tb-j706f.fragment")
if [[ -s "$out/.config" ]] && ! grep -Fxq "$version" "$out/.config"; then
    if ! grep -Exq -e 'CONFIG_LOCALVERSION="(-android17-6)?-tb-j706f"' \
            -e 'CONFIG_LOCALVERSION="-android17-6-revanta-[0-9]{2}\.(0[1-9]|1[0-2])\.[1-9][0-9]*"' \
            "$out/.config"; then
        echo 'Use an output directory dedicated to the TB-J706F Android 17 kernel.' >&2
        exit 1
    fi
    if [[ $mode != full && ( -e "$out/modules.order" || -e "$out/arch/arm64/boot/Image" ) ]]; then
        echo 'Use a fresh directory or rebuild the kernel and modules with full.' >&2
        exit 1
    fi
fi
make_cmd=(make -j"${JOBS:-4}" O="$out")
(cd "$out"; "$src/scripts/kconfig/merge_config.sh" -m "$configs/gki_defconfig" \
    "$configs/tb-j706f.fragment" >merge-config.log)
"${make_cmd[@]}" olddefconfig
"${make_cmd[@]}" include/generated/utsrelease.h
"${check[@]}" --config-only
if [[ "$mode" == config ]]; then exit 0; fi
dtb=qcom/sm7150-lenovo-tb-j706f.dtb
if [[ "$mode" == dtbs ]]; then
    "${make_cmd[@]}" "$dtb"
    "${check[@]}" --dtbs-only
else
    "${make_cmd[@]}" "$dtb" Image.gz modules
    "${check[@]}"
fi
