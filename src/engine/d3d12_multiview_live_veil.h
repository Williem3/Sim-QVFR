// The veil resample per focus box (instance_doubling.cpp resample_veil) and its live eyes' fix ([experiment]
// ace_multiview_live_veil_fix): a focus view's veil (the game's bloom texture, a share of the eye atlas) taken from the
// eye's pixel it shows. Live, the eyes' passes draw each eye packed into the region (eye e at e x the live width, the
// live size), so the eye's pixel lies at the share of its launch place. Pure (no D3D12 calls): the shader and the map.
// (recon: ace/four-views-msaa-live-specks)
#pragma once

#include <cstdint>

namespace simqvfr::mv12 {

// atlas: the eye atlas (2 x eye width, eye height) and the focus view's size; e0/e1: each focus view's x, the eye
// pixel of its top left (x, y); inv: each view's eye pixels per focus pixel (x, y); size: our texture's size, and the
// area a target UV spans when not the atlas.
inline constexpr char kVeilResample[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
SamplerState lin : register(s0);
cbuffer C : register(b0) { float4 atlas; float4 e0; float4 e1; float4 inv; float4 size; };
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
    if (p.x >= (uint)size.x || p.y >= (uint)size.y) return;
    // (size.zw: the area a target UV spans when not the atlas: a focus texture, the focus views over all of it)
    float2 t = size.z > 0 ? size.zw : atlas.xy;
    float2 u = (p + 0.5) / size.xy, uv = u, a = u * t;
    if (a.y < atlas.w && a.x < 2 * atlas.z) {  // a focus view: the eye's pixel it shows (remap_rows' pixel map)
        bool r = a.x >= atlas.z;
        float4 e = r ? e1 : e0;
        float2 k = r ? inv.zw : inv.xy;
        uv = (e.yz + (a - float2(e.x, 0)) * k) / atlas.xy;
    }
    dst[p] = src.SampleLevel(lin, uv, 0);
})";

// The resample's constants (c[20] as resample_veil fills them: 0-3 atlas, 4-7 e0, 8-11 e1, 12-15 inv, 16-19 size) for
// eyes drawn live into lw x lh of each launch eye (eyeW x eyeH): each eye's top-left pixel moved to its place in the
// packed region (x' = e x lw + (x - e x eyeW) x fx, y' = y x fy), its pixels per focus pixel x the share. The target
// layout (atlas, the focus views' places, size) stays. Not called at the launch size: the constants as before.
inline void veil_live_map(float (&c)[20], uint32_t eyeW, uint32_t eyeH, uint32_t lw, uint32_t lh) {
    if (!eyeW || !eyeH || !lw || !lh) return;
    const double fx = static_cast<double>(lw) / eyeW, fy = static_cast<double>(lh) / eyeH;
    for (int e = 0; e < 2; ++e) {
        float* v = c + 4 + 4 * e;
        v[1] = static_cast<float>(e * static_cast<double>(lw) + (v[1] - e * static_cast<double>(eyeW)) * fx);
        v[2] = static_cast<float>(v[2] * fy);
        c[12 + 2 * e] = static_cast<float>(c[12 + 2 * e] * fx);
        c[13 + 2 * e] = static_cast<float>(c[13 + 2 * e] * fy);
    }
}

}  // namespace simqvfr::mv12
