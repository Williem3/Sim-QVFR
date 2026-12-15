// Offline check of the DXIL edits by semantics (engine/dxil_rewrite.h), gate F0 of the four-view stereo route.
// Synthetic shaders compiled here with dxcompiler (a stereo vertex shader: eye = SV_InstanceID & 1 written to
// SV_ViewportArrayIndex; a per-eye vertex shader; a pixel shader that reads SV_Position) at shader models 6.0, 6.5 and
// 6.6, with and without reflection: each round trip and each transform must validate (dxil.dll), the validator's hash must
// be the container checksum, and on WARP the pipelines are made and one draw puts the focus copies where the remap says,
// their pixel shader seeing its eye's pixel coordinates.
//
//   sim_qvfr_tests dxil_rewrite_test [--hardware] [--corpus <folder of a game's .bin/.dxil containers> [--lower-valver]]
//   sim_qvfr_tests dxil_rewrite_test --ir <container> stereo|pereye|pixel   (one shader's edited IR, or the refusal)
// The corpus run (local only, never a game's shaders in the repository) counts round trips, transforms and pipelines
// made from each vertex shader, with the reasons of the refusals. The DXC folder: SIM_QVFR_DXC_DIR, else the Windows SDK's.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "engine/dxbc_patch.h"
#include "engine/dxil_rewrite.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace dxil = simqvfr::dxil;

namespace {

bool hardware = false;

constexpr char kStereoVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut {
    float4 pos : SV_Position;
    nointerpolation uint inst : INSTANCE_INDEX;
    uint vp : SV_ViewportArrayIndex;
};
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
}
)";

constexpr char kPerEyeVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
float4 main(float2 p : POSITION) : SV_Position { return float4(p + shift.xy, 0.5, 1.0); }
)";

constexpr char kPixel[] = R"(
float4 main(float4 pos : SV_Position) : SV_Target { return float4(pos.xy, 0.0, 1.0); }
)";

constexpr char kPixelNoPosition[] = R"(
float4 main(nointerpolation uint inst : INSTANCE_INDEX) : SV_Target { return float4(inst, 0.0, 0.0, 1.0); }
)";

std::vector<uint8_t> compile(const char* source, const wchar_t* profile, bool strip, const wchar_t* entry = L"main") {
    std::vector<std::wstring> args = {L"-T", profile, L"-E", entry, L"-O3"};
    if (strip) {  // as games ship them: no reflection, no debug name
        args.push_back(L"-Qstrip_reflect");
        args.push_back(L"-Qstrip_debug");
    }
    std::string error;
    std::vector<uint8_t> code = dxil::compile_hlsl(source, args, &error);
    if (code.empty()) std::printf("     compile failed: %s\n", error.c_str());
    return code;
}

bool hash_is_checksum(const std::vector<uint8_t>& c) {
    uint32_t sum[4];
    simqvfr::dxbc::checksum(c.data(), c.size(), sum);
    return c.size() > 20 && std::memcmp(c.data() + 4, sum, 16) == 0;
}

// ---- offline: every variant's round trip and transforms validate ----

struct Variant {
    const wchar_t* sm;
    bool strip;
};

int offline_ok = 0, offline_total = 0;

