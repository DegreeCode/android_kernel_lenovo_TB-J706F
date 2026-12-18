#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Separate allnoconfig profile. No device command or partition write.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
src=$(realpath "$here/../../..")
out=$(realpath -m "${1:?pass a separate diagnostic output directory}")
profile=${2:-single}
[[ $# -le 2 && ( $profile == single || $profile == smp ) ]] || exit 2
[[ "$out" != "$src" && "$out" != "$src/"* && "$out" != *[[:space:]:]* ]] || exit 2
[[ ! -f "$out/.config" ]] || grep -Fxq CONFIG_TB_J706F_RAM_DIAG=y "$out/.config" || {
    echo "Use a separate output directory for the RAM diagnostic." >&2
    exit 2
}
export ARCH=arm64 LLVM=1 LC_ALL=C LOCALVERSION= PYTHONDONTWRITEBYTECODE=1
export KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=localhost KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_TIMESTAMP='2026-12-19 00:00:00 UTC'
export TMPDIR="${TMPDIR:-$out/tmp}"
mkdir -p "$out/diag" "$TMPDIR"
cd "$src"
config="$src/arch/arm64/configs/tb-j706f-diagnostic.config"
if [[ $profile == smp ]]; then
    (cd "$out"; KCONFIG_CONFIG="$out/smp.config" "$src/scripts/kconfig/merge_config.sh" -m \
        "$config" "$src/arch/arm64/configs/tb-j706f-diagnostic-smp.fragment")
    config="$out/smp.config"
fi
kmake=(make -j"${JOBS:-4}" O="$out")
"${kmake[@]}" KCONFIG_ALLCONFIG="$config" allnoconfig
"${kmake[@]}" headers include/config/kernel.release
gcc -O2 -Wall -o "$out/diag/gen_init_cpio" usr/gen_init_cpio.c
bash "$here/ramdisk.sh" "$out"
"${kmake[@]}" Image.gz
python3 -B "$here/check.py" "$out" --profile "$profile"
python3 -B "$here/row_image.py" "$out"
