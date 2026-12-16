// SPDX-License-Identifier: MPL-2.0
// A triangle over the whole target, from a draw of 3 vertices with no vertex buffer; the scissor picks the pixels.
float4 main(uint id : SV_VertexID) : SV_Position
{
    const float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * 2.0 - 1.0, 0.0, 1.0);
}
