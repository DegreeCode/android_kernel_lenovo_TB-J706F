#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# All modules, buses, gates and PCM streams are confined to an ARM64 VM.
set -euo pipefail
umask 077
[[ $# == 1 || $# == 2 ]] || exit 2
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$here/../../..")
out=$(realpath "$1")
dir=$(realpath -m "${2:-"$out/audio-tests"}")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/mock.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
cp "$here/vm-amps.c" "$here/vm-audio.c" "$src/sound/drivers/aloop.c" .
cat >Kbuild <<'KBUILD'
obj-m := vm-audio.o vm-amps.o snd-aloop.o
snd-aloop-y := aloop.o
KBUILD
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
SPEC
modules=(
    drivers/soc/qcom/pdr_interface drivers/soc/qcom/apr
    drivers/firmware/cirrus/cs_dsp
    sound/soc/codecs/snd-soc-wm-adsp
    sound/soc/codecs/snd-soc-cs35l41-lib
    sound/soc/codecs/snd-soc-cs35l41
    sound/soc/codecs/snd-soc-cs35l41-i2c
    sound/soc/codecs/snd-soc-j706f-ac108
    sound/soc/qcom/qdsp6/{snd-q6dsp-common,q6core,q6afe,q6afe-dai,q6afe-clocks}
    sound/soc/qcom/qdsp6/{q6adm,q6routing,q6asm,q6asm-dai}
)
for mod in "${modules[@]}" vm-audio vm-amps snd-aloop; do
    target="${mod##*/}"
    file="$out/$mod.ko"
    args=
    if [[ $mod == vm-audio || $mod == vm-amps || $mod == snd-aloop ]]; then
        file="$tmp/$target.ko"
        if [[ $mod == snd-aloop ]]; then args='index=0 pcm_substreams=1'; fi
    else
        grep -Fxq "$mod.o" "$out/modules.order"
    fi
    llvm-strip --strip-debug -o "signed-$target.ko" "$file"
    "$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
        "$out/certs/signing_key.x509" "signed-$target.ko"
    printf 'file /%s.ko signed-%s.ko 0400 0 0\n' "$target" "$target" >>spec
    printf '{ "/%s.ko", "%s", "%s" },\n' "$target" "${target//-/_}" "$args" >>audio-modules.h
done
# Supply just the libc declarations needed by the exported ALSA header.
printf '#include <stddef.h>\n' >stdlib.h
printf 'typedef long time_t; struct timespec { long tv_sec, tv_nsec; };\n' >time.h
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I. -I"$out/usr/include" "$here/vm-audio-init.c" -o init
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2 audio
# Failures here are injected at one transfer each. Every affected probe must fail.
test "$(grep -c 'cs35l41 .*0043: probe with driver cs35l41 failed with error -5' "$log")" = 84
test "$(grep -c 'AC108 Capture event failed: -19' "$log")" = 1
test "$(grep -c 'AC108 Capture event failed: -5' "$log")" = 1
grep -q 'J706F AMPS PASS 24 removal orders' "$log"
grep -q 'J706F AMPS PASS 84 transfer failures' "$log"
grep -q 'J706F AMPS PASS 4 CS35L41s' "$log"
grep -q 'J706F AUDIO PASS 32' "$log"
grep -q 'J706F PCM PASS 12288' "$log"
grep -q 'J706F MODULE AUDIO PASS' "$log"
grep -E 'J706F (AMPS|AUDIO|PCM|MODULE AUDIO) PASS' "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