void offline_variant(const Variant& v) {
    char tag[64];
    std::snprintf(tag, sizeof(tag), "sm %ls%s", v.sm, v.strip ? " stripped" : "");
    const std::wstring vsProfile = std::wstring(L"vs_") + v.sm, psProfile = std::wstring(L"ps_") + v.sm;
    const auto stereo = compile(kStereoVs, vsProfile.c_str(), v.strip);
    const auto perEye = compile(kPerEyeVs, vsProfile.c_str(), v.strip);
    const auto pixel = compile(kPixel, psProfile.c_str(), v.strip);
    const auto pixelNoPos = compile(kPixelNoPosition, psProfile.c_str(), v.strip);
    std::string what;
    auto note = [&](bool ok, const std::string& text) {
        ++offline_total;
        offline_ok += ok ? 1 : 0;
        check(ok, (std::string(tag) + ": " + text).c_str());
    };
    note(!stereo.empty() && !perEye.empty() && !pixel.empty() && !pixelNoPos.empty(), "the fixtures compile");
    if (stereo.empty() || perEye.empty() || pixel.empty()) return;
    for (const auto* shader : {&stereo, &perEye, &pixel}) {
        dxil::Options o;
        const dxil::Result r = dxil::rewrite(shader->data(), shader->size(), o);
        note(r.error.empty() && r.validated && hash_is_checksum(r.container),
             "round trip of the " + (r.stage.empty() ? std::string("?") : r.stage) +
                 " validates, hash = container checksum" + (r.error.empty() ? "" : " (" + r.error + ")"));
    }
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    const dxil::Result q = dxil::rewrite(stereo.data(), stereo.size(), o);
    note(q.error.empty() && q.changed && q.validated && hash_is_checksum(q.container),
         "stereo->quad validates" + (q.error.empty() ? " (" + q.notes + ")" : " (" + q.error + ")"));
    o.transform = dxil::Transform::kPerEyeToPair;
    const dxil::Result p = dxil::rewrite(perEye.data(), perEye.size(), o);
    note(p.error.empty() && p.changed && p.validated,
         "per-eye->pair validates" + (p.error.empty() ? " (" + p.notes + ")" : " (" + p.error + ")"));
    // F1b's per-eye twin: the focus from the pass flag (no instance read at all), slice 1, the view output.
    dxil::Options pf = o;
    pf.focusFromFlag = pf.arrayIndex = pf.viewOutput = true;
    const dxil::Result pff = dxil::rewrite(perEye.data(), perEye.size(), pf);
    note(pff.error.empty() && pff.changed && pff.validated,
         "per-eye->pair with the focus from the flag validates (no unused instance read)" +
             (pff.error.empty() ? "" : " (" + pff.error + ")"));
    o.transform = dxil::Transform::kPixelFocusToEye;
    o.linkedVs = q.container.data();
    o.linkedVsSize = q.container.size();
    const dxil::Result f = dxil::rewrite(pixel.data(), pixel.size(), o);
    note(f.error.empty() && f.changed && f.validated,
         "pixel focus->eye (behind stereo->quad) validates" +
             (f.error.empty() ? " (" + f.notes + ")" : " (" + f.error + ")"));
    o.linkedVs = p.container.data();
    o.linkedVsSize = p.container.size();
    o.firstFocusViewport = 1;
    const dxil::Result f1 = dxil::rewrite(pixel.data(), pixel.size(), o);
    note(f1.error.empty() && f1.changed && f1.validated,
         "pixel focus->eye (behind per-eye->pair) validates" + (f1.error.empty() ? "" : " (" + f1.error + ")"));
    // Refusals and no-ops: the stereo transform on a per-eye shader, the per-eye one on a stereo shader, a pixel shader
    // without SV_Position, a second rewrite.
    o = {};
    o.transform = dxil::Transform::kStereoToQuad;
    const dxil::Result wrong = dxil::rewrite(perEye.data(), perEye.size(), o);
    note(!wrong.error.empty() && wrong.container.empty(), "stereo->quad refuses a per-eye shader: " + wrong.error);
    o.transform = dxil::Transform::kPerEyeToPair;
    const dxil::Result wrong2 = dxil::rewrite(stereo.data(), stereo.size(), o);
    note(!wrong2.error.empty() && wrong2.container.empty(), "per-eye->pair refuses a stereo shader: " + wrong2.error);
    o.transform = dxil::Transform::kStereoToQuad;
    const dxil::Result twice = dxil::rewrite(q.container.data(), q.container.size(), o);
    note(!twice.error.empty(), "a second stereo->quad refuses: " + twice.error);
    if (!pixelNoPos.empty()) {
        o.transform = dxil::Transform::kPixelFocusToEye;
        const dxil::Result none = dxil::rewrite(pixelNoPos.data(), pixelNoPos.size(), o);
        note(none.error.empty() && !none.changed && none.container.size() == pixelNoPos.size(),
             "a pixel shader without SV_Position is left as it is: " + none.notes);
    }
    // The BYPASS hash: 16 bytes of 0x01 where the validator's hash was.
    o.transform = dxil::Transform::kStereoToQuad;
    o.hash = dxil::Hash::kBypass;
    const dxil::Result b = dxil::rewrite(stereo.data(), stereo.size(), o);
    bool ones = b.container.size() > 20;
    for (int i = 4; i < 20 && ones; ++i) ones = b.container[i] == 0x01;
    note(b.error.empty() && ones && b.validated, "stereo->quad with the BYPASS hash (validated too)");
}

// ---- on a device: pipelines made, one draw each, the pixels read back ----

constexpr int kView = 16, kViews = 4, kWidth = kView * kViews, kHeight = kView;

struct Remap {
    float scale, offset;
};
constexpr Remap kLeft{2.0f, 0.5f}, kRight{2.0f, 1.0f};

