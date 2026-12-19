#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Show both Revanta build names or explicitly advance their tracked number."""
import argparse
import fcntl
import os
from pathlib import Path
import re
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CONFIGS = ROOT / 'arch/arm64/configs'
BOARD = CONFIGS / 'tb-j706f.fragment'
RAM = CONFIGS / 'tb-j706f-touch-inherit.fragment'
MONTH = r'[0-9]{2}\.(?:0[1-9]|1[0-2])'
RETIRED = '-revanta-26.12.1'
VOTES = '-revanta-26.12.2'
HISTORICAL = (RETIRED, VOTES)


def single(pattern, text, name):
    values = re.findall(pattern, text, re.M)
    if len(values) != 1:
        raise ValueError(f'Expected one {name}')
    return values[0]


def replace_pair(files, suffixes):
    # Stage complete files on the same filesystem before replacing either.
    with tempfile.TemporaryDirectory(dir=CONFIGS, prefix='.revanta-') as tmp:
        staged = []
        for (path, text), suffix in zip(files.items(), suffixes, strict=True):
            target = Path(tmp) / path.name
            target.write_bytes(re.sub(r'^CONFIG_LOCALVERSION=.*$', f'CONFIG_LOCALVERSION="{suffix}"',
                                      text, flags=re.M).encode())
            target.chmod(path.stat().st_mode & 0o777)
            staged.append(target)
        original = Path(tmp) / 'original'
        os.link(BOARD, original)
        os.replace(staged[0], BOARD)
        try:
            os.replace(staged[1], RAM)
        except BaseException:
            os.replace(original, BOARD)
            raise


def versions(*, advance=False, month=None):
    # A directory lock survives replacement of the two fragment inodes.
    fd = os.open(CONFIGS, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX if advance else fcntl.LOCK_SH)
        constants = (ROOT / 'build.config.constants').read_text()
        if single(r'^BRANCH=(.*)$', constants, 'ACK branch') != '"android17-6.18"':
            raise ValueError('Expected Android 17 on Linux 6.18')
        generation = single(r'^KMI_GENERATION=([0-9]+)$', constants, 'KMI generation')
        ack = '-android17-' + generation
        sublevel = single(r'^SUBLEVEL = ([0-9]+)$', (ROOT / 'Makefile').read_text(), 'sublevel')
        linux = '6.18.' + sublevel
        files = {path: path.read_bytes().decode() for path in (BOARD, RAM)}
        regular, short = [single(r'^CONFIG_LOCALVERSION=(.*)$', text, f'LOCALVERSION in {path}')
                          for path, text in files.items()]
        match = re.fullmatch(r'"-revanta-(' + MONTH + r')\.([1-9][0-9]*)"', short)
        if not match or regular != '"' + ack + short[1:]:
            raise ValueError('Expected matching Revanta YY.MM.N suffixes and the ACK prefix')
        current, number = match.groups()
        if month is not None and (not advance or not re.fullmatch(MONTH, month) or month < current):
            raise ValueError('Use --next --month YY.MM with the tracked month or a later month')
        if advance:
            number = str(int(number) + 1) if month in (None, current) else '1'
        suffix = f'-revanta-{month or current}.{number}'
        if short[1:-1] in HISTORICAL or suffix in HISTORICAL:
            raise ValueError('Revanta 26.12.1 and 26.12.2 are reserved for historical verification')
        if len(linux + ack + suffix) > 64:
            raise ValueError('Release exceeds the 64-byte kernel limit')
        if advance:
            replace_pair(files, (ack + suffix, suffix))
        return linux, ack, suffix
    finally:
        os.close(fd)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--next', action='store_true', help='update the two source fragments')
    parser.add_argument('--month', metavar='YY.MM', help='start a later month at build 1 with --next')
    args = parser.parse_args()
    try:
        linux, ack, suffix = versions(advance=args.next, month=args.month)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print('Regular', linux + ack + suffix)
    print('RAM', linux + suffix)
