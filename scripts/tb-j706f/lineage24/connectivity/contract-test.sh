#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Run in the build VM. The fixture uses only the standard C++ library and Linux UAPI.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
src=${1:?Expected patched packages/modules/Connectivity directory}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CXX:-c++}" -std=c++20 -O2 -Wall -Wextra -Werror \
    -I "$src/bpf/headers/include" "$here/j706f-contract-test.cpp" -o "$tmp/contract-test"
"$tmp/contract-test"
