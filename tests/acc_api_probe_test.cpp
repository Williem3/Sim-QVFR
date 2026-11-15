// Offline check of ACC's API-level probe (games/acc/api_probe.h) on a WARP device: a UE-shaped frame through the real
// device and context hooks. The device made after the probe's install is hooked at its creation; a vertex shader like
// UE's instanced-stereo ones (eye from SV_InstanceID, the eye index packed for the pixel shader, a clip distance) is
// converted both ways; the pixel shader's SV_Position and eye-index reads are seen; the View buffer is learned from
// the instanced draws' vertex slot 0; draws, dispatches and maps binding it are counted; the census frame is written
// with the View buffer's contents.
#include <cstdio>
#include <cstring>

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "games/acc/api_probe.h"

using Microsoft::WRL::ComPtr;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    failures += ok ? 0 : 1;
}

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors))) {
        std::printf("compile %s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return nullptr;
    }
    return code;
}

constexpr const char* kShaders = R"(
cbuffer View : register(b0) { float4x4 ViewProj; float4 Rest[252]; };
cbuffer InstancedView : register(b2) { float4x4 InstancedViewProj; float4 Rest2[252]; };
struct VOut {
    float4 pos : SV_Position;
    nointerpolation uint eye : PACKED_EYE_INDEX;
    float clip : SV_ClipDistance1;
};
VOut vs(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    VOut o;
    uint eye = instance % 2;
    float2 uv = float2((vertex << 1) & 2, vertex & 2);
    float4 p = float4(uv * 2 - 1, 0.5, 1);
    o.pos = mul(eye == 0 ? ViewProj : InstancedViewProj, p);
    o.pos.x = o.pos.x * 0.5 + (eye == 0 ? -0.5 : 0.5) * o.pos.w;
    o.eye = eye;
    o.clip = 1;
    return o;
}
float4 ps(float4 pos : SV_Position, nointerpolation uint eye : PACKED_EYE_INDEX) : SV_Target {
    return float4(pos.xy * Rest[0].xy, eye, 1);
}
float4 vs_full(uint vertex : SV_VertexID) : SV_Position {
    float2 uv = float2((vertex << 1) & 2, vertex & 2);
    return float4(uv * 2 - 1, 0, 1);
}
RWTexture2D<float4> output : register(u0);
[numthreads(8, 8, 1)] void cs(uint3 id : SV_DispatchThreadID) { output[id.xy] = Rest[0]; }
)";

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    acc::ApiProbeConfig config;
    config.on = true;
    config.censusFrame = 3;
    check(acc::api_probe_install(config), "the probe installs");

    // A device made after the install (a runtime's own, at xrCreateSession) is left alone: only the session's is hooked.
    ComPtr<ID3D11Device> device, runtimeDevice;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr,
                                 &context)) ||
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &runtimeDevice,
                                 nullptr, nullptr))) {
        std::printf("FAIL no WARP device\n");
        return 1;
    }
    void* const runtimeVtable = *reinterpret_cast<void**>(runtimeDevice.Get());
    acc::api_probe_device(device.Get());
    check(*reinterpret_cast<void**>(runtimeDevice.Get()) == runtimeVtable, "another device's vtable left as it was");
    const ComPtr<ID3DBlob> vsCode = compile(kShaders, "vs", "vs_5_0"), psCode = compile(kShaders, "ps", "ps_5_0"),
                           fullCode = compile(kShaders, "vs_full", "vs_5_0"), csCode = compile(kShaders, "cs", "cs_5_0");
    if (!vsCode || !psCode || !fullCode || !csCode)
        return 1;
    ComPtr<ID3D11VertexShader> vs, full;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> cs;
    device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs);
    device->CreateVertexShader(fullCode->GetBufferPointer(), fullCode->GetBufferSize(), nullptr, &full);
    device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps);
    device->CreateComputeShader(csCode->GetBufferPointer(), csCode->GetBufferSize(), nullptr, &cs);
    acc::ApiProbeTotals t = acc::api_probe_totals();
    check(t.vsDistinct == 2 && t.vsSecondView == 2, "both vertex shaders seen at creation, converted for NVIDIA's second view");
    check(t.vsInstanced == 2 && t.vsInstancedCreated == 2, "and given instanced twins that D3D11 creates");
    check(t.psDistinct == 1 && t.psReadPosition == 1 && t.psEyeIndex == 1,
          "the pixel shader's SV_Position and UE's eye index read");
    acc::api_probe_device(device.Get());  // a second session with the same device: nothing hooked twice

    // UE's View uniform buffer (4 KB, dynamic, filled by Map) and another constant buffer.
    D3D11_BUFFER_DESC bd = {4096, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ComPtr<ID3D11Buffer> view, instancedView, other;
    device->CreateBuffer(&bd, nullptr, &view);
    device->CreateBuffer(&bd, nullptr, &instancedView);
    bd.ByteWidth = 256;
    device->CreateBuffer(&bd, nullptr, &other);
    // Targets: a scene target with depth, and a UAV target for the compute pass.
    D3D11_TEXTURE2D_DESC td = {128, 64, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ComPtr<ID3D11Texture2D> color, depthTex;
    device->CreateTexture2D(&td, nullptr, &color);
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    device->CreateTexture2D(&td, nullptr, &depthTex);
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    device->CreateRenderTargetView(color.Get(), nullptr, &rtv);
    device->CreateDepthStencilView(depthTex.Get(), nullptr, &dsv);

    for (int frame = 0; frame < 6; ++frame) {
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(context->Map(view.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float* f = static_cast<float*>(m.pData);
            std::memset(f, 0, 4096);
            f[0] = f[5] = f[10] = f[15] = 1;
            f[16] = static_cast<float>(frame + 1);
            context->Unmap(view.Get(), 0);
        }
        // The scene: instanced-stereo draws, View at vertex slot 1 and InstancedView at 2 (slot 0 a small one, as UE's
        // shaders often have).
        ID3D11RenderTargetView* r = rtv.Get();
        context->OMSetRenderTargets(1, &r, dsv.Get());
        const D3D11_VIEWPORT eyes = {0, 0, 128, 32, 0, 1};
        context->RSSetViewports(1, &eyes);
        ID3D11Buffer* vcb[3] = {other.Get(), view.Get(), instancedView.Get()};
        context->VSSetConstantBuffers(0, 3, vcb);
        context->PSSetConstantBuffers(0, 1, vcb + 1);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (int i = 0; i < 250; ++i)
            context->DrawInstanced(3, 2, 0, 0);
        // A per-view full-screen pass: View at pixel slot 0, the left eye's viewport, no depth.
        context->OMSetRenderTargets(1, &r, nullptr);
        const D3D11_VIEWPORT left = {0, 0, 64, 32, 0, 1};
        context->RSSetViewports(1, &left);
        context->VSSetShader(full.Get(), nullptr, 0);
        context->Draw(3, 0);
        // A per-view compute pass.
        context->OMSetRenderTargets(0, nullptr, nullptr);
        if (!uav)
            device->CreateUnorderedAccessView(color.Get(), nullptr, &uav);
        ID3D11UnorderedAccessView* u = uav.Get();
        context->CSSetUnorderedAccessViews(0, 1, &u, nullptr);
        context->CSSetConstantBuffers(0, 1, vcb + 1);
        context->CSSetShader(cs.Get(), nullptr, 0);
        context->Dispatch(8, 4, 1);
        ID3D11UnorderedAccessView* none = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        acc::api_probe_frame_end();
    }
    t = acc::api_probe_totals();
    char what[200];
    std::snprintf(what, sizeof(what), "the View buffer learned from the two-eye draws' same-size vertex buffers: %u bytes", t.viewSize);
    check(t.viewSize == 4096, what);
    check(t.sampledFrames >= 1 && t.pairDraws >= 250, "a sampled frame's instanced-stereo draws counted");
    check(t.viewDraws >= 1 && t.viewDispatches >= 1, "a full-screen draw and a dispatch binding the View buffer counted");
    check(t.cbMapped >= 6 && t.cbCreated >= 2, "constant buffers created and mapped counted");
    std::snprintf(what, sizeof(what), "the census frame written: %llu passes, %llu View buffer contents saved (with each pass's snapshots)",
                  t.censusLines, t.viewBuffersSaved);
    // The buffer as last written, and each pass's snapshot: scene VS1 VS2 PS0, full-screen the same, compute CS0.
    check(t.censusLines >= 3 && t.viewBuffersSaved == 8, what);
    acc::api_probe_stop();
    std::printf("%s\n", failures ? "acc_api_probe_test: FAILED" : "acc_api_probe_test: all passed");
    return failures ? 1 : 0;
}
