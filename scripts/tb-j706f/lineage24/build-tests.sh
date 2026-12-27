#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Standalone source-level checks for the pinned module, on the build VM.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(realpath "${1:?Expected patched Connectivity checkout}")
dir=$(realpath -m "${2:?External build directory}")
case "$dir/" in "$here/"*|"$src/"*) echo 'Choose an external output directory' >&2; exit 2;; esac
mkdir -p "$dir/tools" "$dir/objects" "$dir/headers"
cp "$here/objects/toolset/"{vm-bpf.sh,fetch_headers.py,sdk.sha256} "$dir/tools/"
python3 -B "$dir/tools/fetch_headers.py"
bash "$dir/tools/vm-bpf.sh" "$src" "$dir/objects"
bash "$here/platform/build-ring.sh" "$dir/objects" "${3:-}"
sh "$here/compatibility-check.sh" "$src" "$dir/objects"
python3 -B "$here/connectivity/cpp/fetch-headers.py" "$dir/headers"
bash "$here/connectivity/cpp/check-wrappers.sh" "$src" "$dir/headers"
