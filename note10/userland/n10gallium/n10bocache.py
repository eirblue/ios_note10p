#!/usr/bin/env python3
# GPU design 105.1: the buffer cache of pan_bo.c is on, but only for the two pools whose content is written before it is read ("Batch pool",
# "Varyings"). Textures and MTLBuffers keep coming zeroed from the kernel: they neither enter the cache nor take a buffer from it. An unused
# buffer stays 30 s. n10_bo_evict_all (n10drm.h) gives the kept buffers back. usage: n10bocache.py <mesa source dir>
# Every text must be found exactly once.
import re
import sys

path = sys.argv[1] + '/src/gallium/drivers/panfrost/pan_bo.c'
text = open(path).read()


def once(pattern, new):
    global text
    found = re.findall(pattern, text)
    assert len(found) == 1, (path, pattern, len(found))
    text = re.sub(pattern, lambda m: new(m), text)


pools = """
static struct panfrost_device *n10_cache_dev;

static bool
n10_pool(const char *label)
{
   return label && (!strcmp(label, "Batch pool") || !strcmp(label, "Varyings"));
}

"""
once(r'static struct panfrost_bo \*\s+panfrost_bo_cache_fetch\(', lambda m: pools.lstrip('\n') + m.group(0))     # before the first use
once(r'(if \(bo->flags & PAN_BO_SHARED \|\| dev->debug & PAN_DBG_NO_CACHE)\)(\s+return false;)',
     lambda m: m.group(1) + ' || !n10_pool(bo->label))' + m.group(2) + '\n   n10_cache_dev = dev;')
once(r'(panfrost_bo_cache_fetch\(struct panfrost_device \*dev, size_t size,\s+uint32_t flags, const char \*label, bool dontwait\)\s*\{\n)',
     lambda m: m.group(1) + '   if (!n10_pool(label))\n      return NULL;\n')
# v695 (gpu-port 119.2): a cached buffer keeps its mapping; panfrost_bo_mmap returns at once for it. One the cache refuses is unmapped as before.
once(r'[ \t]+panfrost_bo_munmap\(bo\);\n(?=\s+if \(dev->debug & \(PAN_DBG_TRACE)', lambda m: '')
once(r'if \(!panfrost_bo_cache_put\(bo\)\)\s+panfrost_bo_free\(bo\);',
     lambda m: 'if (!panfrost_bo_cache_put(bo)) {\n         panfrost_bo_munmap(bo);\n         panfrost_bo_free(bo);\n      }')
once(r'time\.tv_sec - entry->last_used <= 2\b', lambda m: 'time.tv_sec - entry->last_used <= 30')
text = '#include <string.h>\n#include "n10drm.h"\n' + text
text += """
void
n10_bo_evict_all(void)
{
   if (n10_cache_dev)
      panfrost_bo_cache_evict_all(n10_cache_dev);
}
"""
open(path, 'w').write(text)
print('n10bocache ok')
