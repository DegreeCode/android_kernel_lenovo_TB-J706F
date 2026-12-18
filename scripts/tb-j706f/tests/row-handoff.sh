#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Use a merged downstream tree and the compiled native DTB as offline inputs.
set -euo pipefail
[[ $# -eq 3 ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$here/../../..")
lib="$src/scripts/dtc/libfdt"
out=$(realpath -m "$3")
mkdir -p "$out"
tmp=$(mktemp -d "$out/row.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
ulimit -c 0
gcc -std=gnu11 -O2 -Wall -Werror -no-pie -fsanitize=address,undefined \
    -fno-sanitize-recover=all -DCONFIG_TB_J706F_ROW_HANDOFF=1 \
    -I"$lib" -I"$src/arch/arm64/kernel" "$here/row-handoff.c" \
    "$lib"/{fdt,fdt_ro,fdt_wip,fdt_rw,fdt_sw,fdt_strerror,fdt_empty_tree,fdt_addresses}.c \
    -l:libfdt.so.1 -o "$tmp/check"
"$tmp/check" "$1" "$2"
