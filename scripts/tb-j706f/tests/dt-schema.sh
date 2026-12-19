#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Optional full binding validation. Requires dtschema with JSON diagnostics.
set -euo pipefail
out=$(realpath "${1:?pass a kernel build output directory}")
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "$here/../../..")
dtb="$out/arch/arm64/boot/dts/qcom/sm7150-lenovo-tb-j706f.dtb"
test -r "$dtb"
[[ $out != "$src" && $out != "$src/"* ]] || exit 2
mkdir -p "$out/binding-tests"
tmp=$(mktemp -d "$out/binding-tests/check.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
export PYTHONDONTWRITEBYTECODE=1 TMPDIR="$tmp"
# Schema generation can take minutes. Bind the result to the input
# present at the start and fail if a concurrent build has replaced it.
cp -- "$dtb" "$tmp/board.dtb"
cd "$src"
bindings=Documentation/devicetree/bindings
dt-doc-validate "$bindings/arm/qcom.yaml" \
    "$bindings/input/touchscreen/goodix,gt7386.yaml" \
    "$bindings/display/panel/raydium,rm69380.yaml" \
    "$bindings/usb/onnn,nb7vpq904m.yaml" \
    "$bindings/usb/qcom,pm6150-cc-monitor.yaml" \
    "$bindings/phy/qcom,sc8280xp-qmp-ufs-phy.yaml" \
    "$bindings/ufs/qcom,ufs.yaml" \
    "$bindings/power/supply/qcom,pm6150-usbin.yaml"
dt-mk-schema -j -o "$tmp/all.json" "$bindings"
dt-validate -m -s "$tmp/all.json" --cache-dir "$tmp/cache" \
    --json-output "$tmp/issues.json" "$tmp/board.dtb"
cmp -- "$dtb" "$tmp/board.dtb"
python3 -B - "$tmp/issues.json" <<'PY'
import json
from pathlib import Path
import sys
issues = json.loads(Path(sys.argv[1]).read_text())
if issues != []:
    raise SystemExit(f'Failed TB-J706F schema validation with {len(issues)} diagnostics')
print('PASS TB-J706F DTB matches the available schemas with no unmatched nodes')
PY
