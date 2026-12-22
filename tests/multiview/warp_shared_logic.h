// What other files use from warp_shared_logic.cpp.
#pragma once

#include "multiview/common.h"

namespace mv12test {

constexpr char kStereoVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
constexpr char kOneViewVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
float4 main(float2 p : POSITION) : SV_Position { return float4(p + shift.xy, 0.5, 1.0); })";
constexpr char kPixel[] = R"(
float4 main(float4 pos : SV_Position) : SV_Target { return float4(pos.xy, 0.0, 1.0); })";
void live_declared_checks();
void signature_checks();

constexpr uint32_t kEye = 64, kAtlasW = 2 * kEye;  // (a stereo pass is at least 64 pixels an eye)

struct Run {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    void wait() {
        queue->Signal(fence.Get(), ++value);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, e);
        WaitForSingleObject(e, INFINITE);
        CloseHandle(e);
    }
};
std::vector<float> read_slice(Run& r, ID3D12Resource* t, UINT slice,
                              D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET);
std::vector<uint8_t> read_sub0(Run& r, ID3D12Resource* t, D3D12_RESOURCE_STATES state, UINT bpp, UINT& w, UINT& h);
ComPtr<ID3D12Resource> make_filled(Run& r, DXGI_FORMAT f, UINT w, UINT h, UINT bpp,
                                   const std::function<void(UINT, UINT, uint8_t*)>& fill);
int wrong_focus_in(const std::vector<float>& px, UINT w, UINT h, const mv::Geometry& g);
int wrong_focus_pixels(const std::vector<float>& px, const mv::Geometry& g);
void validate_logic_checks();
void vram_logic_checks();
void doubling_logic_checks();
void mask_logic_checks();

}  // namespace mv12test
