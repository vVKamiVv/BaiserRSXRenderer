// SPDX-License-Identifier: MPL-2.0
// Guest depth and stencil into a depth target. The depth comes from an R32_FLOAT texture of host depth values; a
// draw with `bit` 0 writes it and zeroes the stencil, then each draw with one bit set writes that stencil bit where
// the R8_UNORM texture has it, through the pipeline's stencil write mask. The textures hold the loaded rectangle
// only, whose top-left pixel is `origin` in the target.
[[vk::binding(0, 2)]] Texture2D<float> depth_src : register(t0, space2);
[[vk::binding(1, 2)]] Texture2D<float> stencil_src : register(t1, space2);
[[vk::binding(0, 3)]] cbuffer Load : register(b0, space3)
{
    int2 origin;
    uint bit;
};

float main(float4 pos : SV_Position) : SV_Depth
{
    const int3 p = int3(int2(pos.xy) - origin, 0);
    if (bit != 0 && ((uint)round(stencil_src.Load(p) * 255.0) & bit) == 0) discard;
    return depth_src.Load(p);
}
