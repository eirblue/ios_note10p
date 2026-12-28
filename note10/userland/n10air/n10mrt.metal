// v681 (GPU design 67.1 item 2): our own fragment function that returns a constant struct for two targets. No system file is used.
#include <metal_stdlib>
using namespace metal;

struct Two { half4 a [[color(0)]]; half4 b [[color(1)]]; };

fragment Two n10_zero()
{
    return Two{ half4(0.0h), half4(0.0h) };
}