// The remap rows (dxil_rewrite.h) for eye viewport (ex, 0) and its focus viewport (fx, 0), all kView square.
void pixel_rows(float* rows, const Remap& r, float ex, float fx) {
    const float s = r.scale, o = r.offset, half = kView / 2.0f;
    rows[0] = fx + half * (o + 1 - s);
    rows[1] = half * (1 - o - s);
    rows[2] = ex;
    rows[3] = 0;
    rows[4] = 1.0f / s;
    rows[5] = 1.0f / s;
    rows[6] = rows[7] = 0;
}

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 fenceValue = 0;
    D3D_SHADER_MODEL shaderModel = D3D_SHADER_MODEL_5_1;
    bool viewportFromVs = false, bypass = false;

    bool make() {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        if (hardware)
            factory->EnumAdapters(0, &adapter);
        else
            factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
        if (!adapter || FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return false;
        D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
        for (; sm.HighestShaderModel >= D3D_SHADER_MODEL_6_0;
             sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(sm.HighestShaderModel - 1))
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) break;
        shaderModel = sm.HighestShaderModel;
        D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
        device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
        viewportFromVs = options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation;
        D3D12_FEATURE_DATA_BYTECODE_BYPASS_HASH_SUPPORTED bypassData{};
        bypass = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED, &bypassData,
                                                       sizeof(bypassData))) &&
                 bypassData.Supported;
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        return SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                   IID_PPV_ARGS(&list))) &&
               SUCCEEDED(list->Close()) &&
               SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    void run() {
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence.Get(), ++fenceValue);
        const HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fenceValue, done);
        WaitForSingleObject(done, INFINITE);
        CloseHandle(done);
    }
};

ComPtr<ID3D12RootSignature> make_root(ID3D12Device* device) {  // b0 space0 (the game's 4 floats), b0 space999 (ours)
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {dxil::kRemapRegister, dxil::kRemapSpace, dxil::kRemapRows * 4};
    D3D12_ROOT_SIGNATURE_DESC desc{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    if (SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    return root;
}

ComPtr<ID3D12PipelineState> make_pso(ID3D12Device* device, ID3D12RootSignature* root, const std::vector<uint8_t>& vs,
                                     const std::vector<uint8_t>& ps, HRESULT* hr = nullptr) {
    D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root;
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.InputLayout = {layout, 1};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT made = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (hr) *hr = made;
    return pso;
}

// Draws `instances` instances of the square (-0.5,-0.5)-(0,0) into a kWidth x kHeight float target with kViews viewports
// side by side (or `viewportX`), and reads the target back.
std::vector<float> draw(Gpu& g, ID3D12RootSignature* root, ID3D12PipelineState* pso, UINT instances,
                        const float* remapRows, const std::vector<float>& viewportX) {
    D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rt{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kWidth,
                           kHeight,
                           1,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    const float clear[4] = {-1, -1, -1, -1};
    D3D12_CLEAR_VALUE cv{DXGI_FORMAT_R32G32B32A32_FLOAT, {-1, -1, -1, -1}};
    ComPtr<ID3D12Resource> target, vb, readback;
    g.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rt, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                      IID_PPV_ARGS(&target));
    const float verts[8] = {-0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f, 0.0f, 0.0f};
    D3D12_RESOURCE_DESC buf{D3D12_RESOURCE_DIMENSION_BUFFER,
                            0,
                            sizeof(verts),
                            1,
                            1,
                            1,
                            DXGI_FORMAT_UNKNOWN,
                            {1, 0},
                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                            D3D12_RESOURCE_FLAG_NONE};
    g.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&vb));
    void* p = nullptr;
    vb->Map(0, nullptr, &p);
    std::memcpy(p, verts, sizeof(verts));
    vb->Unmap(0, nullptr);
    const UINT rowPitch = 1024;  // >= kWidth * 16, 256-aligned
    D3D12_RESOURCE_DESC rbd = buf;
    rbd.Width = rowPitch * kHeight;
    g.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&readback));
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    g.device->CreateRenderTargetView(target.Get(), nullptr, rtv);

    g.allocator->Reset();
    g.list->Reset(g.allocator.Get(), pso);
    g.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g.list->SetGraphicsRootSignature(root);
    const float shift[4] = {0, 0, 0, 0};
    g.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
    g.list->SetGraphicsRoot32BitConstants(1, dxil::kRemapRows * 4, remapRows, 0);
    D3D12_VIEWPORT vps[kViews];
    D3D12_RECT scissors[kViews];
    const UINT n = static_cast<UINT>(viewportX.size());
    for (UINT i = 0; i < n; ++i) {
        vps[i] = {viewportX[i], 0, kView, kView, 0, 1};
        scissors[i] = {static_cast<LONG>(viewportX[i]), 0, static_cast<LONG>(viewportX[i]) + kView, kView};
    }
    g.list->RSSetViewports(n, vps);
    g.list->RSSetScissorRects(n, scissors);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
    g.list->IASetVertexBuffers(0, 1, &vbv);
    g.list->DrawInstanced(4, instances, 0, 0);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kWidth, kHeight, 1, rowPitch};
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    g.run();
    std::vector<float> pixels(kWidth * kHeight * 4);
    readback->Map(0, nullptr, &p);
    for (int y = 0; y < kHeight; ++y)
        std::memcpy(&pixels[y * kWidth * 4], static_cast<uint8_t*>(p) + y * rowPitch, kWidth * 16);
    readback->Unmap(0, nullptr);
    return pixels;
}

