// SPDX-License-Identifier: MPL-2.0
// A colour and a depth from uniforms. Depth and stencil clears use the depth; the passes that read a stencil bit
// back use the colour. Which of the two reaches the target is pipeline state.
[[vk::binding(0, 3)]] cbuffer Const : register(b0, space3)
{
    float4 colour;
    float depth;
};

struct Out {
    float4 colour : SV_Target0;
    float depth : SV_Depth;
};

Out main()
{
    Out o;
    o.colour = colour;
    o.depth = depth;
    return o;
}
