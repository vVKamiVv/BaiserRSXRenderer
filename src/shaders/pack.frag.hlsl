// SPDX-License-Identifier: MPL-2.0
// A depth target's depth as the guest's bits, for write-back (docs/plan.md, "Hardware facts"). `mode` is the format:
// 0 Z16 (unorm16), 1 Z24S8 (unorm24), 2 16-bit float depth (E4M12, bias 16), 3 24-bit float depth (E8M16), which
// the host holds as the float with bits (d << 5) + 0x00800000 (src/surface.h, brr_depth_to_host).
[[vk::binding(0, 2)]] Texture2D<float> depth : register(t0, space2);
[[vk::binding(0, 3)]] cbuffer Pack : register(b0, space3)
{
    uint mode;
};

// Round to nearest and saturate at 0xFFFF, in integers: a float multiply would flush E = 0's values to 0.
uint e4m12(float z)
{
    if (!(z > 0.0)) return 0; // -0 and NaN too
    const uint u = asuint(clamp(z, 0.0, asfloat(0x3F7FF800u)));
    const int e = int(u >> 23) - 111;
    if (e >= 1) return (u - (111u << 23) + 0x400u) >> 11;
    const int s = 12 - e; // E = 0: the value is M * 2^-27
    if (u == 0 || s >= 25) return 0;
    const uint m = (u & 0x7FFFFFu) | 0x800000u;
    return (m + (1u << (s - 1))) >> s;
}

uint main(float4 pos : SV_Position) : SV_Target0
{
    const float z = depth.Load(int3(pos.xy, 0));
    if (mode == 0) return (uint)round(saturate(z) * 65535.0);
    if (mode == 1) return (uint)round(saturate(z) * 16777215.0);
    if (mode == 2) return e4m12(z);
    return (max(asuint(z), 0x00800000u) - 0x00800000u) >> 5; // a target cleared to 0.0 holds 0
}
