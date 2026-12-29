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

// v678 (GPU design 54.3): the Metal parts C3..C10. The host check (R3b) translates these same functions.
fragment float4 n10c_fs(Out in [[stage_in]])
{
    return in.color;
}

// C3: the vertex descriptor's attributes
struct Attributes { float4 position [[attribute(0)]]; float4 color [[attribute(1)]]; };

vertex Out n10c3_vs(Attributes in [[stage_in]])
{
    Out o;
    o.position = in.position;
    o.color = in.color;
    return o;
}

// C5, C6: the texture over the whole target
struct Uv { float4 position [[position]]; float2 uv; };

vertex Uv n10c5_vs(uint vid [[vertex_id]], constant float4 *pos [[buffer(0)]])
{
    Uv o;
    o.position = pos[vid];
    o.uv = float2((pos[vid].x + 1.0f) * 0.5f, (1.0f - pos[vid].y) * 0.5f);
    return o;
}

fragment float4 n10c5_fs(Uv in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])
{
    return t.sample(s, in.uv);
}

// v685 (gpu-port 83.5, C33): one level of the texture, by number
fragment float4 n10c33_fs(Uv in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float *lod [[buffer(0)]])
{
    return t.sample(s, in.uv, level(lod[0]));
}

// C6: half values, a branch, a switch, mix, clamp, fwidth
fragment half4 n10c6_fs(Uv in [[stage_in]], texture2d<half> t [[texture(0)]], sampler s [[sampler(0)]])
{
    half4 c = t.sample(s, in.uv);
    half2 p = half2(in.position.xy) / 64.0h;
    half r, g;

    if (in.position.x < 32.0f) {
        r = mix(p.x, c.r, 0.5h);
    } else {
        r = clamp(p.y * 2.0h - 0.5h, 0.0h, 1.0h);
    }
    switch (int(in.position.y) >> 4) {
    case 0: g = 0.25h; break;
    case 1: g = 0.5h; break;
    case 2: g = c.g; break;
    default: g = 0.75h; break;
    }
    half b = saturate(fwidth(half(in.uv.x)) * 8.0h);
    return half4(r, g, b, 1.0h);
}

