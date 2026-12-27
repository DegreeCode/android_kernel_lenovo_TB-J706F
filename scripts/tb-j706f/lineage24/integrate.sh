#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Run from an Android source tree. No downloads, commits or device changes.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(realpath "${1:?Expected packages/modules/Connectivity source path}")
action=${2:---check}
case "$action" in
    --check|--apply) ;;
    *) echo "Expected --check or --apply" >&2; exit 2 ;;
esac
patches=("$here/connectivity/j706f-loader.patch" "$here/objects/j706f-objects.patch")
cd "$root"
sha256sum --quiet -c "$here/connectivity/j706f-loader.sha256"
sha256sum --quiet -c "$here/objects/inputs.sha256"
git apply --check --whitespace=error-all "${patches[@]}"
python3 -B "$here/objects/qa/check_sources.py" "$root"
if [[ "$action" = --apply ]]; then
    git apply --whitespace=error-all "${patches[@]}"
    git apply --reverse --check "${patches[@]}"
    python3 -B "$here/connectivity/verify-loader.py" "$root" "$here/objects/qa/check_elf.py"
fi
