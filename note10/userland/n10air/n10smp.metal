// v679 (GPU design 58.3): one constexpr sampler per setting; CI prints each one's sampler_state constant. Never drawn.
#include <metal_stdlib>
using namespace metal;
fragment float4 s_clamp(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(address::clamp_to_edge);
    return t.sample(s, p.xy);
}
fragment float4 s_repeat(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(address::repeat);
    return t.sample(s, p.xy);
}
fragment float4 s_mirror(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(address::mirrored_repeat);
    return t.sample(s, p.xy);
}
fragment float4 s_zero(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(address::clamp_to_zero);
    return t.sample(s, p.xy);
}
fragment float4 s_mag(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(mag_filter::linear);
    return t.sample(s, p.xy);
}
fragment float4 s_min(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(min_filter::linear);
    return t.sample(s, p.xy);
}
fragment float4 s_mip(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(mip_filter::linear);
    return t.sample(s, p.xy);
}
fragment float4 s_cmp(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(compare_func::less);
    return t.sample(s, p.xy);
}
fragment float4 s_pixel(float4 p [[position]], texture2d<float> t [[texture(0)]])
{
    constexpr sampler s(coord::pixel);
    return t.sample(s, p.xy);
}
