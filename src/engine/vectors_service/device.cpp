// The vector helper's device objects (engine/vectors_service.h): the world's shaders, the GPU cameras' shaders
// compiled off the render thread, a view's textures and the precision self-tests.
#include "engine/vectors_service.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <chrono>
#include <cstring>
#include <future>

#include "log.h"
#include "engine/context_hooks.h"
#include "engine/vectors_service/shaders.h"
#include "engine/vectors_service/state.h"
#include "engine/vectors_volumes.h"

namespace simqvfr::vectors {

namespace vectors_impl {

bool ensure_device(State& s, ID3D11Device* device) {
    if (s.device.Get() == device) return s.vs && s.ps && s.constants && s.gpuConstants && s.raster;
    // Another device (a game that made its device again): everything of the old one let go.
    reset_volumes(s);
    for (auto& view : s.slots)
        for (Slot& slot : view) slot = Slot();
    for (EyeCall& e : s.eyes) e = EyeCall();
    s.psCamSelf.Reset(), s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset(), s.camSelfState = 0;
    s.vs.Reset(), s.ps.Reset(), s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.constants.Reset(),
        s.gpuConstants.Reset();
    s.raster.Reset();
    s.device = device;
    s.shadersFailed = s.gpuShadersFailed = false;
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "vs", "vs_4_0", flags, 0,
                          &vsCode, &errors)) ||
        FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "ps", "ps_4_0", flags, 0,
                          &psCode, &errors)) ||
        FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &s.vs)) ||
        FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &s.ps))) {
        s.shadersFailed = true;
        logf("vectors: the service's shaders couldn't be made on this device%s%s", errors ? ": " : "",
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
    }
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Constants);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_BUFFER_DESC gd = bd;
    gd.ByteWidth = sizeof(GpuConstants);
    if (FAILED(device->CreateBuffer(&bd, nullptr, &s.constants)) ||
        FAILED(device->CreateBuffer(&gd, nullptr, &s.gpuConstants)) ||
        FAILED(device->CreateRasterizerState(&rd, &s.raster))) {
        logf("vectors: the service's constant buffers or rasterizer state couldn't be made");
        s.psCamSelf.Reset(), s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset(), s.camSelfState = 0;
        s.vs.Reset(), s.ps.Reset(), s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.constants.Reset(),
            s.gpuConstants.Reset();
        s.raster.Reset();
        return false;
    }
    return true;
}

// The GPU cameras' bytecode: compiling it takes about half a second (its large camera arrays), so it is compiled once a
// process on a thread of its own, started at the first call that hands its cameras as buffers; until it is done such
// calls are refused ("being made"), never stalling the game's thread.
std::shared_future<GpuBlobs> gpu_blobs(State& s) {
    std::lock_guard guard(s.compileMutex);
    if (!s.gpuBlobs.valid())
        s.gpuBlobs = std::async(std::launch::async, [] {
                         while (holdCompile.load()) Sleep(1);  // (the tests' hold)
                         GpuBlobs b;
                         const unsigned long long start = GetTickCount64();
                         ComPtr<ID3DBlob> errors;
                         const D3D_SHADER_MACRO gpu[] = {{"GPU_CAMERA", "1"}, {nullptr, nullptr}};
                         const UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
                         // Shader Model 5: its bytecode carries relative_view's `precise` to the driver's compiler.
                         if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "vs",
                                               "vs_5_0", flags, 0, &b.vs, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "ps",
                                               "ps_5_0", flags, 0, &b.ps, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr, "probe",
                                               "ps_5_0", flags, 0, &b.probe, &errors)) ||
                             FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", gpu, nullptr,
                                               "selftest", "ps_5_0", flags, 0, &b.selftest, &errors))) {
                             b.vs.Reset(), b.ps.Reset(), b.probe.Reset(), b.selftest.Reset();
                             b.errors = errors ? static_cast<const char*>(errors->GetBufferPointer()) : "";
                         }
                         b.ms = GetTickCount64() - start;
                         return b;
                     }).share();
    return s.gpuBlobs;
}

