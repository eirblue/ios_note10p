#!/usr/bin/env python3
# GPU design 101.1: in panfrost_emit_const_buf a pushed word of a user block may come from a real buffer (our MTLBuffer at an offset), not only
# from a user pointer. usage: n10cbuf0.py <mesa source dir>. Both texts must be found exactly once.
import re
import sys

path = sys.argv[1] + '/src/gallium/drivers/panfrost/pan_cmdstream.c'
text = open(path).read()
check = r'assert\(!cb->buffer && cb->user_buffer &&\s*"only user buffers use this path"\);'
line = r'mapped_ubo = cb->user_buffer \+ cb->buffer_offset;'
for pattern in (check, line):
    assert len(re.findall(pattern, text)) == 1, (path, pattern, len(re.findall(pattern, text)))
new = """if (src.offset + 4 > cb->buffer_size) {
            memset(push_cpu + i, 0, 4);
            continue;
         }
         if (cb->user_buffer) {
            mapped_ubo = cb->user_buffer + cb->buffer_offset;
         } else if (cb->buffer) {
            /* our buffers always have a CPU mapping, the GPU never writes them and a pass ends before the next one */
            struct panfrost_bo *bo = pan_resource(cb->buffer)->bo;
            panfrost_bo_mmap(bo);
            mapped_ubo = bo->ptr.cpu ? (const uint8_t *)bo->ptr.cpu + cb->buffer_offset : NULL;
         } else {
            mapped_ubo = NULL;
         }"""
text, n = re.subn(check + r'\s*' + line, lambda m: new, text)
assert n == 1, (path, 'the two texts are not together', n)
open(path, 'w').write(text)
print('n10cbuf0 ok')
