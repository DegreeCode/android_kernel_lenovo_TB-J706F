#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
export LC_ALL=C

usage() {
    echo "Usage: $0 BUILD_DIR [dtbs|full|verify] [STOCK_ROW_ZIP]" >&2
    echo "       $0 --a17 BUILD_DIR [dtbs|full|verify]" >&2
    echo "       --a17 uses WLAN_MODE=y (built-in), m (wlan.ko) or n (baseline)" >&2
    echo "       A17_STAGE=row (default), net, core or fcm7, BOOT_AUDIT=y for private RAM tests" >&2
    echo "       DT_PROFILE=row (default) or zui12 (separate FCM 7 output and release)" >&2
    echo "       LOCKDEP_TEST=y for a separate built-in fcm7 QEMU build" >&2
    echo "       AUDIO_MODE follows WLAN_MODE, or set it to n for a WLAN-only build" >&2
    echo "       AMP_MODE follows AUDIO_MODE, or set it to n for no CS35L41" >&2
    echo "       AUDIO_DIAG=y enables --solo speaker diagnostics (default n)" >&2
    echo "       CFI_PERMISSIVE=y for fcm7 bringup only, RELEASE_SEP=. (default) or -" >&2
    exit 2
}

profile=${DT_PROFILE:-row}
a17=false
stage=row
if [ "${1-}" = --a17 ]; then
    a17=true
    shift
    [ "$#" -le 2 ] || usage
fi
[ "$#" -ge 1 ] && [ "$#" -le 3 ] || usage
here=$(cd "$(dirname "$0")" && pwd -P)
src=$(realpath "$here/../..")
work=$(realpath -m "$1")
out="$work/out-row"
mode=${2:-full}
case "$mode" in
    dtbs|full|verify) ;;
    *) echo "Unknown build mode: $mode" >&2; exit 2 ;;
esac
case "$work" in
    "$src"|"$src/"*|*[[:space:]:]*)
        echo 'Use a build directory outside the checkout without whitespace or colons.' >&2
        exit 1 ;;
esac

