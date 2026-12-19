#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Separate allnoconfig profile. No device command or partition write.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd -P)
src=$(realpath "$here/../../..")
out=$(realpath -m "${1:?pass a separate diagnostic output directory}")
profile=${2:-single}
[[ $# -le 2 ]] || exit 2
case "$profile" in
    single|smp|ack|screen|power|pins|icc|smmu|handoff|mdp|splash|kms) ;;
    touch-id|touch-power|touch-bias|touch-owner|touch-sync) ;;
    touch-ao|touch-bob|touch-rpmh|touch-votes|touch-inherit) ;;
    *) exit 2 ;;
esac
[[ "$out" != "$src" && "$out" != "$src/"* && "$out" != *[[:space:]:]* ]] || exit 2
marker=CONFIG_TB_J706F_RAM_DIAG=y
if [[ $profile == ack ]]; then marker=CONFIG_TB_J706F_ACK_RAM=y; fi
if [[ $profile == screen ]]; then marker=CONFIG_TB_J706F_SCREEN_RAM=y; fi
if [[ $profile == power ]]; then
    marker=CONFIG_TB_J706F_POWER_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_PINS_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-inherit ]]; then marker=CONFIG_TB_J706F_TOUCH_INHERIT_RAM=y; fi
if [[ $profile == touch-votes ]]; then
    marker=CONFIG_TB_J706F_TOUCH_VOTES_RAM=y
    if [[ -f "$out/.config" ]] &&
       grep -Fxq CONFIG_TB_J706F_TOUCH_INHERIT_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-rpmh ]]; then
    marker=CONFIG_TB_J706F_TOUCH_RPMH_RAM=y
    if [[ -f "$out/.config" ]] &&
       grep -Fxq CONFIG_TB_J706F_TOUCH_VOTES_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-bob ]]; then
    marker=CONFIG_TB_J706F_TOUCH_BOB_RAM=y
    if [[ -f "$out/.config" ]] &&
       grep -Fxq CONFIG_TB_J706F_TOUCH_RPMH_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-ao ]]; then
    marker=CONFIG_TB_J706F_TOUCH_AO_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_TOUCH_BOB_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-sync ]]; then
    marker=CONFIG_TB_J706F_TOUCH_SYNC_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_TOUCH_AO_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-owner ]]; then
    marker=CONFIG_TB_J706F_TOUCH_OWNER_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_TOUCH_SYNC_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-bias ]]; then marker=CONFIG_TB_J706F_TOUCH_BIAS_RAM=y; fi
if [[ $profile == touch-power ]]; then
    marker=CONFIG_TB_J706F_TOUCH_POWER_RAM=y
    if [[ -f "$out/.config" ]] &&
       grep -Eq '^CONFIG_TB_J706F_TOUCH_(BIAS|OWNER)_RAM=y$' "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == touch-id ]]; then
    marker=CONFIG_TB_J706F_TOUCH_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_TOUCH_POWER_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == pins ]]; then
    marker=CONFIG_TB_J706F_PINS_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq -e CONFIG_TB_J706F_ICC_RAM=y \
            -e CONFIG_TB_J706F_TOUCH_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == icc ]]; then
    marker=CONFIG_TB_J706F_ICC_RAM=y
    if [[ -f "$out/.config" ]] &&
       grep -Eq '^CONFIG_TB_J706F_(SMMU|HANDOFF)_RAM=y$' "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == smmu ]]; then marker=CONFIG_TB_J706F_SMMU_RAM=y; fi
if [[ $profile == handoff ]]; then
    marker=CONFIG_TB_J706F_HANDOFF_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_MDP_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == mdp ]]; then
    marker=CONFIG_TB_J706F_MDP_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_SPLASH_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == splash ]]; then
    marker=CONFIG_TB_J706F_SPLASH_RAM=y
    if [[ -f "$out/.config" ]] && grep -Fxq CONFIG_TB_J706F_KMS_RAM=y "$out/.config"; then
        exit 2
    fi
fi
if [[ $profile == kms ]]; then marker=CONFIG_TB_J706F_KMS_RAM=y; fi
if [[ -f "$out/.config" ]] && ! grep -Fxq "$marker" "$out/.config"; then
    echo "Use a separate output directory for each RAM profile." >&2
    exit 2
