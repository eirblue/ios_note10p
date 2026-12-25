# H11 (GPU design 28.5): the words of a clear-only fragment job on Mali-G76, packed field by field from the layout
# table of Mesa's genxml v7.xml, in the output format of h11.c (which runs n10_gpu_frag.h). The two outputs must be equal:
#   python h11.py > h11-py.txt ; compare with h11-c.txt
def put(words, word, bit, size, val):
    assert 0 <= val < (1 << size), (word, bit, size, val)
    v = val << bit
    words[word] |= v & 0xffffffff
    if v >> 32:
        words[word + 1] |= v >> 32
def log2(v):
    assert v and (v & (v - 1)) == 0
    return v.bit_length() - 1
def frag(va, target, stride, W, H, color):
    fbd, smp = va + 0x80, va + 0x200
    j = [0] * 16                                    # Job Header (8 words) + Fragment Job Payload (8 words)
    put(j, 4, 0, 1, 1)                              # Is 64b
    put(j, 4, 1, 7, 9)                              # Type = Fragment
    put(j, 4, 16, 16, 1)                            # Index
    put(j, 8, 0, 12, 0); put(j, 8, 16, 12, 0)       # Bound Min X, Y (tiles)
    put(j, 9, 0, 12, (W - 1) >> 4); put(j, 9, 16, 12, (H - 1) >> 4)   # Bound Max X, Y (tiles)
    tag = 1 | 0 << 1 | (1 - 1) << 2                 # Framebuffer pointer: Type, ZS CRC Extension present, Render target count - 1
    put(j, 10, 0, 64, fbd | tag)
    f = [0] * 32                                    # Framebuffer Parameters (16 words) + Framebuffer Padding (16 words)
    put(f, 0, 0, 3, 0); put(f, 0, 3, 3, 0); put(f, 0, 6, 3, 0)        # Pre Frame 0, Pre Frame 1, Post Frame = Never
    put(f, 4, 0, 64, smp)                           # Sample Locations
    put(f, 6, 0, 64, 0)                             # Frame Shader DCDs
    put(f, 8, 0, 16, W - 1); put(f, 8, 16, 16, H - 1)                 # Width, Height (minus 1)
    put(f, 9, 0, 16, 0); put(f, 9, 16, 16, 0)       # Bound Min X, Y
    put(f, 10, 0, 16, W - 1); put(f, 10, 16, 16, H - 1)               # Bound Max X, Y
    put(f, 11, 0, 3, log2(1))                       # Sample Count (log2)
    put(f, 11, 3, 3, 0)                             # Sample Pattern = Single-sampled
    put(f, 11, 6, 3, 2)                             # Tie-Break Rule = MINUS_180_IN_0_OUT
    put(f, 11, 9, 4, log2(16 * 16))                 # Effective Tile Size (log2 of the pixel count)
    put(f, 11, 19, 4, 1 - 1)                        # Render Target Count (minus 1)
    put(f, 11, 24, 8, 1024 >> 10)                   # Color Buffer Allocation (shr 10)
    put(f, 12, 16, 2, 1)                            # Z Internal Format = D24
    put(f, 14, 0, 64, 0)                            # Tiler
    r = [0] * 16                                    # Render Target
    put(r, 0, 4, 12, 0 >> 4)                        # Internal Buffer Offset (shr 4)
    put(r, 0, 26, 6, 1)                             # Internal Format = R8G8B8A8
    put(r, 1, 0, 1, 1)                              # Write Enable
    put(r, 1, 3, 5, 19)                             # Writeback Format = R8G8B8A8
    put(r, 1, 8, 4, 2)                              # Writeback Block Format = Linear
    put(r, 1, 12, 2, 0)                             # Writeback MSAA = Single
    put(r, 1, 14, 1, 0)                             # sRGB
    put(r, 1, 15, 1, 1)                             # Dithering Enable
    put(r, 1, 16, 12, 0 | 1 << 3 | 2 << 6 | 3 << 9) # Swizzle R, G, B, A
    put(r, 1, 31, 1, 1)                             # Clean Pixel Write Enable
    put(r, 8, 0, 64, target)                        # RGB: Base
    put(r, 10, 0, 32, stride)                       # RGB: Row Stride
    put(r, 11, 0, 32, 0)                            # RGB: Surface Stride
    for i in range(4):
        r[12 + i] = color                           # Clear: Color 0..3
    s = [0] * 64                                    # sample positions: 32 positions, origin, padding (u16 x, y each)
    s[0] = 128 | 128 << 16
    s[32] = 128 | 128 << 16
    return va, j, f, r, s
def show(name, w):
    print(name + ''.join(' %08x' % x for x in w))
jc, j, f, r, s = frag(0x10400000, 0x10402000, 256, 64, 64, 0xff332211)
print('jc %x' % jc); show('job', j); show('fbd', f); show('rt ', r); show('smp', s); print('after a5a5a5a5')
jc, j, f, r, s = frag(0x10401000, 0x10402000, 256, 48, 32, 0xff665544)
print('jc %x' % jc); show('job', j); show('fbd', f); show('rt ', r)
