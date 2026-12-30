#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Exercise compiler, assembler and linker selection in a disposable output root.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "${1:-$here/../../..}")
clang_dir=${CLANG_DIR:-${CLANG_TOOLCHAIN:-}}
if [[ -n ${TOOLCHAIN_ROOT:-} ]]; then
    tools=$(realpath -e "$TOOLCHAIN_ROOT")
    PATH="$tools/aarch64-linux-android-4.9/bin:$tools/arm-linux-androideabi-4.9/bin:$PATH"
    clang_dir=${clang_dir:-clang-r416183b}
fi
if [[ -n $clang_dir ]]; then
    if [[ $clang_dir != */* ]]; then
        clang_dir="${TOOLCHAIN_ROOT:?Set TOOLCHAIN_ROOT for a Clang revision or pass a path}/$clang_dir"
    fi
    clang_dir=$(realpath -e "$clang_dir")
    PATH="${clang_dir%/bin}/bin:$PATH"
fi
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
rel=$(realpath --relative-to="$out" "$src")
run() {
    make -sj4 -C "$out" -I"$rel" -f "$rel/Makefile" KBUILD_SRC="$rel" \
        ARCH=arm64 CLANG_TRIPLE=aarch64-linux-gnu- CC="${CHECK_CC:-clang.real}" \
        CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi- \
        "HOSTCFLAGS=-O2 -fcommon" LLVM_IAS="$ias" LD="$linker" "$@"
}
check_flag() {
    local actual=0
    if grep -qx "CONFIG_$1=y" "$out/.config"; then actual=1; fi
    [[ $actual == "$2" ]] || { echo "Unexpected CONFIG_$1 for LLVM_IAS=$ias LD=$linker" >&2; exit 1; }
}
profile() {
    ias=$1
    linker=$2
    if [[ ! -e "$out/.config" ]]; then run vendor/pearl_row_wifi-perf_defconfig; fi
    "$src/scripts/config" --file "$out/.config" --enable AS_IS_LLVM --enable LD_IS_LLD --disable CC_IS_CLANG
    run olddefconfig
    run silentoldconfig
    check_flag CC_IS_CLANG 1
    check_flag AS_IS_LLVM "$ias"
    if [[ $linker = ld.lld ]]; then
        check_flag LD_IS_LLD 1
    else
        check_flag LD_IS_LLD 0
    fi
    for key in CC AS LD; do
        grep -q "KBUILD_${key}_NAME" "$out/include/config/auto.conf.cmd"
    done
    if grep -q '^CONFIG_KBUILD_\(CC\|AS\|LD\)_NAME=' "$out/.config"; then exit 1; fi
    echo "Kconfig LLVM_IAS=$ias LD=$linker PASS"
}
profile 0 aarch64-linux-android-ld
profile 0 ld.lld
profile 1 aarch64-linux-android-ld
profile 1 ld.lld