// v679 (GPU design 58.3), C6b: four constant samplers over uv -0.5..1.5, one per quarter: clamp and repeat, nearest (top) and linear
fragment float4 n10c6b_fs(Uv in [[stage_in]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler clamp_nearest(address::clamp_to_edge, filter::nearest);
    constexpr sampler repeat_nearest(address::repeat, filter::nearest);
    constexpr sampler clamp_linear(address::clamp_to_edge, filter::linear);
    constexpr sampler repeat_linear(address::repeat, filter::linear);
    float x = in.position.x, y = in.position.y;
    float2 uv = float2((x < 32.0f ? x : x - 32.0f) / 16.0f - 0.5f, (y < 32.0f ? y : y - 32.0f) / 16.0f - 0.5f);
    float4 a = t.sample(clamp_nearest, uv), b = t.sample(repeat_nearest, uv);
    float4 c = t.sample(clamp_linear, uv), d = t.sample(repeat_linear, uv);

    return y < 32.0f ? (x < 32.0f ? a : b) : (x < 32.0f ? c : d);
}

// C10: what the translator refuses: a loop, the bits of a half
fragment float4 n10c_loop_fs(Out in [[stage_in]], constant uint *count [[buffer(0)]])
{
    float a = in.color.x;

    for (uint i = 0; i < count[0]; i++) {
        a = a * 0.5f + in.color.y;
    }
    return float4(a, 0.0f, 0.0f, 1.0f);
}

fragment float4 n10c_bits_fs(Out in [[stage_in]])
{
    half h = half(in.color.x);
    ushort u = as_type<ushort>(h);

    return float4(float(u) / 65535.0f, 0.0f, 0.0f, 1.0f);
}

// v682 (GPU design 71.6): colour targets 0..2
struct Two { float4 a [[color(0)]]; float4 b [[color(1)]]; };
struct One { float4 a [[color(0)]]; };
struct Cover { float cover [[color(2)]]; };
struct Three { float4 a [[color(0)]]; float4 b [[color(1)]]; float c [[color(2)]]; };

// C22, C23: two targets, two colours
fragment Two n10c22_fs(Out in [[stage_in]])
{
    Two o;
    o.a = in.color;
    o.b = float4(1.0f - in.color.rgb, 1.0f);
    return o;
}

// C24: additive coverage in target 2 (R32Float); red input adds 0.2
fragment Cover n10c24_add_fs(Out in [[stage_in]])
{
    Cover o;
    o.cover = in.color.r * 0.2f;
    return o;
}

// C24: reads target 2 and fills target 0
fragment One n10c24_read_fs(Out in [[stage_in]], float cover [[color(2)]])
{
    One o;
    o.a = float4(cover, 1.0f - cover, 0.0f, in.color.a);
    return o;
}

// C25: reads target 0 and changes it
fragment float4 n10c25_fs(Out in [[stage_in]], float4 old [[color(0)]])
{
    return float4(1.0f - old.rgb, in.color.a);
}

// C26: three targets
fragment Three n10c26_fs(Out in [[stage_in]])
{
    Three o;
    o.a = in.color;
    o.b = in.color;
    o.c = 1.0f;
    return o;
}

// C27: a constant return for two targets, both zero
fragment Two n10c27_fs()
{
    Two o = { float4(0.0f), float4(0.0f) };
    return o;
}

// C29 (v683): reads the coverage in target 2 and writes all three; target 2 goes back to zero
fragment Three n10c29_fs(Out in [[stage_in]], float cover [[color(2)]])
{
    Three o;
    o.a = float4(cover, 1.0f - cover, 0.0f, in.color.a);
    o.b = float4(0.0f, cover, 1.0f - cover, in.color.a);
    o.c = 0.0f;
    return o;
}

// v689 (gpu-port 97.5, C38): a 3D texture at the depth z[0]
fragment float4 n10c38_fs(Uv in [[stage_in]], texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant float *z [[buffer(0)]])
{
    return t.sample(s, float3(in.uv, z[0]));
}

// v689 (C39): a shader pair that nothing else makes
vertex Uv n10c39_vs(uint vid [[vertex_id]], constant float4 *pos [[buffer(0)]])
{
    Uv o;
    o.position = pos[vid];
    o.uv = pos[vid].yx * 0.5f + 0.5f;
    return o;
}

fragment float4 n10c39_fs(Uv in [[stage_in]])
{
    float2 p = in.uv * 3.0f;
    float a = fract(p.x * p.y + p.x), b = fract(p.y * 2.0f - p.x);

    return float4(a, b, max(a, b) * 0.5f, 1.0f);
}

/* v690 C40 (gpu-port 101.3): fixed words of buffer 0 read by both stages; words 0 and 1 by the vertex shader, words 2 and 3 by the fragment shader */
struct C40 { float4 p [[position]]; float2 v; };

vertex C40 n10c40_vs(uint vid [[vertex_id]], constant float4 *pos [[buffer(1)]], constant uint *u [[buffer(0)]])
{
	C40 o;

	o.p = pos[vid];
	o.v = float2(float(u[0] & 255u), float(u[1] & 255u)) / 255.0;
	return o;
}

fragment float4 n10c40_fs(C40 in [[stage_in]], constant uint *u [[buffer(0)]])
{
	return float4(in.v.x, in.v.y, float(u[2] & 255u) / 255.0, float(u[3] & 255u) / 255.0);
}

// v693 (gpu-port 114.4) C43 f, g: a vector read and written at an index from the loop. u = rounds, start
fragment float4 n10c43_f_fs(Out in [[stage_in]], constant uint *u [[buffer(0)]])
{
    const uint4 v = uint4(u[0] + 2u, u[0] * 5u, 77u, 201u);
    uint sum = 0;

    for (uint i = 0; i < u[0]; i++) {
        sum = (sum * 3u + v[(i + u[1]) & 3u]) & 255u;
    }
    return float4(float(sum) / 255.0f, 0.0f, 0.0f, 1.0f);
}

fragment float4 n10c43_g_fs(Out in [[stage_in]], constant uint *u [[buffer(0)]])
{
    uint4 v = uint4(1u, 2u, 3u, 4u);

    for (uint i = 0; i < u[0]; i++) {
        v[i & 3u] = (v[(i + 1u) & 3u] + i) & 255u;
    }
    return float4(v) / 255.0f;
}

// v691 C43 (gpu-port 105.4): loops whose round count only the GPU sees. u = rounds, inner rounds, stop sum
fragment float4 n10c43_a_fs(Out in [[stage_in]], constant uint *u [[buffer(0)]])
{
    uint x = 1;

    for (uint i = 0; i < u[0]; i++) {
        x = (x * 5u + i) & 255u;
    }
    return float4(float(x) / 255.0f, 0.0f, 0.0f, 1.0f);
}

fragment float4 n10c43_b_fs(Out in [[stage_in]], constant uint *u [[buffer(0)]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(filter::nearest);
    uint sum = 0, i = 0;

    for (; i < u[0]; i++) {
        sum += uint(t.sample(s, float2((float(i) + 0.5f) / 16.0f, 0.5f)).x * 255.0f + 0.5f);
        if (sum > u[2]) {
            break;
        }
    }
    return float4(float(sum & 255u) / 255.0f, float(i & 255u) / 255.0f, 0.0f, 1.0f);
}

fragment float4 n10c43_c_fs(Out in [[stage_in]], constant uint *u [[buffer(0)]])
{
    uint x = 1;

    for (uint i = 0; i < u[0]; i++) {
        for (uint j = 0; j < u[1]; j++) {
            x = (x * 3u + j + i) & 255u;
        }
    }
    return float4(float(x) / 255.0f, 0.0f, 0.0f, 1.0f);
}

fragment float4 n10c43_e_fs(Out in [[stage_in]], constant uint *u [[buffer(0)]])
{
    uint a = 10, b = 200;

    for (uint i = 0; i < u[0]; i++) {
        const uint old = a;

        a = b;
        b = old + 1u;
    }
    return float4(float(a & 255u) / 255.0f, float(b & 255u) / 255.0f, 0.0f, 1.0f);
}
