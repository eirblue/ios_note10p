// v676 (GPU design 50, part C2): our own shader pair for the first Metal draw: no attributes, two constant buffers by Metal index.
#include <metal_stdlib>
using namespace metal;

struct Out { float4 position [[position]]; float4 color; };

vertex Out n10c2_vs(uint vid [[vertex_id]], constant float4 *pos [[buffer(0)]], constant float4 *col [[buffer(1)]])
{
    Out o;
    o.position = pos[vid];
    o.color = col[vid];
    return o;
}

fragment float4 n10c2_fs(Out in [[stage_in]])
{
    return float4(in.color.zyx * 0.5f + 0.25f, in.color.a);
}
