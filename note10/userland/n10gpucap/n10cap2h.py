#!/usr/bin/env python3
# GPU design 31.4: capture files of the Mesa scenes -> n10_gpu_caps.h for the helper's ladder D, plus the host check H13.
#   python3 n10cap2h.py <dir> <scene> [<scene> ...] > n10_gpu_caps.h        (report on stderr; exit 1 if no scene is usable)
# Per scene in <dir>: <scene>.cap (written by n10cap.so), <scene>.ref (RGBA8, rows as glReadPixels returns them),
# <scene>.meta (one text line: width height tolerance swap).
import struct, sys, zlib, os

PAGE = 4096
G4 = 1 << 32
NOEXEC, HEAP = 1, 2
BO_MAX, CLIENT_MAX, PREMAP_MAX, BOS_MAX = 16 << 20, 32 << 20, 16 << 20, 120

class Bad(Exception):
    pass

def need(ok, msg):
    if not ok:
        raise Bad(msg)

def read_cap(path):
    d = open(path, 'rb').read()
    need(d[:8] == b'N10CAP1\0', 'magic')
    p, recs = 8, []
    while p < len(d):
        tag, req, jc, nbo, _ = struct.unpack_from('<IIQII', d, p); p += 24
        need(tag == 0x53, 'record tag')
        bos = []
        for _ in range(nbo):
            va, size, flags, npages = struct.unpack_from('<QQII', d, p); p += 24
            pages = {}
            for _ in range(npages):
                idx, _z = struct.unpack_from('<II', d, p); p += 8
                pages[idx] = d[p:p + PAGE]; p += PAGE
                need(len(pages[idx]) == PAGE, 'short page')
            bos.append((va, size, flags, pages))
        recs.append((jc, req, sorted(bos, key=lambda b: b[0])))
    need(recs, 'no submit')
    return recs