// The GPU cameras' shaders on this device: 1 made, 0 still being compiled, -1 can't be made (logged once).
int ensure_gpu_shaders(State& s, ID3D11Device* device) {
    if (s.vsGpu && s.psGpu && s.psProbe && s.camSelfRead) return 1;
    if (s.gpuShadersFailed) return -1;
    if (device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
        s.gpuShadersFailed = true;
        logf(
            "vectors: the GPU cameras' shaders need a feature level 11 device (Shader Model 5, whose bytecode carries "
            "`precise` to the driver): this device is below it");
        return -1;
    }
    const std::shared_future<GpuBlobs> blobs = gpu_blobs(s);
    if (blobs.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    const GpuBlobs& b = blobs.get();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (!b.vs || !b.ps || !b.probe || !b.selftest ||
        FAILED(device->CreateVertexShader(b.vs->GetBufferPointer(), b.vs->GetBufferSize(), nullptr, &s.vsGpu)) ||
        FAILED(device->CreatePixelShader(b.ps->GetBufferPointer(), b.ps->GetBufferSize(), nullptr, &s.psGpu)) ||
        FAILED(device->CreatePixelShader(b.probe->GetBufferPointer(), b.probe->GetBufferSize(), nullptr, &s.psProbe)) ||
        FAILED(device->CreatePixelShader(b.selftest->GetBufferPointer(), b.selftest->GetBufferSize(), nullptr,
                                         &s.psCamSelf)) ||
        FAILED(device->CreateTexture2D(&td, nullptr, &s.camSelfTarget)) ||
        FAILED(device->CreateRenderTargetView(s.camSelfTarget.Get(), nullptr, &s.camSelfRtv)) ||
        FAILED(device->CreateTexture2D(&rd, nullptr, &s.camSelfRead))) {
        s.gpuShadersFailed = true;
        s.vsGpu.Reset(), s.psGpu.Reset(), s.psProbe.Reset(), s.psCamSelf.Reset();
        s.camSelfTarget.Reset(), s.camSelfRtv.Reset(), s.camSelfRead.Reset();
        logf("vectors: the GPU cameras' shaders couldn't be made on this device%s%s", b.errors.empty() ? "" : ": ",
             b.errors.c_str());
        return -1;
    }
    logf("vectors: the GPU cameras' shaders made on this device (compiled in %llu ms on a thread of their own)", b.ms);
    return 1;
}

bool ensure_slot(ID3D11Device* device, Slot& slot, unsigned w, unsigned h) {
    if (slot.motion && slot.w == w && slot.h == h) return true;
    Slot made;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w, td.Height = h, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.Format = DXGI_FORMAT_R16G16_FLOAT;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.motion))) return false;
    td.Format = DXGI_FORMAT_R32_FLOAT;
    if (FAILED(device->CreateTexture2D(&td, nullptr, &made.depth)) ||
        FAILED(device->CreateRenderTargetView(made.motion.Get(), nullptr, &made.motionRtv)) ||
        FAILED(device->CreateRenderTargetView(made.depth.Get(), nullptr, &made.depthRtv)) ||
        FAILED(device->CreateShaderResourceView(made.motion.Get(), nullptr, &made.motionSrv)) ||
        FAILED(device->CreateShaderResourceView(made.depth.Get(), nullptr, &made.depthSrv)))
        return false;
    slot.motion = made.motion, slot.depth = made.depth;
    slot.motionRtv = made.motionRtv, slot.depthRtv = made.depthRtv;
    slot.motionSrv = made.motionSrv, slot.depthSrv = made.depthSrv;
    slot.w = w, slot.h = h;
    return true;
}

