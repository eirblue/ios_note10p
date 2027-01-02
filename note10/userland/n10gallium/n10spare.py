#!/usr/bin/env python3
# gpu-port 262 item 1b: a write that discards a whole 2D texture while a job still uses its buffer takes another buffer (Mesa 25.0.7
# panfrost_ptr_map). Without this the other buffer is a new one from the kernel each time (cleared there, and the old handle is only freed when
# the job queue is empty). With it each texture keeps at most two buffers more and they are used in turn; the one written longest ago is
# waited for before it is written again. usage: n10spare.py <mesa source dir>. Every text must be found exactly once.
import sys

base = sys.argv[1] + '/src/gallium/drivers/panfrost/'


def edit(name, pairs):
    text = open(base + name).read()
    for old, new in pairs:
        assert text.count(old) == 1, (name, old, text.count(old))
        text = text.replace(old, new)
    open(base + name, 'w').write(text)


edit('pan_resource.h', [
    ('   struct panfrost_bo *bo;\n',
     '   struct panfrost_bo *bo;\n'
     '   struct panfrost_bo *n10_spare[2];      /* n10spare.py: [0] was replaced before [1] */\n'),
])
edit('pan_resource.c', [
    ('#include "pan_bo.h"\n', '#include "pan_bo.h"\n#include "util/u_atomic.h"\n'),
    ('   if (rsrc->bo)\n      panfrost_bo_unreference(rsrc->bo);\n',
     '   if (rsrc->bo)\n      panfrost_bo_unreference(rsrc->bo);\n'
     '   for (unsigned i = 0; i < 2; i++)\n'
     '      if (rsrc->n10_spare[i])\n'
     '         panfrost_bo_unreference(rsrc->n10_spare[i]);\n'),
    ('         if (!(bo->flags & PAN_BO_SHARED)) {\n            newbo =\n               panfrost_bo_create(dev, panfrost_bo_size(bo), flags, bo->label);\n         }\n',
     '         const bool n10_turn = !copy_resource && resource->target == PIPE_TEXTURE_2D &&\n'
     '                               !(bo->flags & PAN_BO_SHARED);\n'
     '         if (n10_turn && rsrc->n10_spare[1]) {\n'
     '            struct panfrost_bo *old = rsrc->n10_spare[0];\n'
     '            rsrc->n10_spare[0] = rsrc->n10_spare[1];\n'
     '            rsrc->n10_spare[1] = NULL;\n'
     '            /* not one that a batch still to be submitted holds (its gpu_access is not set yet) */\n'
     '            if (p_atomic_read(&old->refcnt) == 1 && panfrost_bo_size(old) == panfrost_bo_size(bo)) {\n'
     '               panfrost_bo_wait(old, INT64_MAX, true);\n'
     '               newbo = old;\n'
     '            } else {\n'
     '               panfrost_bo_unreference(old);\n'
     '            }\n'
     '         }\n'
     '         if (!newbo && !(bo->flags & PAN_BO_SHARED)) {\n            newbo =\n               panfrost_bo_create(dev, panfrost_bo_size(bo), flags, bo->label);\n         }\n'),
    ('            panfrost_bo_unreference(rsrc->bo);\n            rsrc->bo = newbo;\n',
     '            if (n10_turn)\n'
     '               rsrc->n10_spare[rsrc->n10_spare[0] ? 1 : 0] = rsrc->bo;     /* keeps its reference */\n'
     '            else\n'
     '               panfrost_bo_unreference(rsrc->bo);\n'
     '            rsrc->bo = newbo;\n'),
])
print('n10spare ok')
