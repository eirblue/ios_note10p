#!/usr/bin/env python3
# n10jobs.py <ours.h> <reference.h> <scene> ...: for each scene the (slot, first job type) of every submit must be equal in two
# headers of n10gpucap/n10cap2h.py: ours from Mesa's gallium driver driven by n10gallium_draw, the reference from GLES.
import re, sys


def jobs(path):
    text = open(path).read()
    table = text.split('n10_cap_jobs[] = {')[1].split('};')[0]
    all_jobs = [(int(s), int(t)) for s, t in re.findall(r'\{ 0x[0-9a-f]+ull, (\d+)u, (\d+)u \}', table)]
    out = {}
    for name, rest in re.findall(r'\{ "(\w+)", ([^}]*)\}', text.split('n10_cap_scenes[] = {')[1]):
        f = rest.split(',')         # w h tol swap njob pad bo0 nbo seg0 nseg job0 ...
        njob, job0 = int(f[4]), int(f[10])
        out[name] = all_jobs[job0:job0 + njob]
    return out


ours, ref = jobs(sys.argv[1]), jobs(sys.argv[2])
bad = 0
for name in sys.argv[3:]:
    a, b = ours.get(name), ref.get(name)
    ok = bool(a) and a == b
    bad += not ok
    print('jobs %-6s %s %s reference %s' % (name, 'ok  ' if ok else 'DIFF', a, b))
sys.exit(1 if bad or len(sys.argv) < 4 else 0)