// The precision self-test's draw (once per device, inside the caller's state guard), and its read-back at a later call
// (never waiting) with its one line.
void self_test_draw(State& s, ID3D11DeviceContext* context) {
    VolConstants k{};
    const SelfTest t = self_test();
    std::memcpy(&k, t.in, sizeof(t.in));
    update_buffer(context, s.volConstants.Get(), &k, sizeof(k), s.cost, true);
    context->OMSetRenderTargets(1, s.selfRtv.GetAddressOf(), nullptr);
    context->PSSetConstantBuffers(0, 1, s.volConstants.GetAddressOf());
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.psSelf.Get(), nullptr, 0);
    context->OMSetDepthStencilState(nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, 4, 1, 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->CopyResource(s.selfRead.Get(), s.selfTarget.Get());
    ++s.cost.draws, ++s.cost.copies;
    s.selfState = 1;
}
void self_test_read(State& s, ID3D11DeviceContext* context) {
    if (s.selfState != 1) return;
    context_hooks::Bypass bypass;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(s.selfRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
    float got[16];
    std::memcpy(got, m.pData, sizeof(got));
    context->Unmap(s.selfRead.Get(), 0);
    s.selfState = 2;
    double worst = 0;
    if (self_test_holds(got, self_test(), worst))
        logf(
            "vectors: the volume shaders' precise arithmetic holds on this device (10 km from the origin: %.2g units "
            "off)",
            worst);
    else
        logf(
            "vectors: the volume shaders' precise arithmetic does not hold on this device: object vectors far from the "
            "origin lose precision (about %.2f px at 10 km for an object 10 units away in a 2600-pixel eye; %.2g units "
            "off; an error-free sum's error gave %g, wanted 1)",
            worst / 10.0 * 1500.0, worst, got[1]);
}

// The GPU cameras' precision self-test: drawn once per device inside the caller's state guard, read back at a later
// call (never waiting), one line.
void camera_self_test_draw(State& s, ID3D11DeviceContext* context) {
    GpuConstants k{};
    const CameraSelfTest t = camera_self_test();
    std::memcpy(k.post, t.in, sizeof(k.post));
    std::memcpy(k.postBefore, t.in + 16, sizeof(k.postBefore));
    context->UpdateSubresource(s.gpuConstants.Get(), 0, nullptr, &k, 0, 0);
    ++s.cost.updates;
    context->OMSetRenderTargets(1, s.camSelfRtv.GetAddressOf(), nullptr);
    context->PSSetConstantBuffers(0, 1, s.gpuConstants.GetAddressOf());
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->PSSetShader(s.psCamSelf.Get(), nullptr, 0);
    const D3D11_VIEWPORT vp{0, 0, 1, 1, 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->CopyResource(s.camSelfRead.Get(), s.camSelfTarget.Get());
    ++s.cost.draws, ++s.cost.copies;
    s.camSelfState = 1;
}
void camera_self_test_read(State& s, ID3D11DeviceContext* context) {
    if (s.camSelfState != 1) return;
    context_hooks::Bypass bypass;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(s.camSelfRead.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) return;
    float got[4];
    std::memcpy(got, m.pData, sizeof(got));
    context->Unmap(s.camSelfRead.Get(), 0);
    s.camSelfState = 2;
    double worst = 0;
    if (camera_self_test_holds(got, camera_self_test(), worst))
        logf(
            "vectors: the GPU cameras' precise arithmetic holds on this device (10 km from the origin: %.2g units off)",
            worst);
    else
        logf(
            "vectors: the GPU cameras' precise arithmetic does not hold on this device: cameras far from the origin "
            "lose precision (their relative translation %.2g units off at 10 km)",
            worst);
}

}  // namespace vectors_impl

using namespace vectors_impl;

bool self_test_compiled(void* contextPtr, bool withPrecise, float (&out)[16]) {
    auto* context = static_cast<ID3D11DeviceContext*>(contextPtr);
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    // `precise` defined away: the same shader as the compiler alone would make it (it folds the error terms to 0).
    const D3D_SHADER_MACRO none[] = {{"precise", ""}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, "vectors_service", nullptr, nullptr, "vs", "vs_4_0", 0, 0,
                          &vsCode, &errors)) ||
        FAILED(D3DCompile(kVolumeShader, sizeof(kVolumeShader) - 1, "vectors_volumes", withPrecise ? nullptr : none,
                          nullptr, "selftest", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psCode, &errors)))
        return false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Texture2D> target, read;
    ComPtr<ID3D11RenderTargetView> rtv;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(VolConstants), bd.Usage = D3D11_USAGE_DEFAULT, bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    VolConstants k{};
    const SelfTest t = self_test();
    std::memcpy(&k, t.in, sizeof(t.in));
    const D3D11_SUBRESOURCE_DATA init{&k, 0, 0};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4, td.Height = 1, td.MipLevels = td.ArraySize = 1, td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT, td.Usage = D3D11_USAGE_DEFAULT, td.BindFlags = D3D11_BIND_RENDER_TARGET;
    D3D11_TEXTURE2D_DESC rd = td;
    rd.Usage = D3D11_USAGE_STAGING, rd.BindFlags = 0, rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) ||
        FAILED(device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) ||
        FAILED(device->CreateBuffer(&bd, &init, &cb)) || FAILED(device->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(device->CreateRenderTargetView(target.Get(), nullptr, &rtv)) ||
        FAILED(device->CreateTexture2D(&rd, nullptr, &read)))
        return false;
    context->ClearState();
    context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D11_VIEWPORT vp{0, 0, 4, 1, 0, 1};
    context->RSSetViewports(1, &vp);
    context->Draw(3, 0);
    context->CopyResource(read.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(context->Map(read.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    std::memcpy(out, m.pData, sizeof(out));
    context->Unmap(read.Get(), 0);
    context->ClearState();
    return true;
}

}  // namespace simqvfr::vectors