// One expected copy of the square: the pixels [x0, x1) x [y0, y1) of the target, whose pixel shader sees
// (eyeOrigin + (pixel - focusOrigin) * inv) (for an eye view: its own pixel).
struct Copy {
    int x0, x1, y0, y1;
    float fx, fy, ex, ey, inv;
};

// The pixels against the copies: covered where a copy is (colour = its mapped coordinates), cleared elsewhere.
int count_wrong(const std::vector<float>& px, const std::vector<Copy>& copies, int x0, int x1) {
    int wrong = 0;
    for (int y = 0; y < kHeight; ++y)
        for (int x = x0; x < x1; ++x) {
            const float* c = &px[(y * kWidth + x) * 4];
            const Copy* in = nullptr;
            for (const Copy& k : copies)
                if (x >= k.x0 && x < k.x1 && y >= k.y0 && y < k.y1) in = &k;
            bool ok;
            if (in)
                ok = close_to(c[0], in->ex + (x + 0.5f - in->fx) * in->inv, 1e-3) &&
                     close_to(c[1], in->ey + (y + 0.5f - in->fy) * in->inv, 1e-3);
            else
                ok = c[0] == -1.0f && c[1] == -1.0f;
            wrong += ok ? 0 : 1;
        }
    return wrong;
}

struct GpuOutcome {
    bool ran = false, pso = false, sps = false, perEye = false, control = false;
};

