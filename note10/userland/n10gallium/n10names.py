"""Every n10g_* / n10mesa_* name that the bundle or the helper looks up must be exported by n10mesa.dylib (gpu-port 124.1; v695 missed two and
the driver stayed off). Reads the Mach-O symbol table, so it runs in CI and on the PC on the received file.
usage: python3 n10names.py <userland dir> <n10mesa.dylib>"""
import re
import struct
import sys
from pathlib import Path


def exported(path):
    b = Path(path).read_bytes()
    magic, _, _, _, ncmds = struct.unpack_from('<5I', b, 0)
    assert magic == 0xfeedfacf, 'not a thin 64-bit Mach-O'
    at = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<2I', b, at)
        if cmd == 2:  # LC_SYMTAB
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', b, at + 8)
            names = set()
            for i in range(nsyms):
                strx, kind = struct.unpack_from('<IB', b, symoff + 16 * i)
                if kind & 0x01 and kind & 0x0e and not kind & 0xe0:  # external, defined, no debug entry
                    names.add(b[stroff + strx:b.index(0, stroff + strx)].decode())
            return names
        at += size
    raise AssertionError('no symbol table')


def wanted(userland):
    names = set()
    for f in (p for d in ('n10metal', 'n10bthelper') for p in sorted(Path(userland, d).iterdir()) if p.suffix in ('.c', '.m')):
        names.update(re.findall(r'"((?:n10g|n10mesa)_[a-z0-9_]+)"', f.read_text(encoding='utf-8')))
    assert names, 'no looked-up name found'
    return names


if __name__ == '__main__':
    want, have = wanted(sys.argv[1]), exported(sys.argv[2])
    missing = sorted(n for n in want if '_' + n not in have)
    for n in missing:
        print('missing: ' + n)
    print('n10names: %d looked up, %d missing' % (len(want), len(missing)))
    sys.exit(1 if missing else 0)
