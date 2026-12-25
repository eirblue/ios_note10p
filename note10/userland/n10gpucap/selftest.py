# self test of n10cap2h.py with synthetic captures (GPU design 31.4): the clear job of design 28.5 at the addresses of ladder F,
# and bad inputs that must be dropped. Run: python selftest.py   (needs ../../v669-ref/h11.py's packer: copied here as frag())
import struct, subprocess, sys, os, zlib, io, contextlib
here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
src = open(os.path.join(here, 'h11.py')).read().split("def show")[0]
exec(src)
PAGE = 4096
def cap(path, recs):
    d = b'N10CAP1\0'
    for jc, req, bos in recs:
        d += struct.pack('<IIQII', 0x53, req, jc, len(bos), 0)
        for va, size, flags, pages in bos:
            d += struct.pack('<QQII', va, size, flags, len(pages))
            for idx in sorted(pages):
                d += struct.pack('<II', idx, 0) + pages[idx]
    open(path, 'wb').write(d)
def page(words_at):
    b = bytearray(PAGE)
    for off, ws in words_at:
        b[off:off + 4 * len(ws)] = struct.pack('<%dI' % len(ws), *ws)
    return bytes(b)
d = os.path.join(here, 'st'); os.makedirs(d, exist_ok=True)
va, j, f, r, s = frag(0x10400000, 0x10402000, 256, 64, 64, 0xff332211)
pg = page([(0, j), (0x80, f), (0x100, r), (0x200, s)])
good = [(0x10400000, 0x6000, 1, {0: pg})]
cap(os.path.join(d, 'clear.cap'), [(0x10400000, 1, good)])
open(os.path.join(d, 'clear.ref'), 'wb').write(struct.pack('<I', 0xff332211) * 4096)
open(os.path.join(d, 'clear.meta'), 'w').write('64 64 0 0\n')
# a two-submit scene: a null-like vertex chain of two jobs on slot 1 (types 5 -> 7), then the fragment job; a heap; an executable buffer
vj = [0] * 16; vj[4] = 5 << 1 | 1 | 1 << 16; vj[6] = 0x10401040
tj = [0] * 16; tj[4] = 7 << 1 | 1 | 2 << 16
pg1 = page([(0, vj), (0x40, tj)])
full = b'\x22' * PAGE         # two adjacent buffers, full to the edge: their segments must not be joined
side = [(0x10406000, 0x1000, 1, {0: full}), (0x10407000, 0x1000, 1, {0: full})]
heap = [(0xf8000000, 0x8000000, 3, {})]
bos2 = [(0x10400000, 0x6000, 1, {0: pg, 1: pg1})] + side + [(0x20000000, 0x1000, 0, {0: b'\x11' * PAGE})] + heap
bos1 = [(0x10400000, 0x6000, 1, {1: pg1})] + side + heap      # what the first submit saw: no fragment job yet, no executable buffer yet
cap(os.path.join(d, 'tri.cap'), [(0x10401000, 0, bos1), (0x10400000, 1, bos2)])
ref = [0xffff0000] * 4096
for i in range(100, 200): ref[i] = 0xff0000ff
open(os.path.join(d, 'tri.ref'), 'wb').write(struct.pack('<4096I', *ref))
open(os.path.join(d, 'tri.meta'), 'w').write('64 64 0 1\n')
# bad ones
cap(os.path.join(d, 'b1.cap'), [(0x10400000, 1, [(0x10400000, 0x6000, 1, {0: pg}), (0xffff0000, 0x10000, 0, {})])])   # executable at 4 GiB
cap(os.path.join(d, 'b2.cap'), [(0x10400000, 0, good + side), (0x10400000, 1, good)])                                # a buffer gone
pgx = bytearray(pg); pgx[0x100 + 32:0x100 + 40] = struct.pack('<Q', 0x30000000)                                    # target in no buffer
cap(os.path.join(d, 'b3.cap'), [(0x10400000, 1, [(0x10400000, 0x6000, 1, {0: bytes(pgx)})])])
cap(os.path.join(d, 'b4.cap'), [(0x10400000, 0, good)])                                                            # fragment job on slot 1
pgy = bytearray(pg1); pgy[0x10] ^= 0x40                                                                           # a byte of the first chain changed later
cap(os.path.join(d, 'b5.cap'), [(0x10401000, 0, [(0x10400000, 0x6000, 1, {1: bytes(pgy)})] + bos1[1:]), (0x10400000, 1, bos2)])
for n in ('b1', 'b2', 'b3', 'b4', 'b5'):
    open(os.path.join(d, n + '.ref'), 'wb').write(bytes(16384)); open(os.path.join(d, n + '.meta'), 'w').write('64 64 0 0\n')
p = subprocess.run([sys.executable, os.path.join(here, 'n10cap2h.py'), d, 'clear', 'tri', 'b1', 'b2', 'b3', 'b4', 'b5'], capture_output=True, text=True)
open(os.path.join(d, 'out.h'), 'w', newline='\n').write(p.stdout)
print(p.stderr)
e = p.stderr
ok = p.returncode == 0
ok &= 'scene clear: ok' in e and 'scene tri: ok' in e
ok &= 'clear against the table of 28.5: 0 words differ' in e
ok &= 'target=010402000 (bo 0) stride=256' in e
ok &= "submit 0 jc=010401000 slot=1 types=[5, 7]" in e and "submit 1 jc=010400000 slot=0 types=[9]" in e
ok &= all('scene %s: DROPPED' % n in e for n in ('b1', 'b2', 'b3', 'b4', 'b5'))
ok &= 'memory at 10401000 changed after submit 0' in e and 'is gone or changed at the last submit' in e
ok &= 'submit 0 saw 4 of 5 buffers; 2 pages were written after it' in e
h = p.stdout
ok &= '{ 0x10406000ull, 4096u,' in h and '{ 0x10407000ull, 4096u,' in h          # not joined across the two buffers
ok &= ('crc %08x' % zlib.crc32(struct.pack('<I', 0xff332211) * 4096)) in e
print('SELFTEST', 'PASS' if ok else 'FAIL')