GpuOutcome gpu_checks(Gpu& g, const wchar_t* sm) {
    GpuOutcome out;
    const std::wstring vsP = std::wstring(L"vs_") + sm, psP = std::wstring(L"ps_") + sm;
    const auto stereo = compile(kStereoVs, vsP.c_str(), true), perEye = compile(kPerEyeVs, vsP.c_str(), true),
               pixel = compile(kPixel, psP.c_str(), true);
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    const dxil::Result q = dxil::rewrite(stereo.data(), stereo.size(), o);
    o.transform = dxil::Transform::kPerEyeToPair;
    const dxil::Result p = dxil::rewrite(perEye.data(), perEye.size(), o);
    o.transform = dxil::Transform::kPixelFocusToEye;
    o.linkedVs = q.container.data();
    o.linkedVsSize = q.container.size();
    const dxil::Result fq = dxil::rewrite(pixel.data(), pixel.size(), o);
    o.linkedVs = p.container.data();
    o.linkedVsSize = p.container.size();
    o.firstFocusViewport = 1;
    const dxil::Result fp = dxil::rewrite(pixel.data(), pixel.size(), o);
    if (q.container.empty() || p.container.empty() || fq.container.empty() || fp.container.empty()) {
        check(false, "gpu: the rewritten shaders exist");
        return out;
    }
    out.ran = true;
    ComPtr<ID3D12RootSignature> root = make_root(g.device.Get());
    HRESULT h1 = E_FAIL, h2 = E_FAIL, h3 = E_FAIL;
    ComPtr<ID3D12PipelineState> original = make_pso(g.device.Get(), root.Get(), stereo, pixel, &h1);
    ComPtr<ID3D12PipelineState> quad = make_pso(g.device.Get(), root.Get(), q.container, fq.container, &h2);
    ComPtr<ID3D12PipelineState> pair = make_pso(g.device.Get(), root.Get(), p.container, fp.container, &h3);
    out.pso = original && quad && pair;
    char what[200];
    std::snprintf(what, sizeof(what),
                  "gpu sm %ls: pipelines made (original 0x%08lx, stereo->quad 0x%08lx, per-eye->pair 0x%08lx)", sm,
                  static_cast<unsigned long>(h1), static_cast<unsigned long>(h2), static_cast<unsigned long>(h3));
    check(out.pso, what);
    if (!out.pso) return out;

    float rows[dxil::kRemapRows * 4] = {kLeft.scale,  kLeft.scale,  kLeft.offset,  kLeft.offset,
                                        kRight.scale, kRight.scale, kRight.offset, kRight.offset};
    pixel_rows(rows + 8, kLeft, 0, 2 * kView);
    pixel_rows(rows + 16, kRight, kView, 3 * kView);
    const std::vector<float> four = {0, kView, 2 * kView, 3 * kView};
    // The eyes: the square at clip (-0.5..0, -0.5..0) = pixels 4..8 x 8..12 of each eye. The left focus (scale 2, offset
    // 0.5): clip -0.5..0.5 = pixels 4..12 both ways; the right (offset 1): clip 0..1 = pixels 8..16 x 0..8.
    const std::vector<Copy> quadCopies = {
        {4, 8, 8, 12, 0, 0, 0, 0, 1},
        {kView + 4, kView + 8, 8, 12, 0, 0, 0, 0, 1},
        {2 * kView + 4, 2 * kView + 12, 4, 12, rows[8], rows[9], rows[10], rows[11], 0.5f},
        {3 * kView + 8, 3 * kView + 16, 0, 8, rows[16], rows[17], rows[18], rows[19], 0.5f},
    };
    const auto quadPx = draw(g, root.Get(), quad.Get(), 4, rows, four);
    const int wrongQuad = count_wrong(quadPx, quadCopies, 0, kWidth);
    std::snprintf(what, sizeof(what),
                  "gpu sm %ls: stereo->quad draw of 4 instances: eyes as before, focus copies remapped and "
                  "mapped back (%d wrong pixels)",
                  sm, wrongQuad);
    out.sps = wrongQuad == 0;
    check(out.sps, what);

    // Per-eye: viewport 0 = the eye at x 0, viewport 1 = its focus view at x 2 * kView; rows 0, 2, 3 = the left eye's.
    float pairRows[dxil::kRemapRows * 4] = {kLeft.scale, kLeft.scale, kLeft.offset, kLeft.offset};
    pixel_rows(pairRows + 8, kLeft, 0, 2 * kView);
    const std::vector<Copy> pairCopies = {
        {4, 8, 8, 12, 0, 0, 0, 0, 1},
        {2 * kView + 4, 2 * kView + 12, 4, 12, pairRows[8], pairRows[9], pairRows[10], pairRows[11], 0.5f},
    };
    const auto pairPx = draw(g, root.Get(), pair.Get(), 2, pairRows, {0, 2 * kView});
    const int wrongPair = count_wrong(pairPx, pairCopies, 0, kWidth);
    std::snprintf(what, sizeof(what),
                  "gpu sm %ls: per-eye->pair draw of 2 instances: the eye as before, its focus copy (%d wrong pixels)",
                  sm, wrongPair);
    out.perEye = wrongPair == 0;
    check(out.perEye, what);

    // The control: the original stereo shader drawn with 4 instances puts no focus copies (instances 2 and 3 land in
    // the eyes again): the same check must fail.
    const auto ctrlPx = draw(g, root.Get(), original.Get(), 4, rows, four);
    const int wrongCtrl = count_wrong(ctrlPx, quadCopies, 0, kWidth);
    out.control = wrongCtrl > 0;
    std::snprintf(what, sizeof(what),
                  "gpu sm %ls: control, the original shader with 4 instances, fails the focus check (%d wrong pixels)",
                  sm, wrongCtrl);
    check(out.control, what);

    if (g.bypass) {
        o = {};
        o.transform = dxil::Transform::kStereoToQuad;
        o.hash = dxil::Hash::kBypass;
        const dxil::Result bq = dxil::rewrite(stereo.data(), stereo.size(), o);
        ComPtr<ID3D12PipelineState> bypassed = make_pso(g.device.Get(), root.Get(), bq.container, fq.container);
        check(bypassed != nullptr, "gpu: a pipeline from a BYPASS-hashed vertex shader is made (the runtime takes it)");
    } else {
        std::printf(
            "note this runtime doesn't report D3D12_FEATURE_BYTECODE_BYPASS_HASH_SUPPORTED: the BYPASS pipeline "
            "skipped\n");
    }
    return out;
}

// ---- the corpus: a game's shader containers ----

// A vertex shader's input layout from its disassembly (non-system inputs, 4 components of the element's type) and a
// root signature from its resources (one descriptor table per range), for a pipeline with that vertex shader alone.
struct VsBinding {
    std::vector<std::string> names;
    std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
    std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
    bool ok = true;
    std::string why;
};

std::vector<std::string> tuple_ops(const std::string& line) {
    std::vector<std::string> ops;
    const size_t a = line.find("!{");
    if (a == std::string::npos) return ops;
    std::string inner = line.substr(a + 2, line.rfind('}') - a - 2);
    int depth = 0;
    bool quoted = false;
    size_t from = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        const char c = inner[i];
        if (c == '"') quoted = !quoted;
        if (quoted) continue;
        if (c == '{' || c == '[' || c == '(' || c == '<')
            ++depth;
        else if (c == '}' || c == ']' || c == ')' || c == '>')
            --depth;
        else if (c == ',' && depth == 0) {
            ops.push_back(inner.substr(from, i - from));
            from = i + 1;
        }
    }
    ops.push_back(inner.substr(from));
    for (std::string& op : ops) {
        op.erase(0, op.find_first_not_of(' '));
        op.erase(op.find_last_not_of(' ') + 1);
    }
    return ops;
}

