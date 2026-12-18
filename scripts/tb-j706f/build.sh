#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

profile=row
defconfig=pearl_row_wifi-perf_defconfig
export KBUILD_BUILD_TIMESTAMP='Mon Aug 28 13:45:16 CST 2023'
if [[ ${1:-} == --zui12 ]]; then
    shift
    profile=zui12
    defconfig=pearl_prc_wifi-perf_defconfig
    export KBUILD_BUILD_TIMESTAMP='Mon Jun 26 10:00:21 CST 2023'
fi
if (( $# < 1 || $# > 3 )); then
    echo "Usage: $0 [--zui12] BUILD_DIR [dtbs|full|verify] [ROW_ZIP_OR_ZUI_DIR]" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd -P)
src=$(realpath "$here/../..")
work=$(realpath -m "$1")
out="$work/out-$profile"
mode=${2:-full}
case "$mode" in
    dtbs|full|verify) ;;
    *) echo "Unknown build mode: $mode" >&2; exit 2 ;;
esac
if [[ "$work" == "$src" || "$work" == "$src/"* || "$work" == *[[:space:]:]* ]]; then
    echo 'Use a build directory outside the checkout without whitespace or colons.' >&2
    exit 1
fi
args=("$out")
if [[ $profile == zui12 ]]; then args+=(--zui12); fi
if [[ $# -eq 3 ]]; then args+=(--stock "$3"); fi
if [[ $mode == verify ]]; then
    exec python3 "$here/row.py" verify "${args[@]}"
fi

export LC_ALL=C TMPDIR="$work/tmp"
mkdir -p "$TMPDIR" "$out"
tc=${TOOLCHAIN_ROOT:-$work/tools}
export PATH="$tc/clang-r377782d/bin:$tc/aarch64-linux-android-4.9/bin:$tc/arm-linux-androideabi-4.9/bin:$PATH"
for tool in make gcc clang.real aarch64-linux-android-ld flex bison bc m4 dtc cpio xz gzip perl; do
    command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
done
rel=$(realpath --relative-to="$out" "$src")
export KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=localhost KBUILD_BUILD_VERSION=1
kmake=(make -j"${JOBS:-4}" -C "$out" -I"$rel" -f "$rel/Makefile" KBUILD_SRC="$rel"
       ARCH=arm64 CC=clang.real CLANG_TRIPLE=aarch64-linux-gnu-
       CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi-
       "DTC_FLAGS=-@ -H epapr" "HOSTCFLAGS=-O2 -fcommon"
       "KCFLAGS=-fdebug-prefix-map=$(dirname "$src")=." LOCALVERSION=+)
if [[ ! -f "$out/.config" || "$src/arch/arm64/configs/vendor/$defconfig" -nt "$out/.config" ]]; then
    "${kmake[@]}" "vendor/$defconfig"
fi
"${kmake[@]}" olddefconfig
"${kmake[@]}" qcom/sdmmagpie.dtb qcom/sdmmagpiep.dtb
python3 "$here/row.py" trees "${args[@]}"
if [[ $mode == full ]]; then
    "${kmake[@]}" Image.gz modules
    python3 "$here/row.py" verify "${args[@]}"
fi
