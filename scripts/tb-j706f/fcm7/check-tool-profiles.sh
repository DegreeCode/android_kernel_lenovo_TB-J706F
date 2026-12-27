#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Colab only. Exercise compiler, assembler and linker selection in a disposable output root.
set -euo pipefail
src=$(realpath "${1:-/content/k}")
tools="${TOOLCHAIN_ROOT:-/content/build/tools}"
clang_dir=${CLANG_DIR:-${CLANG_TOOLCHAIN:-clang-r416183b}}
if [[ $clang_dir != */* ]]; then clang_dir="$tools/$clang_dir"; fi
clang_dir=$(realpath -m "$clang_dir")
export PATH="${clang_dir%/bin}/bin:/content/bin:$tools/aarch64-linux-android-4.9/bin:$tools/arm-linux-androideabi-4.9/bin:$PATH"
out=$(mktemp -d)
rel=$(realpath --relative-to="$out" "$src")
run() {
    make -sj4 -C "$out" -I"$rel" -f "$rel/Makefile" KBUILD_SRC="$rel" \
        ARCH=arm64 CLANG_TRIPLE=aarch64-linux-gnu- CC="${CHECK_CC:-clang.real}" \
        CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi- \
        "HOSTCFLAGS=-O2 -fcommon" LLVM_IAS="$ias" LD="$linker" "$@"
}
profile() {
    ias=$1
    linker=$2
    if [[ ! -e "$out/.config" ]]; then run vendor/pearl_row_wifi-perf_defconfig; fi
    "$src/scripts/config" --file "$out/.config" --enable AS_IS_LLVM --enable LD_IS_LLD --disable CC_IS_CLANG
    run olddefconfig
    run silentoldconfig
    grep -qx CONFIG_CC_IS_CLANG=y "$out/.config"
    if [[ $ias = 1 ]]; then
        grep -qx CONFIG_AS_IS_LLVM=y "$out/.config"
    else
        ! grep -qx CONFIG_AS_IS_LLVM=y "$out/.config" || exit 1
    fi
    if [[ $linker = ld.lld ]]; then
        grep -qx CONFIG_LD_IS_LLD=y "$out/.config"
    else
        ! grep -qx CONFIG_LD_IS_LLD=y "$out/.config" || exit 1
    fi
    for key in CC AS LD; do
        grep -q "KBUILD_${key}_NAME" "$out/include/config/auto.conf.cmd"
    done
    if grep -q '^CONFIG_KBUILD_\(CC\|AS\|LD\)_NAME=' "$out/.config"; then exit 1; fi
    echo "Kconfig LLVM_IAS=$ias LD=$linker PASS"
}
profile 1 ld.lld
profile 0 aarch64-linux-android-ld
profile 0 ld.lld
profile 1 aarch64-linux-android-ld
profile 1 ld.lld
