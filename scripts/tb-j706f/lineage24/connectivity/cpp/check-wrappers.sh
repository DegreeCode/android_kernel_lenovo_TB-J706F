#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Compile-only on the build VM. No linking, installation or kernel operations.
set -euo pipefail
umask 077
root=$(realpath "${1:?Patched Connectivity root}")
here=$(cd "$(dirname "$0")" && pwd)
hdr=$(realpath "${2:?Directory populated by fetch-headers.py}")
: "${NDK:?Set NDK to the Android NDK r25c root}"
cxx="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang++"
test -x "$cxx"
(cd "$hdr"; awk '{print $1 "  " $2}' "$here/headers.sha256" | sha256sum --quiet -c -)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
mkdir "$tmp/cutils"
ln -s "$hdr/private/android_filesystem_config.h" "$tmp/cutils/android_filesystem_config.h"
# Standalone checks lack Soong's generated aconfig header. The only reference
# is the pair of consistency assertions. Check both possible constant values.
cat >"$tmp/com_android_tethering_readonly_flags.h" <<'FLAGS'
#pragma once
#define COM_ANDROID_TETHERING_READONLY_FLAGS_USE_LIBBPF TEST_ACONFIG_VALUE
namespace com::android::tethering::readonly::flags {
inline constexpr bool use_libbpf() { return TEST_ACONFIG_VALUE; }
}
FLAGS
bp="$root/bpf"
flags=(-std=gnu++20 -O1 -fPIC -D__ANDROID_APEX__ -D_GNU_SOURCE
       -I"$bp/headers/include" -I"$bp/progs" -I"$bp/progs/include"
       -I"$bp/syscall_wrappers/include" -I"$bp/netd" -isystem "$tmp" -isystem "$hdr")
for pattern in normal j706f; do
    extra=()
    if [[ $pattern == j706f ]]; then extra=(-DJ706F_BPF_BACKPORT); fi
    "$cxx" "${flags[@]}" "${extra[@]}" -c "$bp/netd/BpfHandler.cpp" -o "$tmp/handler.o"
    echo "BpfHandler.cpp $pattern OK"
    for flag in true false; do
        "$cxx" "${flags[@]}" "${extra[@]}" -DTEST_ACONFIG_VALUE=$flag \
            -c "$bp/loader/NetBpfLoad.cpp" -o "$tmp/loader.o"
        echo "NetBpfLoad.cpp $pattern use_libbpf=$flag OK"
    done
done