long long num(const std::string& op) {
    return std::strtoll(op.substr(op.find(' ') + 1).c_str(), nullptr, 10);
}
int ref(const std::string& op) {
    return op.size() > 1 && op[0] == '!' ? std::atoi(op.c_str() + 1) : -1;
}

VsBinding vs_binding(const std::string& ir) {
    VsBinding b;
    std::map<int, std::string> md;
    std::map<std::string, std::string> named;
    size_t from = 0;
    while (from < ir.size()) {
        size_t to = ir.find('\n', from);
        if (to == std::string::npos) to = ir.size();
        const std::string l = ir.substr(from, to - from);
        from = to + 1;
        if (l.size() < 2 || l[0] != '!') continue;
        if (std::isdigit(static_cast<unsigned char>(l[1])))
            md[std::atoi(l.c_str() + 1)] = l;
        else
            named[l.substr(1, l.find(' ') - 1)] = l;
    }
    const auto ep = tuple_ops(named["dx.entryPoints"]);
    const auto entry = ep.empty() ? std::vector<std::string>{} : tuple_ops(md[ref(ep[0])]);
    if (entry.size() != 5) {
        b.ok = false;
        b.why = "no entry";
        return b;
    }
    if (const int sig = ref(entry[2]); sig >= 0) {
        const auto sigs = tuple_ops(md[sig]);
        if (const int in = ref(sigs[0]); in >= 0) {
            for (const std::string& el : tuple_ops(md[in])) {
                const auto e = tuple_ops(md[ref(el)]);
                if (e.size() < 10 || num(e[3]) != 0)  // system values come from nowhere
                    continue;
                const auto indices = tuple_ops(md[ref(e[4])]);
                const int comp = static_cast<int>(num(e[2]));
                const DXGI_FORMAT f = comp == 9   ? DXGI_FORMAT_R32G32B32A32_FLOAT
                                      : comp == 5 ? DXGI_FORMAT_R32G32B32A32_UINT
                                      : comp == 4 ? DXGI_FORMAT_R32G32B32A32_SINT
                                      : comp == 8 ? DXGI_FORMAT_R16G16B16A16_FLOAT
                                                  : DXGI_FORMAT_UNKNOWN;
                if (f == DXGI_FORMAT_UNKNOWN) {
                    b.ok = false;
                    b.why = "an input of component type " + std::to_string(comp);
                    return b;
                }
                for (const std::string& index : indices) {
                    b.names.push_back(e[1].substr(2, e[1].size() - 3));
                    b.layout.push_back({nullptr, static_cast<UINT>(num(index)), f, 0, D3D12_APPEND_ALIGNED_ELEMENT,
                                        D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
                }
            }
        }
    }
    for (size_t i = 0; i < b.layout.size(); ++i) b.layout[i].SemanticName = b.names[i].c_str();
    if (const int res = ref(entry[3]); res >= 0) {
        const auto lists = tuple_ops(md[res]);
        const D3D12_DESCRIPTOR_RANGE_TYPE types[4] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                                                      D3D12_DESCRIPTOR_RANGE_TYPE_CBV,
                                                      D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER};
        for (size_t k = 0; k < lists.size() && k < 4; ++k) {
            if (ref(lists[k]) < 0) continue;
            for (const std::string& r : tuple_ops(md[ref(lists[k])])) {
                const auto t = tuple_ops(md[ref(r)]);
                if (t.size() < 6) continue;
                const long long size = num(t[5]);
                b.ranges.push_back({types[k], size < 0 ? UINT_MAX : static_cast<UINT>(size),
                                    static_cast<UINT>(num(t[4])), static_cast<UINT>(num(t[3])),
                                    D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0});
            }
        }
    }
    return b;
}

HRESULT vs_only_pso(ID3D12Device* device, const std::vector<uint8_t>& vs, std::string& why) {
    const VsBinding b = vs_binding(dxil::disassemble(vs.data(), vs.size()));
    if (!b.ok) {
        why = b.why;
        return E_INVALIDARG;
    }
    std::vector<D3D12_ROOT_PARAMETER1> params;
    for (const D3D12_DESCRIPTOR_RANGE1& r : b.ranges) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = {1, &r};
        params.push_back(p);
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{D3D_ROOT_SIGNATURE_VERSION_1_1};
    desc.Desc_1_1 = {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                     D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                         D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                         D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED};
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob, &error);
    if (FAILED(hr) || FAILED(hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                              IID_PPV_ARGS(&root)))) {
        why = "root signature";
        return hr;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root.Get();
    d.VS = {vs.data(), vs.size()};
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.InputLayout = {b.layout.data(), static_cast<UINT>(b.layout.size())};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    hr = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) why = "pipeline";
    return hr;
}