if "$a17"; then
    stage=${A17_STAGE:-row}
    case "$stage" in
        row|net|core|fcm7) ;;
        *) echo "Unknown A17_STAGE" >&2; exit 2 ;;
    esac
    cfi_permissive=${CFI_PERMISSIVE:-n}
    case "$cfi_permissive:$stage" in
        n:*|y:fcm7) ;;
        *) echo "CFI_PERMISSIVE must be n or y (fcm7 only)" >&2; exit 2 ;;
    esac
    sep=${RELEASE_SEP:-.}
    case "$sep" in
        .|-) ;;
        *) echo "RELEASE_SEP must be . or -" >&2; exit 2 ;;
    esac
    audit=${BOOT_AUDIT:-n}
    case "$audit" in
        y|n) ;;
        *) echo "BOOT_AUDIT must be y or n" >&2; exit 2 ;;
    esac
    wlan=${WLAN_MODE:-y}
    case "$wlan" in
        y) wlan_action=--enable; out="$work/out-wlan-builtin" ;;
        m) wlan_action=--module; out="$work/out-wlan-module" ;;
        n) wlan_action=--disable ;;
        *) echo "WLAN_MODE must be y, m or n" >&2; exit 2 ;;
    esac
    audio=${AUDIO_MODE:-$wlan}
    case "$audio:$wlan" in
        y:y) audio_action=--enable; headers_action=--module ;;
        m:m) audio_action=--module; headers_action=--enable ;;
        n:*) audio_action=--disable; headers_action=--enable ;;
        *) echo "AUDIO_MODE must be n or match WLAN_MODE" >&2; exit 2 ;;
    esac
    amps=${AMP_MODE:-$audio}
    case "$amps:$audio" in
        y:y) amp_action=--enable ;;
        m:m) amp_action=--module ;;
        n:*) amp_action=--disable ;;
        *) echo "AMP_MODE must be n or match AUDIO_MODE" >&2; exit 2 ;;
    esac
    audio_diag=${AUDIO_DIAG:-n}
    case "$audio_diag:$amps" in
        n:*) diag_action=--undefine ;;
        y:y|y:m) diag_action=--enable ;;
        y:n) echo "AUDIO_DIAG=y requires CS35L41 amplifiers" >&2; exit 2 ;;
        *) echo "AUDIO_DIAG must be y or n" >&2; exit 2 ;;
    esac
    case ${REVANTA_YEAR-} in
        [0-9][0-9][0-9][0-9]) ;;
        *) echo "REVANTA_YEAR must be four digits" >&2; exit 2 ;;
    esac
    case ${REVANTA_MONTH-} in
        [1-9]|0[1-9]|1[0-2]) ;;
        *) echo "REVANTA_MONTH must be 1-12" >&2; exit 2 ;;
    esac
    case ${REVANTA_BUILD-} in
        *[!0-9]*|??????????*) echo "REVANTA_BUILD must be 1-9 digits" >&2; exit 2 ;;
        *[1-9]*) ;;
        *) echo "REVANTA_BUILD must be a positive integer" >&2; exit 2 ;;
    esac
    version=$(awk -F '[[:space:]=]+' '
        /^(VERSION|PATCHLEVEL|SUBLEVEL)[[:space:]]*=/ { v[$1] = $2 }
        END {
            if (v["VERSION"] !~ /^[0-9]+$/ || v["PATCHLEVEL"] !~ /^[0-9]+$/ ||
                v["SUBLEVEL"] !~ /^[0-9]+$/) exit 1
            print v["VERSION"] "." v["PATCHLEVEL"] "." v["SUBLEVEL"]
        }
    ' "$src/Makefile") || { echo "Invalid kernel version in Makefile" >&2; exit 1; }
    suffix="${sep}revanta.${REVANTA_YEAR}.${REVANTA_MONTH}.${REVANTA_BUILD}"
    case "$profile" in
        row) ;;
        zui12)
            [ "$stage" = fcm7 ] || { echo "ZUI12 requires A17_STAGE=fcm7" >&2; exit 2; }
            out="$out-zui12"
            suffix="$suffix-zui12" ;;
        *) echo "Unknown DT_PROFILE" >&2; exit 2 ;;
    esac
    lockdep=${LOCKDEP_TEST:-n}
    case "$lockdep:$profile:$stage:$wlan:$audio:$amps:$audit:$audio_diag:$cfi_permissive" in
        n:*) ;;
        y:row:fcm7:y:y:y:y:n:n) out="$work/out-lockdep" ;;
        *) echo "LOCKDEP_TEST requires the ROW built-in FCM 7 audit profile" >&2; exit 2 ;;
    esac
    EXPECTED_RELEASE="$version$suffix"
    set -- --revanta "$EXPECTED_RELEASE" --wlan "$wlan" --audio "$audio" --amps "$amps" --stage "$stage" --dt-profile "$profile" "$out"
    if [ "$cfi_permissive" = y ]; then set -- "$@" --cfi-permissive; fi
elif [ "$#" -eq 3 ]; then
    set -- "$out" --stock "$3"
else
    set -- "$out"
fi
if ! "$a17" && [ "$profile" != row ]; then
    echo "The stock reference build is ROW only" >&2
    exit 2
fi
check_audio_diag() {
    if [ "$lockdep" = y ]; then
        for symbol in PROVE_LOCKING LOCKDEP DEBUG_LOCK_ALLOC TRACE_IRQFLAGS DEBUG_ATOMIC_SLEEP; do
            grep -qx "CONFIG_$symbol=y" "$out/.config" || { echo "Missing $symbol" >&2; exit 1; }
        done
    fi
    actual=n
    if grep -qx 'CONFIG_TB_J706F_AUDIO_DIAG=y' "$out/.config"; then actual=y; fi
    [ "$actual" = "$audio_diag" ] || { echo "Unexpected AUDIO_DIAG setting" >&2; exit 1; }
}
check_boot_audit() {
    actual=n
    if grep -qx 'CONFIG_TB_J706F_RAM_AUDIT=y' "$out/.config"; then actual=y; fi
    [ "$actual" = "$audit" ] || { echo "Unexpected BOOT_AUDIT setting" >&2; exit 1; }
}
if "$a17" && [ "$mode" = verify ]; then
    check_boot_audit
    check_audio_diag
