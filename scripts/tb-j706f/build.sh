#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
export LC_ALL=C

usage() {
    echo "Usage: $0 BUILD_DIR [dtbs|full|verify] [STOCK_ROW_ZIP]" >&2
    echo "       $0 --a17 BUILD_DIR [dtbs|full|verify]" >&2
    echo "       --a17 uses WLAN_MODE=y (built-in), m (wlan.ko) or n (baseline)" >&2
    echo "       A17_STAGE=row (default), net, core or fcm7, BOOT_AUDIT=y for private RAM tests" >&2
    echo "       AUDIO_MODE follows WLAN_MODE, or set it to n for a WLAN-only build" >&2
    echo "       AMP_MODE follows AUDIO_MODE, or set it to n for no CS35L41" >&2
    exit 2
}

a17=false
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
    case ${REVANTA_YEAR-} in
        [0-9][0-9][0-9][0-9]) ;;
        *) echo "REVANTA_YEAR must be four digits" >&2; exit 2 ;;
    esac
    case ${REVANTA_MONTH-} in
        [1-9]|0[1-9]|1[0-2]) ;;
        *) echo "REVANTA_MONTH must be 1-12" >&2; exit 2 ;;
    esac
    case ${REVANTA_BUILD-} in
        ''|*[!0-9]*) echo "REVANTA_BUILD must be a positive integer" >&2; exit 2 ;;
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
    suffix=".revanta.${REVANTA_YEAR}.${REVANTA_MONTH}.${REVANTA_BUILD}"
    EXPECTED_RELEASE="$version$suffix"
    set -- --revanta "$EXPECTED_RELEASE" --wlan "$wlan" --audio "$audio" --amps "$amps" --stage "$stage" "$out"
elif [ "$#" -eq 3 ]; then
    set -- "$out" --stock "$3"
else
    set -- "$out"
fi
if "$a17" && [ "$mode" = verify ]; then
    actual=n
    if grep -qx 'CONFIG_TB_J706F_RAM_AUDIT=y' "$out/.config"; then actual=y; fi
    [ "$actual" = "$audit" ] || { echo "Unexpected BOOT_AUDIT setting" >&2; exit 1; }
fi
if [ "$mode" = verify ]; then
    exec python3 "$here/row.py" verify "$@"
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
if [ "${stage:-row}" = fcm7 ]; then
    for tool in ld.lld llvm-ar llvm-nm; do
        command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
    done
fi
rel=$(realpath --relative-to="$out" "$src")
export KBUILD_BUILD_USER=builder KBUILD_BUILD_HOST=localhost
export KBUILD_BUILD_VERSION="${KBUILD_BUILD_VERSION:-1}"
export KBUILD_BUILD_TIMESTAMP='Mon Aug 28 13:45:16 CST 2023'
kmake() {
    if [ "${stage:-row}" = fcm7 ]; then
        # All Kconfig, link and install steps must see the same actual tools.
        set -- LLVM_IAS=1 AR=llvm-ar NM=llvm-nm LD=ld.lld "$@"
    fi
    if "$a17"; then
        # Drop the upstream -openela suffix as well as the stock '+'.
        set -- EXTRAVERSION= LOCALVERSION="$suffix" "$@"
    else
        set -- LOCALVERSION=+ "$@"
    fi
    make -j"${JOBS:-4}" -C "$out" -I"$rel" -f "$rel/Makefile" KBUILD_SRC="$rel" \
        ARCH=arm64 CC="$clang_bin/clang.real" CLANG_TRIPLE=aarch64-linux-gnu- \
        CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi- \
        "DTC_FLAGS=-@ -H epapr" "HOSTCFLAGS=-O2 -fcommon" \
        "KCFLAGS=-fdebug-prefix-map=$(dirname "$src")=." "$@"
}

defconfig=vendor/pearl_row_wifi-perf_defconfig
if [ ! -f "$out/.config" ] ||
   { "$a17" && [ "$src/arch/arm64/configs/$defconfig" -nt "$out/.config" ]; }; then
    kmake "$defconfig"