class Mem:
    def __init__(self, bos):
        self.bos = bos
    def bo_of(self, va, n=1):
        for i, (b, size, flags, pages) in enumerate(self.bos):
            if b <= va and va + n <= b + size:
                return i
        return -1
    def rd(self, va, n):
        i = self.bo_of(va, n)
        need(i >= 0, 'address %x (+%d) is in no buffer' % (va, n))
        b, size, flags, pages = self.bos[i]
        need(not flags & HEAP, 'address %x is in the heap' % va)
        out = b''
        while n:
            off = va - b
            pg = pages.get(off // PAGE, bytes(PAGE))
            k = min(n, PAGE - off % PAGE)
            out += pg[off % PAGE:off % PAGE + k]
            va += k; n -= k
        return out
    def w32(self, va):
        return struct.unpack('<I', self.rd(va, 4))[0]
    def w64(self, va):
        return struct.unpack('<Q', self.rd(va, 8))[0]

def table_clear(W, H, color):
    """the words of design 28.5 for one RGBA8 target (addresses left 0)"""
    j = [0] * 16; f = [0] * 16; r = [0] * 16
    j[4] = 0x00010013; j[9] = ((W - 1) >> 4) | ((H - 1) >> 4) << 16
    f[8] = f[10] = (W - 1) | (H - 1) << 16; f[11] = 0x01001080; f[12] = 0x00010000
    r[0] = 0x04000000; r[1] = 0x86888299
    r[12] = r[13] = r[14] = r[15] = color
    return j, f, r

def scene(dirn, name, rep):
    w, h, tol, swap = [int(x) for x in open(os.path.join(dirn, name + '.meta')).read().split()[:4]]
    recs = read_cap(os.path.join(dirn, name + '.cap'))
    need(len(recs) <= 4, 'more than 4 submits')
    # The replay loads the memory of the last submit. An earlier submit must have seen the same bytes, or zero where Mesa wrote
    # later (the fragment job may be written between the two submits), and none of its buffers may be gone.
    bos = recs[-1][2]
    last = dict((b[0], b) for b in bos)
    for k, (jc, req, b) in enumerate(recs[:-1]):
        later = 0
        for va, size, flags, pages in b:
            l = last.get(va)
            need(l is not None and l[1] == size and l[2] == flags, 'buffer %x of submit %d is gone or changed at the last submit' % (va, k))
            for idx, pg in pages.items():
                lp = l[3].get(idx, bytes(PAGE))
                need(pg == lp or all(x == 0 or x == y for x, y in zip(pg, lp)), 'memory at %x changed after submit %d' % (va + idx * PAGE, k))
            later += sum(1 for idx in l[3] if l[3][idx] != pages.get(idx, bytes(PAGE)))
        rep.append('  submit %d saw %d of %d buffers; %d pages were written after it' % (k, len(b), len(bos), later + sum(len(x[3]) for x in bos if x[0] not in dict((y[0], 1) for y in b))))
    mem = Mem(bos)
    # H13f: what the kernel service takes
    need(len(bos) <= BOS_MAX, 'too many buffers')
    heap, total, end = 0xffff, 0, 0
    for i, (va, size, flags, pages) in enumerate(bos):
        need(va % PAGE == 0 and size % PAGE == 0 and size > 0, 'buffer %x not page sized' % va)
        need(va >= end, 'buffers overlap at %x' % va)
        end = va + size
        need(end <= G4, 'buffer %x ends above 4 GiB' % va)
        if flags & HEAP:
            need(heap == 0xffff, 'two heaps'); heap = i
            need(not pages, 'heap with content')
            total += min(size, PREMAP_MAX)
        else:
            need(size <= BO_MAX, 'buffer %x larger than 16 MiB' % va)
            total += size
        if not flags & NOEXEC:      # Linux Panfrost: executable buffers keep clear of a 4 GiB boundary
            need(va % G4 != 0 and end % G4 != 0 and G4 - va % G4 > (16 << 20), 'executable buffer %x at a 4 GiB boundary' % va)
        rep.append('  bo %2d va=%09x bytes=%07x flags=%x pages=%d' % (i, va, size, flags, len(pages)))
    need(total <= CLIENT_MAX, 'buffers need %d bytes' % total)
    # job chains
    jobs = []
    for k, (jc, req, _) in enumerate(recs):
        slot = 0 if req & 1 else 1
        types, at = [], jc
        while at:
            need(at % 64 == 0, 'job %x not 64-byte aligned' % at)
            need(len(types) < 64, 'chain too long')
            types.append((mem.w32(at + 16) >> 1) & 0x7f)
            at = mem.w64(at + 24)
        if slot == 0:
            need(all(t == 9 for t in types), 'fragment submit with job types %s' % types)
        else:
            need(all(t in (1, 2, 3, 4, 5, 6, 7, 10) for t in types), 'slot 1 submit with job types %s' % types)      # slot feature word 0x4FE
        jobs.append((jc, slot, types[0]))
        rep.append('  submit %d jc=%09x slot=%d types=%s' % (k, jc, slot, types))
    need(jobs[-1][1] == 0 and all(j[1] == 1 for j in jobs[:-1]), 'the last submit, and only it, must be the fragment job')
    # colour target from the fragment job
    jc = jobs[-1][0]
    fbdp = mem.w64(jc + 40)
    tag, fbd = fbdp & 0x3f, fbdp & ~0x3f
    need(tag & 1, 'framebuffer is not the multi-target layout')
    rt = fbd + 0x80 + (0x40 if tag & 2 else 0)
    f8 = mem.w32(fbd + 32)
    need((f8 & 0xffff) + 1 == w and (f8 >> 16) + 1 == h, 'framebuffer is %dx%d, not %dx%d' % ((f8 & 0xffff) + 1, (f8 >> 16) + 1, w, h))
    r1 = mem.w32(rt + 4)
    need(r1 & 1 and (r1 >> 8) & 0xf == 2, 'target 0 is not a linear write-back (word 1 = %08x)' % r1)
    target, stride = mem.w64(rt + 32), mem.w32(rt + 40)
    need(stride >= w * 4 and stride % 4 == 0, 'row stride %d' % stride)
    ti = mem.bo_of(target, stride * (h - 1) + w * 4)
    need(ti >= 0 and not bos[ti][2] & HEAP, 'target %x is not inside one buffer' % target)
    rep.append('  fbd=%09x tag=%x rt=%09x target=%09x (bo %d) stride=%d rt1=%08x tiler=%09x' % (fbd, tag, rt, target, ti, stride, r1, mem.w64(fbd + 56)))
    if name == 'clear':             # oracle for design 28.5 (information only: Mesa's value wins)
        j, f, r = table_clear(w, h, 0xff332211)
        skip = {('job', 10), ('job', 11), ('fbd', 4), ('fbd', 5), ('rt', 8), ('rt', 9), ('rt', 10)}
        n = 0
        for nm, base, tab in (('job', jc, j), ('fbd', fbd, f), ('rt', rt, r)):
            for i in range(16):
                v = mem.w32(base + 4 * i)
                if (nm, i) not in skip and v != tab[i]:
                    rep.append('  clear diff %s[%d] mesa=%08x table=%08x' % (nm, i, v, tab[i])); n += 1
        rep.append('  clear against the table of 28.5: %d words differ' % n)
    # reference picture in target memory order
    ref = open(os.path.join(dirn, name + '.ref'), 'rb').read()
    need(len(ref) == w * h * 4, 'reference size')
    px = list(struct.unpack('<%dI' % (w * h), ref))
    if swap:
        px = [(p & 0xff00ff00) | (p & 0xff) << 16 | (p >> 16) & 0xff for p in px]
    crc = zlib.crc32(struct.pack('<%dI' % (w * h), *px))
    runs = []
    if w * h <= 4096:
        for p in px:
            if runs and runs[-1][1] == p:
                runs[-1][0] += 1
            else:
                runs.append([1, p])
    # segments: non-zero bytes, 8-byte granules, neighbours joined
    segs = []
    for va, size, flags, pages in bos:
        first = len(segs)           # a segment stays inside its buffer: the shim puts buffers side by side
        for idx in sorted(pages):
            pg = pages[idx]
            a = 0
            while a < PAGE and pg[a:a + 8] == bytes(8):
                a += 8
            if a == PAGE:
                continue
            b = PAGE
            while pg[b - 8:b] == bytes(8):
                b -= 8
            at = va + idx * PAGE + a
            if len(segs) > first and segs[-1][0] + len(segs[-1][1]) == at:
                segs[-1][1] += pg[a:b]
            else:
                segs.append([at, bytearray(pg[a:b])])
    rep.append('  %d segments, %d bytes; reference %d runs, crc %08x' % (len(segs), sum(len(s[1]) for s in segs), len(runs), crc))
    return dict(name=name, w=w, h=h, tol=tol, swap=swap, bos=bos, heap=heap, jobs=jobs, target=target, stride=stride, runs=runs, crc=crc, segs=segs)

def emit(scs, out):
    bos, segs, jobs, ref, data, rows = [], [], [], [], bytearray(), []
    for s in scs:
        bo0, seg0, job0, ref0 = len(bos), len(segs), len(jobs), len(ref)
        bos += ['{ 0x%xull, 0x%xu, %du },' % (va, size, flags) for va, size, flags, _ in s['bos']]
        for va, b in s['segs']:
            segs.append('{ 0x%xull, %du, %du },' % (va, len(b), len(data))); data += b
        jobs += ['{ 0x%xull, %du, %du },' % j for j in s['jobs']]
        for n, p in s['runs']:
            ref += [n, p]
        rows.append('{ "%s", %d, %d, %d, %d, %d, 0, %d, %d, %d, %d, %d, 0x%xu, 0x%xull, %du, %du, %du, 0x%08xu },' % (
            s['name'], s['w'], s['h'], s['tol'], s['swap'], len(s['jobs']), bo0, len(s['bos']), seg0, len(s['segs']), job0, s['heap'],
            s['target'], s['stride'], ref0, len(s['runs']), s['crc']))
    w = out.write
    w('/* generated by n10cap2h.py (GPU design 31.4); do not edit */\n#ifndef N10_GPU_CAPS_H\n#define N10_GPU_CAPS_H\n#include <stdint.h>\n\n')
    w('#define N10_CAP_SCENES %du\n#define N10_CAP_NOEXEC 1u\n#define N10_CAP_HEAP 2u\n\n' % len(scs))
    w('struct n10_cap_bo { uint64_t va; uint32_t bytes, flags; };\n')
    w('struct n10_cap_seg { uint64_t va; uint32_t bytes, off; };\t/* bytes at n10_cap_data + off */\n')
    w('struct n10_cap_job { uint64_t jc; uint32_t slot, type; };\n')
    w('struct n10_cap_scene {\n\tchar name[8];\n\tuint16_t w, h;\n\tuint8_t tol, swap, njob, pad;\n\tuint16_t bo0, nbo, seg0, nseg, job0, heap;\t/* heap: index among the scene\'s buffers, 0xffff = none */\n')
    w('\tuint64_t target;\n\tuint32_t stride, ref0, nref, crc;\t/* nref pairs (count, pixel word) from n10_cap_ref + ref0; 0 = CRC only */\n};\n\n')
    if not scs:
        w('#endif\n')
        return 0, 0
    def arr(decl, items, per):
        w('static const %s[] = {\n' % decl)
        for i in range(0, len(items), per):
            w('\t' + ' '.join(items[i:i + per]) + '\n')
        w('};\n')
    arr('struct n10_cap_bo n10_cap_bos', bos, 3)
    arr('struct n10_cap_seg n10_cap_segs', segs, 4)
    arr('struct n10_cap_job n10_cap_jobs', jobs, 4)
    arr('uint32_t n10_cap_ref', ['0x%xu,' % v for v in ref] or ['0u,'], 12)
    arr('uint8_t n10_cap_data', ['%d,' % v for v in data] or ['0,'], 32)
    arr('struct n10_cap_scene n10_cap_scenes', rows, 1)
    w('#endif\n')
    return len(data), len(ref) * 4

def main():
    dirn, names = sys.argv[1], sys.argv[2:]
    scs = []
    for n in names:
        rep = []
        try:
            need(len(n) <= 7, 'name longer than 7')
            s = scene(dirn, n, rep)
            scs.append(s)
            print('scene %s: ok' % n, file=sys.stderr)
        except (Bad, OSError, struct.error) as e:
            print('scene %s: DROPPED: %s' % (n, e), file=sys.stderr)
        for l in rep:
            print(l, file=sys.stderr)
    sizes = emit(scs, sys.stdout)
    print('scenes %d of %d; data %d bytes, reference %d bytes' % (len(scs), len(names), sizes[0], sizes[1]), file=sys.stderr)
    return 0 if scs else 1

if __name__ == '__main__':
    sys.exit(main())