fi
distribution=false
if "$a17" && [ "$mode" != dtbs ] &&
   [ "$stage:$wlan:$audio:$amps:$audit:$audio_diag:$cfi_permissive" = fcm7:m:m:m:n:n:n ]; then
    distribution=true
    for tool in openssl depmod modinfo modprobe; do
        command -v "$tool" >/dev/null || { echo "Missing module tool: $tool" >&2; exit 1; }
    done
fi

verify_outputs() {
    python3 "$here/row.py" verify "$@"
    if "$distribution"; then
        if [ "$mode" = verify ]; then
            python3 "$here/phase4.py" "$out" "$EXPECTED_RELEASE" --dt-profile "$profile" --verify
        else
            python3 "$here/phase4.py" "$out" "$EXPECTED_RELEASE" --dt-profile "$profile"
        fi
    fi
}
if [ "$mode" = verify ]; then
    verify_outputs "$@"
    exit 0
fi

export TMPDIR="$work/tmp"
mkdir -p "$TMPDIR" "$out"
tc=${TOOLCHAIN_ROOT:-$work/tools}
default_clang=clang-r377782d
if "$a17"; then default_clang=clang-r416183b; fi
clang_dir=${CLANG_DIR:-${CLANG_TOOLCHAIN:-$default_clang}}
case "$clang_dir" in
    */*) ;;
    *) clang_dir="$tc/$clang_dir" ;;
esac
clang_bin=$(realpath -m "${clang_dir%/}")
case "$clang_bin" in */bin) ;; *) clang_bin="$clang_bin/bin" ;; esac
# Never silently fall back to a different clang.real on the host PATH.
[ -x "$clang_bin/clang.real" ] || { echo "Missing $clang_bin/clang.real" >&2; exit 1; }
export PATH="$clang_bin:$tc/aarch64-linux-android-4.9/bin:$tc/arm-linux-androideabi-4.9/bin:$PATH"
for tool in make gcc clang.real aarch64-linux-android-ld aarch64-linux-android-as \
            aarch64-linux-android-elfedit flex bison bc m4 dtc cpio xz gzip perl; do
    command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
done
if [ "$stage" = fcm7 ]; then
    for tool in ld.lld llvm-ar llvm-nm; do
        command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
    done
fi
rel=$(realpath --relative-to="$out" "$src")
export KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=j706f.local
export KBUILD_BUILD_VERSION="${KBUILD_BUILD_VERSION:-1}"
export KBUILD_BUILD_TIMESTAMP='Mon Aug 28 13:45:16 CST 2023'
kmake() {
    if [ "$stage" = fcm7 ]; then
        # All Kconfig, link and install steps must see the same actual tools.
        set -- LLVM_IAS=1 AR=llvm-ar NM=llvm-nm LD=ld.lld "$@"
    fi
    if "$a17"; then
        # Drop the upstream -openela suffix as well as the stock '+'.
        set -- EXTRAVERSION= LOCALVERSION="$suffix" "$@"
    else
        set -- LOCALVERSION=+ "$@"
    fi
    # Include the compiler path in Kbuild's saved commands so switching
    # revisions in a reused output directory invalidates old objects.
    make -j"${JOBS:-4}" -C "$out" -I"$rel" -f "$rel/Makefile" KBUILD_SRC="$rel" \
        ARCH=arm64 CC="$clang_bin/clang.real" CLANG_TRIPLE=aarch64-linux-gnu- \
        CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi- \
        "DTC_FLAGS=-@ -H epapr" "HOSTCFLAGS=-O2 -fcommon" \
        "KCFLAGS=-fdebug-prefix-map=$(dirname "$src")=." "$@"
}