std::string first_line(const std::string& s) {
    std::string l = s.substr(0, s.find('\n'));
    return l.size() > 140 ? l.substr(0, 140) : l;
}

int corpus(const std::filesystem::path& folder, bool lowerValver, Gpu* g) {
    std::map<std::string, int> stages, refusals;
    int files = 0, roundTrip = 0, vsTried = 0, vsOk = 0, stereoVs = 0, psTried = 0, psOk = 0, psSame = 0, other = 0;
    int psoOriginal = 0, psoRewritten = 0, psoTried = 0;
    std::map<std::string, int> psoFailures;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        const std::string ext = entry.path().extension().string();
        if (ext != ".bin" && ext != ".dxil") continue;
        std::vector<uint8_t> bytes;
        if (FILE* f = nullptr; _wfopen_s(&f, entry.path().c_str(), L"rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            bytes.resize(static_cast<size_t>(std::ftell(f)));
            std::fseek(f, 0, SEEK_SET);
            bytes.resize(std::fread(bytes.data(), 1, bytes.size(), f));
            std::fclose(f);
        }
        if (!dxil::is_dxil_container(bytes.data(), bytes.size())) continue;
        ++files;
        dxil::Options o;
        o.lowerValidatorVersion = lowerValver;
        const dxil::Result rt = dxil::rewrite(bytes.data(), bytes.size(), o);
        ++stages[rt.stage.empty() ? "?" : rt.stage];
        if (rt.error.empty())
            ++roundTrip;
        else
            ++refusals["round trip: " + first_line(rt.error)];
        const std::string ir = dxil::disassemble(bytes.data(), bytes.size());
        if (rt.stage == "vs") {
            ++vsTried;
            const bool stereo =
                ir.find("SV_InstanceID") != std::string::npos && ir.find("SV_ViewportArrayIndex") != std::string::npos;
            stereoVs += stereo ? 1 : 0;
            o.transform = stereo ? dxil::Transform::kStereoToQuad : dxil::Transform::kPerEyeToPair;
            const dxil::Result r = dxil::rewrite(bytes.data(), bytes.size(), o);
            if (r.error.empty())
                ++vsOk;
            else
                ++refusals[std::string(stereo ? "stereo->quad: " : "per-eye->pair: ") + first_line(r.error)];
            if (g && r.error.empty()) {
                ++psoTried;
                std::string why;
                const HRESULT a = vs_only_pso(g->device.Get(), bytes, why);
                if (SUCCEEDED(a)) ++psoOriginal;
                const HRESULT b = vs_only_pso(g->device.Get(), r.container, why);
                if (SUCCEEDED(b))
                    ++psoRewritten;
                else {
                    char k[96];
                    std::snprintf(k, sizeof(k), "%s 0x%08lx (original %s)", why.c_str(), static_cast<unsigned long>(b),
                                  SUCCEEDED(a) ? "made" : "failed too");
                    ++psoFailures[k];
                }
            }
        } else if (rt.stage == "ps") {
            ++psTried;
            o.transform = dxil::Transform::kPixelFocusToEye;
            const dxil::Result r = dxil::rewrite(bytes.data(), bytes.size(), o);
            if (r.error.empty() && r.changed)
                ++psOk;
            else if (r.error.empty())
                ++psSame;
            else
                ++refusals["pixel focus->eye: " + first_line(r.error)];
        } else {
            ++other;
        }
    }
    std::printf("corpus %s: %d DXIL containers:", folder.string().c_str(), files);
    for (const auto& [s, n] : stages) std::printf(" %s=%d", s.c_str(), n);
    std::printf("\n");
    for (const auto& [why, n] : refusals) std::printf("  refused %3d: %s\n", n, why.c_str());
    for (const auto& [why, n] : psoFailures) std::printf("  pipeline failed %3d: %s\n", n, why.c_str());
    const bool pass = files > 0 && roundTrip == files && vsOk == vsTried && psOk + psSame == psTried &&
                      (!g || psoRewritten == psoOriginal);
    std::printf(
        "dxil gate F0 corpus: files=%d round_trip=%d/%d vs=%d/%d (stereo %d) ps=%d/%d (unchanged %d) other_stages=%d "
        "vs_pso_original=%d/%d vs_pso_rewritten=%d/%d -> %s\n",
        files, roundTrip, files, vsOk, vsTried, stereoVs, psOk + psSame, psTried, psSame, other, psoOriginal, psoTried,
        psoRewritten, psoTried, pass ? "PASS" : "CHECK (see the refusals above)");
    return pass ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    std::filesystem::path corpusFolder;
    bool lowerValver = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--hardware") == 0)
            hardware = true;
        else if (std::strcmp(argv[i], "--lower-valver") == 0)
            lowerValver = true;
        else if (std::strcmp(argv[i], "--corpus") == 0 && i + 1 < argc)
            corpusFolder = argv[++i];
        else if (std::strcmp(argv[i], "--ir") == 0 && i + 2 < argc) {
            std::vector<uint8_t> bytes;
            if (FILE* f = nullptr; fopen_s(&f, argv[i + 1], "rb") == 0 && f) {
                std::fseek(f, 0, SEEK_END);
                bytes.resize(static_cast<size_t>(std::ftell(f)));
                std::fseek(f, 0, SEEK_SET);
                bytes.resize(std::fread(bytes.data(), 1, bytes.size(), f));
                std::fclose(f);
            }
            dxil::Options o;
            const std::string kind = argv[i + 2];
            o.transform = kind == "stereo"   ? dxil::Transform::kStereoToQuad
                          : kind == "pereye" ? dxil::Transform::kPerEyeToPair
                                             : dxil::Transform::kPixelFocusToEye;
            const dxil::IrEdit e = dxil::transform_ir(dxil::disassemble(bytes.data(), bytes.size()), o);
            std::printf("%s\n%s\n", e.error.empty() ? e.notes.c_str() : ("refused: " + e.error).c_str(), e.ir.c_str());
            return e.error.empty() ? 0 : 1;
        }
    }
    const dxil::DxcStatus& dxc = dxil::dxc_load();
    std::printf("dxcompiler: %s, folder %ls, validator %s %u.%u\n", dxc.compiler ? "loaded" : dxc.error.c_str(),
                dxc.folder.c_str(), dxc.validator ? "dxil.dll" : "none", dxc.validatorMajor, dxc.validatorMinor);
    if (!dxc.compiler) {
        std::puts(
            "dxil gate F0: dxcompiler=missing -> CHECK (no DXC: set SIM_QVFR_DXC_DIR or install the Windows SDK)");
        return test_result();
    }
    Gpu gpu;
    const bool device = gpu.make();
    std::printf("device: %s, shader model 6.%d, viewport index from VS %s, bypass hash %s\n",
                device ? (hardware ? "hardware" : "WARP") : "none", static_cast<int>(gpu.shaderModel) & 0xf,
                gpu.viewportFromVs ? "yes" : "no", gpu.bypass ? "supported" : "not supported");
    if (!corpusFolder.empty()) return corpus(corpusFolder, lowerValver, device ? &gpu : nullptr);

    for (const Variant v : {Variant{L"6_0", false}, Variant{L"6_0", true}, Variant{L"6_5", false},
                            Variant{L"6_5", true}, Variant{L"6_6", false}, Variant{L"6_6", true}})
        offline_variant(v);

    {  // an entry point not called main (games compile with their own names, e.g. VS)
        std::string source = kStereoVs;
        source.replace(source.find("VOut main("), 10, "VOut VS(");
        const auto named = compile(source.c_str(), L"vs_6_5", true, L"VS");
        dxil::Options o;
        o.transform = dxil::Transform::kStereoToQuad;
        const dxil::Result r = dxil::rewrite(named.data(), named.size(), o);
        ++offline_total;
        offline_ok += r.error.empty() && r.validated ? 1 : 0;
        check(r.error.empty() && r.validated,
              ("stereo->quad of an entry point named VS validates" + (r.error.empty() ? "" : " (" + r.error + ")"))
                  .c_str());
    }

    GpuOutcome g60, g66;
    if (device && gpu.viewportFromVs) {
        g60 = gpu_checks(gpu, L"6_0");
        if (gpu.shaderModel >= D3D_SHADER_MODEL_6_6) g66 = gpu_checks(gpu, L"6_6");
    } else {
        std::puts("note no D3D12 device with the viewport index from the vertex shader: the draws skipped");
    }
    const bool drawOk = g60.ran && g60.pso && g60.sps && g60.perEye && (!g66.ran || (g66.pso && g66.sps && g66.perEye));
    std::printf("dxil gate F0: offline=%d/%d pso=%s draw_quad=%s draw_pair=%s sm66_draw=%s -> %s\n", offline_ok,
                offline_total, g60.pso ? "made" : "no", g60.sps ? "ok" : "no", g60.perEye ? "ok" : "no",
                g66.ran ? (g66.sps && g66.perEye ? "ok" : "no") : "skipped",
                offline_ok == offline_total && drawOk ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf("dxil gate F0 control: original stereo shader with 4 instances, focus copies wrong=%s -> %s\n",
                g60.control ? "yes" : "no",
                g60.control ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
    if (!g60.control) check(false, "the control fails");
    return test_result();
}
