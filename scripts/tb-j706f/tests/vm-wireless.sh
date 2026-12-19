#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# No host module loading, radio devices, pairing, packet transmission or network.
set -euo pipefail
umask 077
[[ $# == 4 || $# == 5 ]] || exit 2
out=$(realpath "$1")
tree=$(realpath "$2")
board="$tree/ath10k/WCN3990/hw1.0/board.bin"
db=$(realpath "$3")
sig=$(realpath "$4")
dir=$(realpath -m "${5:-"$out/wireless-tests"}")
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$here/../../..")
mkdir -p "$dir"
tmp=$(mktemp -d "$dir/guest.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export TMPDIR="$tmp"
cd "$tmp"
for file in "$board" "$db" "$sig"; do
    test -f "$file"
done
test ! -L "$board"
cp "$board" board.bin
bdf=f5e921ef3c203470ed6d18c6015898ee5b960cfa60ca5b2d28c9ec93cd804970
test "$(sha256sum board.bin | cut -d' ' -f1)" = "$bdf"
cp "$db" regulatory.db
cp "$sig" regulatory.db.p7s
python3 -B - "$src/net/wireless/certs" <<'PY'
from pathlib import Path
import re
import subprocess
import sys
certificates = b''
for key in sorted(Path(sys.argv[1]).glob('*.hex')):
    der = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', key.read_text()))
    certificates += subprocess.check_output(['openssl', 'x509', '-inform', 'DER'], input=der)
Path('trust.pem').write_bytes(certificates)
bad = bytearray(Path('regulatory.db.p7s').read_bytes())
bad[-1] ^= 1
Path('bad.p7s').write_bytes(bad)
PY
verify=(openssl cms -verify -binary -inform DER -content regulatory.db
        -nointern -certfile trust.pem -CAfile trust.pem -no-CApath -no-CAstore -purpose any)
"${verify[@]}" -in regulatory.db.p7s -out /dev/null
if "${verify[@]}" -in bad.p7s -out /dev/null 2>/dev/null; then
    echo "Invalid wireless database signature was accepted by the host" >&2
    exit 1
fi
python3 -B "$here/vm-btqca.py" "$tree/qca"
cp "$here/vm-qmi-bdf.c" "$here/vm-btqca.c" "$src/drivers/bluetooth/btqca.h" .
cp "$src/drivers/net/wireless/ath/ath10k"/qmi_wlfw_v01.{c,h} .
cat >Kbuild <<'KBUILD'
obj-m := vm-wcn3990.o vm-btqca.o
vm-wcn3990-y := vm-qmi-bdf.o qmi_wlfw_v01.o
KBUILD
make -C "$out" ARCH=arm64 LLVM=1 M="$tmp" -j2 modules
cat >spec <<'SPEC'
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0700 0 0
dir /lib 0755 0 0
dir /lib/firmware 0755 0 0
dir /lib/firmware/ath10k 0755 0 0
dir /lib/firmware/ath10k/WCN3990 0755 0 0
dir /lib/firmware/ath10k/WCN3990/hw1.0 0755 0 0
file /lib/firmware/ath10k/WCN3990/hw1.0/board.bin board.bin 0400 0 0
file /lib/firmware/regulatory.db regulatory.db 0400 0 0
file /lib/firmware/regulatory.db.p7s regulatory.db.p7s 0400 0 0
file /bad.p7s bad.p7s 0400 0 0
SPEC
cat qca-spec >>spec
modules=(
    net/rfkill/rfkill net/bluetooth/bluetooth
    drivers/bluetooth/btbcm drivers/bluetooth/btqca drivers/bluetooth/hci_uart
    net/bluetooth/rfcomm/rfcomm net/bluetooth/hidp/hidp
    lib/crypto/libarc4 net/wireless/cfg80211 net/mac80211/mac80211
    drivers/net/wireless/ath/ath drivers/net/wireless/ath/ath10k/ath10k_core
    drivers/net/wireless/ath/ath10k/ath10k_snoc
)
for mod in "${modules[@]}" vm-wcn3990 vm-btqca; do
    target="${mod##*/}.ko"
    file="$out/$mod.ko"
    if [[ $mod == vm-* ]]; then
        file="$tmp/$mod.ko"
    else
        grep -Fxq "$mod.o" "$out/modules.order"
    fi
    llvm-strip --strip-debug -o "signed-$target" "$file"
    "$out/scripts/sign-file" sha512 "$out/certs/signing_key.pem" \
        "$out/certs/signing_key.x509" "signed-$target"
    printf 'file /%s signed-%s 0400 0 0\n' "$target" "$target" >>spec
    printf '"/%s",\n' "$target" >>wireless-modules.h
done
clang --target=aarch64-linux-gnu -fuse-ld=lld -ffreestanding -fno-builtin \
    -fno-stack-protector -fno-pie -static -nostdlib -O2 -Wall -Werror \
    -I. -I"$out/usr/include" "$here/vm-wireless-init.c" -o init
"$out/usr/gen_init_cpio" -t 0 spec >initramfs.cpio
log="$dir/guest.log"
bash "$here/vm-virt.sh" "$out/arch/arm64/boot/Image" initramfs.cpio "$log" 2
grep -Fq 'J706F QMI PASS 26328 bytes in five WLFW board data requests' "$log"
test "$(grep -Fc 'J706F BTQCA PASS virtual ROM' "$log")" = 3
grep -Fq 'J706F BTQCA PASS controller rejection stops patch and NVM transfers' "$log"
grep -Fq 'J706F WIRELESS PASS' "$log"
test "$(grep -Fc 'J706F PASS load signed radio module' "$log")" = 15
if grep -Ei -e 'unknown symbol|verification failed|failed to load regulatory.db' \
    -e 'malformed or signature is missing' "$log"; then
    exit 1
fi
grep -E -e 'J706F (QMI |BTQCA |WIRELESS )' \
    -e 'J706F PASS (Bluetooth|no Bluetooth|nl80211)' \
    -e 'J706F PASS (signed wireless|reject corrupted|accept restored)' \
    "$log" | tr -d '\r'
sha256sum "$out/arch/arm64/boot/Image" "$log" >"$dir/verified.sha256"