configure_a17() {
    # Start fresh so changing stage or dropping a diagnostic fragment works
    # even when the previous .config was generated with different tools.
    fragments="$src/arch/arm64/configs/vendor/pearl"
    set --
    if [ "$stage" = fcm7 ]; then
        kmake vendor/pearl_a17_wifi-perf_defconfig
        if [ "$wlan" = y ]; then set -- "$@" "$fragments/builtin.fragment"; fi
        if [ "$cfi_permissive" = y ]; then set -- "$@" "$fragments/cfi-permissive.fragment"; fi
    else
        kmake vendor/pearl_row_wifi-perf_defconfig
        if [ "$stage" != row ]; then
            "$src/scripts/config" --file "$out/.config" --enable NET_ACT_BPF \
                --enable NET_CLS_MATCHALL --enable NET_ACT_POLICE \
                --enable NET_SCH_TBF --enable XFRM_MIGRATE
        fi
        if [ "$stage" = core ]; then
            for cfg in DMABUF_HEAPS DMABUF_HEAPS_SYSTEM DMABUF_HEAPS_CMA \
                F2FS_FS_COMPRESSION F2FS_FS_LZO F2FS_FS_LZ4 F2FS_FS_ZSTD UNICODE \
                EROFS_FS EROFS_FS_ZIP EROFS_FS_ZIP_ZSTD EROFS_FS_XATTR EROFS_FS_SECURITY \
                EROFS_FS_POSIX_ACL EROFS_FS_PCPU_KTHREAD EROFS_FS_PCPU_KTHREAD_HIPRI \
                CRYPTO_LZ4 CRYPTO_ZSTD CRYPTO_CHACHA20POLY1305 RD_LZ4 \
                HIDRAW HID_PLAYSTATION PLAYSTATION_FF SONY_FF TB_J706F_GPU_MEM; do
                "$src/scripts/config" --file "$out/.config" --enable "$cfg"
            done
        fi
    fi
    if [ "$lockdep" = y ]; then set -- "$@" "$fragments/lockdep.fragment"; fi
    if [ "$audit" = y ]; then set -- "$@" "$fragments/audit.fragment"; fi
    if [ "$#" -gt 0 ]; then
        (cd "$out" && KCONFIG_CONFIG=.config "$src/scripts/kconfig/merge_config.sh" -m .config "$@")
    fi
    if [ "$profile" = zui12 ]; then
        "$src/scripts/config" --file "$out/.config" --enable TB_J706F_ZUI12
    fi
    # Preserve WLAN-only, no-amplifier and baseline combinations.
    "$src/scripts/config" --file "$out/.config" --set-str LOCALVERSION "" \
        --disable LOCALVERSION_AUTO "$wlan_action" QCA_CLD_WLAN \
        "$audio_action" TB_J706F_AUDIO "$headers_action" IKHEADERS \
        "$amp_action" SND_SOC_CS35L41 "$diag_action" TB_J706F_AUDIO_DIAG
    if [ "$wlan" = y ]; then
        "$src/scripts/config" --file "$out/.config" --enable QCA_CLD_WLAN_AUTOSTART
    elif [ "$stage:$wlan" = fcm7:n ]; then
        "$src/scripts/config" --file "$out/.config" \
            --disable CC_OPTIMIZE_FOR_PERFORMANCE --enable CC_OPTIMIZE_FOR_SIZE
    fi
    case "$stage" in
        row|net) "$src/scripts/config" --file "$out/.config" \
            --disable SERIAL_AMBA_PL011 --disable SERIAL_AMBA_PL011_CONSOLE ;;
    esac
}

if "$a17"; then
    configure_a17
elif [ ! -f "$out/.config" ]; then
    kmake vendor/pearl_row_wifi-perf_defconfig
fi
kmake olddefconfig
if "$a17"; then
    check_boot_audit
    check_audio_diag
    # Generate auto.conf up front so make need not restart with a relative -f path.
    kmake silentoldconfig
fi
kmake qcom/sdmmagpie.dtb qcom/sdmmagpiep.dtb
python3 "$here/row.py" trees "$@"
if [ "$mode" = full ]; then
    kmake Image.gz modules
    kmake INSTALL_MOD_PATH="$out/modinst" INSTALL_MOD_STRIP=1 modules_install
    verify_outputs "$@"
fi
