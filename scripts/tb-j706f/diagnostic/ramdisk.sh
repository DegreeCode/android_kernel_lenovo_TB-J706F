#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
out=$(realpath "$1")
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out/diag"
cd "$out"
release=$(cat include/config/kernel.release)
[[ "$release" =~ ^6\.18\.[0-9]+-j706f-ramdiag$ ]]
flags=()
if grep -Fxq CONFIG_TB_J706F_RAM_SMP=y .config; then
    flags+=(-DDIAG_SMP)
fi
clang "${flags[@]}" --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -Os -Wall -Werror \
    -Wl,--build-id=none,-s,-z,max-page-size=4096 -Iusr/include \
    "-DDIAG_RELEASE=\"$release\"" "$here/init.c" -o diag/init
cat >diag/spec <<'EOF'
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/kmsg 0200 0 0 c 1 11
file /init diag/init 0700 0 0
EOF
diag/gen_init_cpio -t 0 diag/spec >diag.cpio
