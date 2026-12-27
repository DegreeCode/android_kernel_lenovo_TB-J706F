#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Inspect the pinned Android ringbuf test fixture, preserving ELF opcodes."""
import hashlib
import struct
import sys
from pathlib import Path


def require(ok, message):
    if not ok:
        raise ValueError(message)


def string(buf, start):
    end = buf.find(b'\0', start)
    require(0 <= start <= end, 'bad string offset')
    return buf[start:end].decode('ascii')


def btf_map(blob):
    magic, version, _, hdr, toff, tlen, soff, slen = struct.unpack_from('<HBB5I', blob)
    require(magic == 0xEB9F and version == 1 and hdr >= 24, 'bad BTF header')
    require(hdr + max(toff + tlen, soff + slen) <= len(blob), 'short BTF section')
    names = blob[hdr + soff:hdr + soff + slen]
    records = [None]
    pos, end = hdr + toff, hdr + toff + tlen
    while pos < end:
        name, info, value = struct.unpack_from('<III', blob, pos)
        pos += 12
        k = (info >> 24) & 31
        count = info & 65535
        lengths = {1: 4, 2: 0, 3: 12, 4: count * 12, 5: count * 12,
                   6: count * 8, 7: 0, 8: 0, 9: 0, 10: 0, 11: 0, 12: 0,
                   13: count * 8, 14: 4, 15: count * 12, 16: 0, 17: 4,
                   18: 0, 19: count * 12}
        require(k in lengths and pos + lengths[k] <= end, 'bad BTF record')
        records.append((k, string(names, name), value, blob[pos:pos + lengths[k]]))
        pos += lengths[k]
    require(pos == end, 'bad BTF type size')

    def record(idx, kind):
        require(0 < idx < len(records) and records[idx][0] == kind, 'bad BTF reference')
        return records[idx]

    sections = [r for r in records[1:] if r[:2] == (15, '.maps')]
    require(len(sections) == 1 and len(sections[0][3]) == 12, 'expected one BTF map')
    var = record(struct.unpack_from('<I', sections[0][3])[0], 14)
    require(var[1] == 'test_ringbuf', 'different BTF map name')
    definition = record(var[2], 4)
    fields = {}
    for name, ptype, _ in struct.iter_unpack('<III', definition[3]):
        key = string(names, name)
        require(key not in fields, 'duplicate BTF field')
        array = record(record(ptype, 2)[2], 3)
        fields[key] = struct.unpack_from('<III', array[3])[2]
    require(fields == {'type': 27, 'max_entries': 4096}, 'unexpected ringbuf declaration')
    return fields


def parse(blob):
    hdr = struct.unpack_from('<16sHHIQQQIHHHHHH', blob)
    require(hdr[0].startswith(b'\x7fELF\x02\x01\x01') and hdr[1:3] == (1, 247),
            'expected little-endian ELF64 EM_BPF object')
    require(hdr[11] == 64 and 0 < hdr[13] < hdr[12], 'bad section header')
    sections = [struct.unpack_from('<IIQQQQIIQQ', blob, hdr[6] + i * 64)
                for i in range(hdr[12])]

    def section(index):
        require(index < len(sections), 'bad section index')
        _, _, _, _, offset, size, *_ = sections[index]
        require(offset + size <= len(blob), 'truncated section')
        return blob[offset:offset + size]

    names = section(hdr[13])

    def find(name):
        matches = [i for i, s in enumerate(sections) if string(names, s[0]) == name]
        require(len(matches) == 1, 'expected a unique ' + name)
        return matches[0]

    require(section(find('license')).rstrip(b'\0') == b'Apache 2.0', 'different license')
    fields = btf_map(section(find('.BTF')))
    code_idx = find('skfilter/ringbuf_test')
    code = section(code_idx)
    require(8 <= len(code) <= 4096 and len(code) % 8 == 0, 'bad program size')
    insns = list(struct.iter_unpack('<BBhi', code))
    require([s[3] for s in insns if s[0] == 0x85] == [131, 132],
            'expected reserve and submit')
    relocs = [i for i, s in enumerate(sections) if s[1] in (4, 9) and s[7] == code_idx]
    require(len(relocs) == 1 and sections[relocs[0]][1] == 9, 'expected SHT_REL')
    r = relocs[0]
    require(len(section(r)) == 16, 'expected a single relocation')
    offset, info = struct.unpack('<QQ', section(r))
    require(info & 0xffffffff == 1 and offset % 8 == 0 and offset + 16 <= len(code),
            'expected R_BPF_64_64')
    slot = offset // 8
    require(insns[slot][0] == 0x18 and insns[slot][1] >> 4 == 0 and
            insns[slot][2:] == (0, 0) and insns[slot + 1] == (0, 0, 0, 0),
            'unexpected map reference')
    symtab_idx = sections[r][6]
    require(symtab_idx == find('.symtab'), 'missing symbol table')
    strtab = section(sections[symtab_idx][6])
    symbols = list(struct.iter_unpack('<IBBHQQ', section(symtab_idx)))
    ref = info >> 32
    require(0 < ref < len(symbols), 'bad relocation target')
    symbol = symbols[ref]
    require(string(strtab, symbol[0]) == 'test_ringbuf' and symbol[3] == find('.maps')
            and symbol[4] == 0, 'wrong ELF map')
    require(any(s[3] == code_idx and s[4] == 0 and s[5] == len(code) and
                string(strtab, s[0]) == 'skfilter_ringbuf_test' for s in symbols),
            'wrong ELF program')
    return fields, code, slot


def main():
    blob = Path(sys.argv[1]).read_bytes()
    fields, code, slot = parse(blob)
    print('PASS platform ELF+BTF', hashlib.sha256(blob).hexdigest(),
          'instructions', len(code) // 8, 'map relocation', slot)
    if len(sys.argv) > 2:
        p = Path(sys.argv[2])
        values = ',\n'.join('    0x%016xULL' % v for (v,) in struct.iter_unpack('<Q', code))
        p.write_text('#define RING_RELOC_INDEX %d\n#define RING_MAP_TYPE %d\n'
                     '#define RING_MAP_BYTES %d\nstatic const uint64_t ring_code[] = {\n%s\n};\n'
                     % (slot, fields['type'], fields['max_entries'], values))


if __name__ == '__main__':
    main()
