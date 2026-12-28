#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Apply the J706F MOVE probe only to the matching Android 17 ART collector.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(realpath "${1:?Expected ART checkout}")
mode=${2:---check}
case "$mode" in
    --check|--apply) ;;
    *) echo "Expected --check or --apply" >&2; exit 2 ;;
esac
cd "$root"
file=runtime/gc/collector/mark_compact.cc
patch="$here/j706f-uffd-move.patch"
if git apply --reverse --check "$patch" 2>/dev/null; then
    echo "J706F MOVE probe already present"
    exit 0
fi
echo "2a4a059c39bb10a20539d315090dcda0128b5c3598dc7cb8d11d96555408465a  $file" | sha256sum -c -
git apply --check --whitespace=error-all "$patch"
if [[ $mode == --apply ]]; then
    git apply --whitespace=error-all "$patch"
fi
