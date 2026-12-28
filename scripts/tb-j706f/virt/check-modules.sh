#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Disposable ARM64 QEMU virt guest only. Never deploy this ramdisk on hardware.
set -euo pipefail
umask 077
export LC_ALL=C

fail()
{
    local code=$1
    shift
    echo "$*" >&2
    exit "$code"
}

[[ $# -eq 2 ]] || fail 2 "Usage: $0 OUT ORDER"

here=$(cd "$(dirname "$0")" && pwd)
: "${NDK:?Set NDK to the Android NDK r25c root}"
cc="$(realpath "$NDK")/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang"
[[ -x $cc ]] || fail 1 "Missing NDK compiler: $cc"

for tool in qemu-system-aarch64 gcc gzip python3 timeout realpath cp fdtget fdtput; do
    command -v "$tool" >/dev/null || fail 1 "Missing required host tool: $tool"
done

out=$(realpath "${1:?Expected Kbuild output root}") ||
    fail 2 "Invalid Kbuild output root"
order=$(realpath "${2:?Expected ORDER file}") ||
    fail 2 "Invalid ORDER file"
[[ -d $out ]] || fail 2 "Missing Kbuild output directory: $out"
[[ -f $order ]] || fail 2 "Missing ORDER file: $order"

[[ -f $out/include/config/kernel.release ]] ||
    fail 2 "Missing Kbuild kernel release"
release=$(tr -d '\n' < "$out/include/config/kernel.release")
# Compare the requested paths with the source inventory before copying them.
mapfile -t paths < "$order" || fail 2 "Cannot read ORDER file"
count=$(python3 -IB - "$here/.." "$release" "${paths[@]}" <<'INVENTORY'
import sys

sys.path.insert(0, sys.argv[1])
import phase4

if not phase4.RELEASE_RE.fullmatch(sys.argv[2]):
    raise SystemExit("Invalid Revanta kernel release")
paths = sys.argv[3:]
if len(paths) != len(phase4.MODULES) or set(paths) != phase4.MODULES:
    raise SystemExit("ORDER must contain every expected module exactly once")
print(len(phase4.MODULES))
INVENTORY
) || exit 2

grep -qx 'CONFIG_MODULE_SIG_FORCE=y' "$out/.config"
grep -qx '# CONFIG_SERIAL_AMBA_PL011 is not set' "$out/.config"
modules_root="$out/modinst/lib/modules/$release/kernel"
[[ -d $modules_root ]] ||
    fail 1 "Missing installed modules for $release"
modules_root=$(realpath "$modules_root")
image="$out/arch/arm64/boot/Image"
[[ -f $image ]] || fail 2 "Missing uncompressed ARM64 Image"
image=$(realpath "$image")

for path in "${paths[@]}"; do
    resolved=$(realpath -e -- "$modules_root/$path" 2>/dev/null) ||
        fail 1 "Missing installed module: $path"
    [[ $resolved == "$modules_root/"* ]] ||
        fail 1 "Installed module escapes kernel tree: $path"
    [[ -f $resolved && -r $resolved ]] ||
        fail 1 "Invalid installed module: $path"
done

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"

"$cc" -std=c11 -Wall -Wextra -Werror -O2 -static \
    "-DEXPECT_RELEASE=\"$release\"" "-DEXPECT_MODULES=$count" \
    "$here/module23.c" -o init

mkdir m
cp -- "$out/drivers/char/rdbg.ko" unsigned.ko
for i in "${!paths[@]}"; do
    printf -v name '%02d.ko' "$i"
    cp -- "$modules_root/${paths[$i]}" "m/$name"
done
: > order
for path in "${paths[@]}"; do
    printf '%s\n' "$path" >> order
done

cat > init.list <<'LIST'
dir /dev 0755 0 0
dir /sys 0755 0 0
dir /proc 0755 0 0
dir /m 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/null 0666 0 0 c 1 3
nod /dev/kmsg 0600 0 0 c 1 11
file /init init 0755 0 0
file /order order 0400 0 0
file /unsigned.ko unsigned.ko 0400 0 0
LIST
for i in "${!paths[@]}"; do
    printf 'file /m/%02d.ko m/%02d.ko 0400 0 0\n' "$i" "$i" >> init.list
done

tools=$(realpath "$here/../../..")
gcc -O2 "$tools/usr/gen_init_cpio.c" -o gen_init_cpio
./gen_init_cpio init.list | gzip -cn > initrd.gz

status=0
sha256sum "$image" order
bash "$here/run-module-guest.sh" "$image" initrd.gz >guest.log || status=$?
python3 - "$status" "$release" "$count" <<'PY'
import errno
from pathlib import Path
import re
import sys

status, release, count = sys.argv[1:]
count = int(count)
paths = Path("order").read_text().splitlines()
lines = Path("guest.log").read_text(errors="replace").splitlines()
events = [s[s.index("VIRT "):] for s in lines if "VIRT " in s]
results = [m.groups() for s in events
           if (m := re.fullmatch(r"VIRT MODULE (\S+) errno=(\d+)", s))]
failed = [(name, int(code)) for name, code in results if code != "0"]
problems = [s for s in lines if re.search(
    r"BUG:|Oops:|refcount_t:|Kernel panic|Internal error:|CFI failure|"
    r"stack-protector:|module verification failed|disagrees about version|"
    r"Unknown symbol|version magic|PKCS#7 signature|VIRT FAIL", s)
    or ("WARNING: CPU:" in s and not re.search(
        r"drivers/soc/qcom/socinfo.c:[0-9]+ socinfo_init\+", s))]
for s in events:
    if not s.startswith("VIRT BEGIN "):
        print(s)
for name, code in failed:
    print("VIRT FAIL", name, errno.errorcode.get(code, code))
expected = ["VIRT UNSIGNED rejected=ENOKEY", f"VIRT START modules release={release} count={count}"]
for path, (_, code) in zip(paths, results):
    expected += [f"VIRT BEGIN {path}", f"VIRT MODULE {path} errno={code}"]
live = len(results) - len(failed)
expected.append(f"VIRT DONE modules={count} loaded={live}")
if status != "0" or problems or len(paths) != count or len(results) != count or events != expected:
    for line in problems + lines[-24:]:
        print(line)
    raise SystemExit(f"Module guest failed: QEMU={status} loaded={live}/{count}")

# These messages identify the failed initialization step, not its cause.
# The WLAN module maps multiple driver errors to EINVAL.
diagnostics = {"wil6210": "Context not found", "wlan": "Fail to register snoc driver"}
for path, code in failed:
    name = Path(path).stem
    start = next(i for i, line in enumerate(lines) if line.endswith("VIRT BEGIN " + path))
    end = next(i for i, line in enumerate(lines) if line.endswith(f"VIRT MODULE {path} errno={code}"))
    window = lines[start + 1:end]
    init = [line for line in window if "initcall " in line and f"[{name}] returned -{code} " in line]
    if (name not in diagnostics or code != errno.EINVAL or len(init) != 1 or
            not any(diagnostics[name] in line for line in window)):
        raise SystemExit(f"Unexplained module failure: {name} errno={code}")
    print(init[0])
    print(f"VIRT INIT FAILED {name} errno={code} diagnostic={diagnostics[name]}")
print(f"ORDER VERIFIED attempted={count} unsigned=rejected")
if failed:
    print(f"MODULES INCOMPLETE loaded={live} failed={len(failed)}")
    sys.exit(3)
print(f"MODULES PASS loaded={count} failures=0")
PY