fi
if "$a17"; then
    "$src/scripts/config" --file "$out/.config" --set-str LOCALVERSION "" \
        --disable LOCALVERSION_AUTO "$wlan_action" QCA_CLD_WLAN \
        "$audio_action" TB_J706F_AUDIO "$headers_action" IKHEADERS \
        "$amp_action" SND_SOC_CS35L41
    net_action=--disable
    if [ "$stage" != row ]; then net_action=--enable; fi
    # These five options are disabled in the ROW base. Clear them when
    # reusing this output directory for a ROW regression test.
    "$src/scripts/config" --file "$out/.config" "$net_action" NET_ACT_BPF \
        "$net_action" NET_CLS_MATCHALL "$net_action" NET_ACT_POLICE \
        "$net_action" NET_SCH_TBF "$net_action" XFRM_MIGRATE
    core_action=--disable
    case "$stage" in
        core|fcm7) core_action=--enable ;;
    esac
    # Selection is explicit, including rollback when an output tree is reused.
    for cfg in DMABUF_HEAPS DMABUF_HEAPS_SYSTEM DMABUF_HEAPS_CMA \
        EROFS_FS EROFS_FS_ZIP EROFS_FS_XATTR EROFS_FS_SECURITY \
        EROFS_FS_POSIX_ACL EROFS_FS_PCPU_KTHREAD EROFS_FS_PCPU_KTHREAD_HIPRI \
        CRYPTO_LZ4 CRYPTO_ZSTD CRYPTO_CHACHA20POLY1305 RD_LZ4 \
        HIDRAW HID_PLAYSTATION PLAYSTATION_FF SONY_FF TB_J706F_GPU_MEM; do
        "$src/scripts/config" --file "$out/.config" "$core_action" "$cfg"
    done
    # The ROM profile needs userspace lmkd. Keep the stock LMK on ROW.
    # Let Kconfig detect the compiler, assembler, linker and MM capabilities.
    if [ "$stage" = fcm7 ]; then
        "$src/scripts/config" --file "$out/.config" \
            --disable CC_OPTIMIZE_FOR_PERFORMANCE --enable CC_OPTIMIZE_FOR_SIZE \
            --disable ANDROID_LOW_MEMORY_KILLER --enable USERFAULTFD \
            --disable LTO_NONE --enable LTO_CLANG --enable THINLTO \
            --enable CFI_CLANG --enable CFI_CLANG_SHADOW --disable CFI_PERMISSIVE \
            --disable ROP_PROTECTION_NONE --enable SHADOW_CALL_STACK \
            --enable KFENCE --set-val KFENCE_SAMPLE_INTERVAL 100 \
            --set-val KFENCE_NUM_OBJECTS 255
    else
        "$src/scripts/config" --file "$out/.config" \
            --enable CC_OPTIMIZE_FOR_PERFORMANCE --disable CC_OPTIMIZE_FOR_SIZE \
            --enable ANDROID_LOW_MEMORY_KILLER --disable USERFAULTFD \
            --enable LTO_NONE --disable LTO_CLANG --disable CFI_CLANG \
            --enable ROP_PROTECTION_NONE --disable SHADOW_CALL_STACK --disable KFENCE
    fi
    # The diagnostic image can also boot a disposable ARM64 virt guest.
    # The QCOM console and the ROW command line remain unchanged.
    serial_action=--disable
    if [ "$core_action:$audit" = --enable:y ]; then serial_action=--enable; fi
    "$src/scripts/config" --file "$out/.config" "$serial_action" SERIAL_AMBA_PL011 \
        "$serial_action" SERIAL_AMBA_PL011_CONSOLE
    if [ "$audit" = y ]; then
        "$src/scripts/config" --file "$out/.config" --enable TB_J706F_RAM_AUDIT \
            --set-val LOG_BUF_SHIFT 21
    elif grep -q '^CONFIG_TB_J706F_RAM_AUDIT=y$' "$out/.config"; then
        "$src/scripts/config" --file "$out/.config" --disable TB_J706F_RAM_AUDIT \
            --undefine LOG_BUF_SHIFT
    fi
    if [ "$wlan" = y ]; then
        "$src/scripts/config" --file "$out/.config" --enable QCA_CLD_WLAN_AUTOSTART
    fi
fi
kmake olddefconfig
if "$a17"; then
    # Generate auto.conf up front so make need not restart with a relative -f path.
    kmake silentoldconfig
fi
kmake qcom/sdmmagpie.dtb qcom/sdmmagpiep.dtb
python3 "$here/row.py" trees "$@"
if [ "$mode" = full ]; then
    kmake Image.gz modules
    kmake INSTALL_MOD_PATH="$out/modinst" INSTALL_MOD_STRIP=1 modules_install
    python3 "$here/row.py" verify "$@"
fi
