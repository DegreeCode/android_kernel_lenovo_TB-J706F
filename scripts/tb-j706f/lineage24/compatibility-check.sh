#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
here=$(cd "$(dirname "$0")" && pwd)
sh "$here/connectivity/contract-test.sh" "$1"
python3 -B "$here/objects/qa/check_elf.py" "$2"
python3 -B "$here/connectivity/verify-loader.py" "$1" "$here/objects/qa/check_elf.py" --objects "$2"
