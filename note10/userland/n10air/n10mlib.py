#!/usr/bin/env python3
# n10mlib.py <file.metallib> <out dir>: write each function's bitcode to <out dir>/<name>.bc (container layout: GPU design 12.2).
import os, re, struct, sys

d = open(sys.argv[1], 'rb').read()
assert d[:4] == b'MTLB'
fl_off, _, _, _, _, _, bc_off, _ = struct.unpack_from('<8Q', d, 0x18)
count = struct.unpack_from('<I', d, fl_off)[0]
at = fl_off + 4
for _ in range(count):
    size = struct.unpack_from('<I', d, at)[0]
    tag_at, tags = at + 4, {}
    while tag_at < at + size and d[tag_at:tag_at + 4] != b'ENDT':
        n = struct.unpack_from('<H', d, tag_at + 4)[0]
        tags[d[tag_at:tag_at + 4]] = d[tag_at + 6:tag_at + 6 + n]
        tag_at += 6 + n
    name = tags[b'NAME'].rstrip(b'\0').decode()
    assert re.fullmatch(r'[A-Za-z0-9_]+', name), name
    off = bc_off + struct.unpack_from('<Q', tags[b'OFFT'], 16)[0]
    length = struct.unpack('<Q', tags[b'MDSZ'])[0]
    assert off + length <= len(d)
    open(os.path.join(sys.argv[2], name + '.bc'), 'wb').write(d[off:off + length])
    print(name, length)
    at += size
