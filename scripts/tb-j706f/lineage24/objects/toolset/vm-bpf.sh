#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run on the assigned build VM. Targets the ABI used by the LO24 bpf rule.
set -euo pipefail
export LC_ALL=C
umask 077
here=$(cd -- "$(dirname -- "$0")" && pwd)
src=$(realpath "${1:?Path to Connectivity checkout containing bpf/progs}")
out=$(realpath -m "${2:?Output directory outside the checkout}")
shift 2
case "$out/" in "$src/"*) echo "Keep build outputs outside the source tree" >&2; exit 1;; esac
cd "$here"
sha256sum -c --quiet sdk.sha256
if [[ -z ${CLANG:-} ]]; then
  for candidate in clang-18 clang-19 clang-20 clang; do
    if command -v "$candidate" >/dev/null && "$candidate" --print-targets | grep -E '^[[:space:]]+bpf[[:space:]]' >/dev/null; then
      CLANG=$candidate
      break
    fi
  done
fi
: "${CLANG:?Install clang-18 with the BPF target}"
minor=${CLANG##*clang}
strip=${LLVM_STRIP:-llvm-strip$minor}
inspect=${LLVM_READELF:-llvm-readelf$minor}
command -v "$CLANG" "$strip" "$inspect"
"$CLANG" --version | head -n 1
mkdir -p "$out/unstripped"
progs="$src/bpf/progs"
flags=(--target=bpf -mcpu=v1 -c -nostdlibinc -no-canonical-prefixes
       -O2 -Wall -Werror -Wextra -g -fdebug-prefix-map="$here"= -fdebug-prefix-map="$src"=
       -fdebug-prefix-map=/proc/self/cwd=
       -isystem sdk/bionic/libc/include -isystem sdk/bionic/libc/kernel/uapi
       -isystem sdk/bionic/libc/kernel/uapi/asm-arm64 -isystem sdk/bionic/libc/kernel/android/uapi
       -I sdk/system/core/libcutils/include -I "$progs" -I "$progs/include")
if [[ $# == 0 ]]; then set -- netd offload clatd test dscpPolicy netd@j706f offload@j706f; fi
objects=()
for base; do
  case "$base" in
    netd@j706f|offload@j706f) opts=(-DJ706F_BPF_BACKPORT) ;;
    netd|offload|clatd|test|dscpPolicy) opts=() ;;
    *) printf 'Unknown source "%s"\n' "$base" >&2; exit 1 ;;
  esac
  c="$progs/$base.c"
  raw="$out/unstripped/$base.o"
  elf="$out/$base.o"
  printf 'Compiling %s\n' "$base"
  "$CLANG" "${flags[@]}" "${opts[@]}" -MD -MF "$raw.d" -o "$raw" "$c"
  "$strip" -g "$raw" -o "$elf"
  "$inspect" --file-header --sections --wide "$elf" >"$elf.sections"
  grep -Ei 'Machine:.*(BPF|0xf7)' "$elf.sections" >/dev/null
  grep -Eq '[[:space:]]\.BTF[[:space:]]' "$elf.sections"
  grep -Eq '[[:space:]]\.android_maps[[:space:]]' "$elf.sections"
  if [[ $base != test ]]; then grep -Eq '[[:space:]]\.android_progs[[:space:]]' "$elf.sections"; fi
  objects+=("$base.o")
done
(cd "$out"; sha256sum "${objects[@]}" | tee SHA256SUMS)
