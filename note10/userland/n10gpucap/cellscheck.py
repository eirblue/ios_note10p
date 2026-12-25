#!/usr/bin/env python3
"""cellscheck.py <dir>: the references of the cells scenes (GPU design 34.4) against the shape they must have.
<dir>/<scene>.ref holds the pixels as glReadPixels returns them (row 0 = bottom), <scene>.meta "w h tol swap".
cellscheck.py --selftest draws the shape with its own rasteriser and checks that picture.
Prints CELLS PASS, or the first difference of each scene and exits 1."""
import os
import sys

W = 64
BLUE = (0, 0, 255, 255)


def colour(scene, cx, cy):
    return (255, 0, 0, 255) if scene in ('cells', 'cellsn') else (cx * 32 + 16, cy * 32 + 16, 255, 255)


def inside(i, j):
    # pixel (x0 + 1 + i, y0 + 1 + j) of a cell against the triangle (x0+1, y0+1), (x0+7, y0+1), (x0+1, y0+6):
    # its centre is inside when 5 * (i + 0.5) + 6 * (j + 0.5) < 30; 5i + 6j never equals 24.5, so no centre is on an edge
    return 0 <= i <= 5 and 0 <= j <= 4 and 10 * i + 12 * j + 11 < 60


def expected(scene):
    px = [BLUE] * (W * W)
    for cell in range(63):                      # cell 63 (top right) stays background
        cx, cy = cell % 8, cell // 8
        for j in range(5):
            for i in range(6):
                if inside(i, j):
                    px[(8 * cy + 1 + j) * W + 8 * cx + 1 + i] = colour(scene, cx, cy)
    return px


def check(scene, data, tol):
    want = expected(scene)
    if len(data) != W * W * 4:
        return '%s: %d bytes, not %d' % (scene, len(data), W * W * 4)
    bad = 0
    first = None
    for n in range(W * W):
        got = tuple(data[4 * n:4 * n + 4])
        if any(abs(a - b) > tol for a, b in zip(got, want[n])):
            bad += 1
            first = first or (n % W, n // W, got, want[n])
    if bad:
        return '%s: %d wrong pixels, first at x=%d y=%d got %s want %s' % ((scene, bad) + first)
    return None


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    errors, seen = [], 0
    if sys.argv[1] == '--selftest':
        for scene in ('cells', 'cellsv'):
            pic = expected(scene)
            covered = sum(1 for p in pic if p != BLUE)
            if covered != 945 or pic[57 * W + 57] != BLUE or pic[1 * W + 1] == BLUE:
                errors.append('%s: selftest covered=%d' % (scene, covered))
            flat = bytes(v for p in pic for v in p)
            err = check(scene, flat, 0)
            if err:
                errors.append(err)
            spoiled = bytearray(flat)
            spoiled[4 * (9 * W + 9)] ^= 0x80
            if check(scene, bytes(spoiled), 3) is None:
                errors.append('%s: selftest did not see a spoiled pixel' % scene)
        seen = 2
    else:
        for scene in ('cells', 'cellsn', 'cellsv', 'cellsvn'):
            ref = os.path.join(sys.argv[1], scene + '.ref')
            if not os.path.exists(ref):
                continue
            seen += 1
            meta = open(os.path.join(sys.argv[1], scene + '.meta')).read().split()
            if meta[:2] != ['64', '64'] or meta[3] != '0':
                errors.append('%s: meta %s' % (scene, ' '.join(meta)))
                continue
            err = check(scene, open(ref, 'rb').read(), int(meta[2]))
            if err:
                errors.append(err)
    for e in errors:
        print(e)
    if errors or not seen:
        print('CELLS FAIL (%d scenes read)' % seen)
        sys.exit(1)
    print('CELLS PASS (%d scenes)' % seen)


if __name__ == '__main__':
    main()
