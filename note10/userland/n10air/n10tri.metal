// R3a (GPU design 44): our own shader pair for the first translation. No system file is used.
#include <metal_stdlib>
using namespace metal;

struct Uniforms { float4x4 mvp; float4 tint; };
struct In { float4 color [[attribute(0)]]; };
struct Out { float4 position [[position]]; float4 color; };

vertex Out n10_vs(In in [[stage_in]], uint vid [[vertex_id]], constant float4 *pos [[buffer(0)]], constant Uniforms &u [[buffer(1)]])
{
    Out o;
    o.position = u.mvp * pos[vid];
    o.color = in.color * u.tint;
    return o;
}

fragment float4 n10_fs(Out in [[stage_in]])
{
    return float4(in.color.zyx * 0.5f + 0.25f, in.color.a);
}
