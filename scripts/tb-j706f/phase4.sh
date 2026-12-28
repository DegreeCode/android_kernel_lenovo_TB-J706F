#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Reproducible, modular FCM 7 qualification. All outputs stay outside the tree.
set -euo pipefail
umask 077
export LC_ALL=C PYTHONDONTWRITEBYTECODE=1
kit=$(cd "$(dirname "$0")" && pwd)
work=$(realpath -m "${1:?Expected build directory}")
matrix=$(realpath "${2:?Expected t/android-4.14 kernel configuration directory}")
mode=${3:-full}
case "$mode" in full|verify) ;; *) echo 'Expected full or verify' >&2; exit 2 ;; esac
: "${NDK:?Set NDK to Android NDK r25c}"
export A17_STAGE=fcm7 WLAN_MODE=m AUDIO_MODE=m AMP_MODE=m
export BOOT_AUDIT=n CFI_PERMISSIVE=n AUDIO_DIAG=n
export DT_PROFILE=${DT_PROFILE:-row}
out=$work/out-wlan-module
if [[ $DT_PROFILE == zui12 ]]; then out+=-zui12; fi
if [[ $mode == full ]]; then
    "$kit/build.sh" --a17 "$work" full
fi
"$kit/build.sh" --a17 "$work" verify
python3 -B "$kit/fcm7/matrix.py" "$matrix" "$out/.config"
python3 -B "$kit/fcm7/cfi/verify.py" "$out"
(cd "$out/phase4" && sha256sum --quiet -c SHA256SUMS)
echo "PASS Phase 4 static $DT_PROFILE $(cat "$out/include/config/kernel.release")"
bash "$kit/virt/check-modules.sh" "$out" "$out/phase4/load-order.txt"
echo "PASS Phase 4 $DT_PROFILE $(cat "$out/include/config/kernel.release")"