fi
export ARCH=arm64 LLVM=1 LC_ALL=C LOCALVERSION= PYTHONDONTWRITEBYTECODE=1
export KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=localhost KBUILD_BUILD_VERSION=1
export KBUILD_BUILD_TIMESTAMP='2026-12-19 00:00:00 UTC'
export TMPDIR="${TMPDIR:-$out/tmp}"
mkdir -p "$out/diag" "$TMPDIR"
cd "$src"
config="$src/arch/arm64/configs/tb-j706f-diagnostic.config"
if [[ $profile == screen || $profile == power ]]; then
    config="$src/arch/arm64/configs/tb-j706f-$profile.config"
fi
if [[ $profile == touch-* || $profile =~ ^(pins|icc|smmu|handoff|mdp|splash|kms)$ ]]; then
    base="$src/arch/arm64/configs"
    fragments=("$base/tb-j706f-power.config" "$base/tb-j706f-pins.fragment")
    if [[ $profile == touch-* ]]; then
        fragments+=("$base/tb-j706f-touch-id.fragment")
        if [[ $profile != touch-id ]]; then
            fragments+=("$base/tb-j706f-touch-power.fragment")
        fi
        if [[ $profile =~ ^touch-(sync|ao|bob|rpmh|votes|inherit)$ ]]; then
            fragments+=("$base/tb-j706f-touch-owner.fragment" "$base/tb-j706f-touch-sync.fragment")
            if [[ $profile != touch-sync ]]; then
                fragments+=("$base/tb-j706f-touch-ao.fragment")
            fi
            if [[ $profile =~ ^touch-(bob|rpmh|votes|inherit)$ ]]; then
                fragments+=("$base/tb-j706f-touch-bob.fragment")
            fi
            if [[ $profile =~ ^touch-(rpmh|votes|inherit)$ ]]; then
                fragments+=("$base/tb-j706f-touch-rpmh.fragment")
            fi
            if [[ $profile == touch-votes || $profile == touch-inherit ]]; then
                fragments+=("$base/tb-j706f-touch-votes.fragment")
            fi
            if [[ $profile == touch-inherit ]]; then
                fragments+=("$base/tb-j706f-touch-inherit.fragment")
            fi
        elif [[ $profile == touch-bias || $profile == touch-owner ]]; then
            fragments+=("$base/tb-j706f-$profile.fragment")
        fi
    elif [[ $profile != pins ]]; then
        fragments+=("$base/tb-j706f-icc.fragment")
    fi
    if [[ $profile == smmu ]]; then fragments+=("$base/tb-j706f-smmu.fragment"); fi
    if [[ $profile =~ ^(handoff|mdp|splash|kms)$ ]]; then
        fragments+=("$base/tb-j706f-handoff.fragment")
    fi
    if [[ $profile =~ ^(mdp|splash|kms)$ ]]; then
        fragments+=("$base/tb-j706f-mdp.fragment")
    fi
    if [[ $profile == splash || $profile == kms ]]; then
        fragments+=("$base/tb-j706f-splash.fragment")
    fi
    if [[ $profile == kms ]]; then fragments+=("$base/tb-j706f-kms.fragment"); fi
    config="$out/$profile.config"
    (cd "$out"; KCONFIG_CONFIG="$config" "$src/scripts/kconfig/merge_config.sh" -m \
        "${fragments[@]}")
fi
if [[ $profile == smp ]]; then
    (cd "$out"; KCONFIG_CONFIG="$out/smp.config" "$src/scripts/kconfig/merge_config.sh" -m \
        "$config" "$src/arch/arm64/configs/tb-j706f-diagnostic-smp.fragment")
    config="$out/smp.config"
fi
kmake=(make -j"${JOBS:-4}" O="$out")
targets=(Image.gz)
if [[ $profile == ack ]]; then
    base="$src/arch/arm64/configs"
    (cd "$out"; "$src/scripts/kconfig/merge_config.sh" -m "$base/gki_defconfig" \
        "$base/tb-j706f.fragment" "$base/tb-j706f-ack-ram.fragment" >merge.log)
    "${kmake[@]}" olddefconfig
else
    "${kmake[@]}" KCONFIG_ALLCONFIG="$config" allnoconfig
fi
if [[ $profile != single && $profile != smp ]]; then
    targets+=(qcom/sm7150-lenovo-tb-j706f.dtb)
fi
grep -Fxq "$marker" "$out/.config"
"${kmake[@]}" headers include/config/kernel.release
gcc -O2 -Wall -o "$out/diag/gen_init_cpio" usr/gen_init_cpio.c
bash "$here/ramdisk.sh" "$out"
"${kmake[@]}" "${targets[@]}"
python3 -B "$here/check.py" "$out" --profile "$profile"
python3 -B "$here/row_image.py" "$out"
