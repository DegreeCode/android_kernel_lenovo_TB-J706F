#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Obtain pinned public Android userspace headers for a compile-only test."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from urllib.request import urlopen
import base64
import hashlib
import re
import sys

def fetch(line):
    digest, rel, url = line.split("  ", 2)
    if (not re.fullmatch('[0-9a-f]{64}', digest) or not rel.endswith('.h') or
            '..' in Path(rel).parts or Path(rel).is_absolute() or
            not url.startswith(('https://android.googlesource.com/platform/',
                                'https://raw.githubusercontent.com/LineageOS/'))):
        raise ValueError(rel)
    p = target / rel
    if not p.exists():
        with urlopen(url, timeout=60) as f:
            data = f.read()
        if url.endswith('?format=TEXT'):
            data = base64.b64decode(data)
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError('upstream header changed: '+rel)
        p.parent.mkdir(parents=True, exist_ok=True)
        with p.open('xb') as f:
            f.write(data)
    if hashlib.sha256(p.read_bytes()).hexdigest() != digest:
        raise ValueError('invalid header: '+rel)

if __name__ == '__main__':
    target = Path(sys.argv[1]).resolve()
    lines = Path(__file__).with_name('headers.sha256').read_text().splitlines()
    with ThreadPoolExecutor(6) as pool:
        list(pool.map(fetch, lines))
    print('Checked', len(lines), 'public headers')
