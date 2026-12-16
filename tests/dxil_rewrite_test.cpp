// Offline check of the DXIL edits by semantics (engine/dxil_rewrite.h), gate F0 of the four-view stereo route.
// Synthetic shaders compiled here with dxcompiler (a stereo vertex shader: eye = SV_InstanceID & 1 written to
// SV_ViewportArrayIndex; a per-eye vertex shader; a pixel shader that reads SV_Position) at shader models 6.0, 6.5 and
// 6.6, with and without reflection: each round trip and each transform must validate (dxil.dll), the validator's hash must
// be the container checksum, and on WARP the pipelines are made and one draw puts the focus copies where the remap says,
// their pixel shader seeing its eye's pixel coordinates.
//
//   sim_qvfr_tests dxil_rewrite_test [--hardware] [--dump-twin] [--runtime <an Agility SDK's folder>]
//                                    [--corpus <folder of a game's .bin/.dxil containers> [--lower-valver]]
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

#include "engine/d3d12_multiview.h"
#include "engine/d3d12_multiview_logic.h"
#include "engine/dxbc_patch.h"
#include "engine/dxil_rewrite.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
namespace dxil = simqvfr::dxil;
namespace mv = simqvfr::mv12;

namespace {

bool hardware = false;
bool dumpTwin = false;    // --dump-twin: the view-instanced twin's shaders, disassembled
std::wstring runtimeDir;  // --runtime <folder>: an Agility SDK's D3D12Core.dll for the device (its debug layer too)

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
    // F1's view-instanced twin: SV_ViewID (shader model 6.1+) picks the focus views, the game's code untouched.
    o = {};
    o.transform = dxil::Transform::kStereoToQuadViewId;
    o.viewOutput = true;
    const dxil::Result vi = dxil::rewrite(stereo.data(), stereo.size(), o);
    if (std::wstring(v.sm) == L"6_0") {
        note(!vi.error.empty() && vi.container.empty(),
             "stereo->quad by view instancing refuses shader model 6.0: " + vi.error);
    } else {
        const std::string text =
            vi.container.empty() ? std::string() : dxil::disassemble(vi.container.data(), vi.container.size());
        const size_t dep = text.find("Outputs dependent on ViewId: {");
        const std::string deps = dep == std::string::npos ? std::string() : text.substr(dep, text.find('}', dep) - dep);
        const bool tables = deps.find_first_of("0123456789") != std::string::npos;
        note(vi.error.empty() && vi.changed && vi.validated && hash_is_checksum(vi.container) &&
                 text.find("UsesViewID: true") != std::string::npos && tables,
             "stereo->quad by view instancing validates, PSV0 says it uses SV_ViewID and which outputs depend on it" +
                 (vi.error.empty() ? " (" + vi.notes + ")" : " (" + vi.error + ")"));
        dxil::Options vo = o;
        vo.transform = dxil::Transform::kPixelFocusToEye;
        vo.linkedVs = vi.container.data();
        vo.linkedVsSize = vi.container.size();
        const dxil::Result vf = dxil::rewrite(pixel.data(), pixel.size(), vo);
        note(vf.error.empty() && vf.changed && vf.validated,
             "pixel focus->eye behind the view-instanced twin validates" +
                 (vf.error.empty() ? " (" + vf.notes + ")" : " (" + vf.error + ")"));
        dxil::Options bad = o;
        bad.arrayIndex = true;
        const dxil::Result refused = dxil::rewrite(stereo.data(), stereo.size(), bad);
        note(!refused.error.empty(), "view instancing with arrayIndex refuses: " + refused.error);
        const dxil::Result twiceVi = dxil::rewrite(vi.container.data(), vi.container.size(), o);
        note(!twiceVi.error.empty(), "a second view-instanced rewrite refuses: " + twiceVi.error);
        const dxil::Result wrongVs = dxil::rewrite(perEye.data(), perEye.size(), o);
        note(!wrongVs.error.empty(), "view instancing refuses a per-eye shader: " + wrongVs.error);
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
        if (!adapter) return false;
        if (!runtimeDir.empty()) {  // another D3D12 runtime, through a device factory
            // Its D3D12SDKVersion export, read from the image mapped as a resource (not run).
            const HMODULE core =
                LoadLibraryExW((runtimeDir + L"\\D3D12Core.dll").c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
            const UINT* version = nullptr;
            if (core) {
                const auto* base = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(core) & ~uintptr_t{3});
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
                const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
                const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
                const auto* names = reinterpret_cast<const DWORD*>(base + ex->AddressOfNames);
                const auto* ords = reinterpret_cast<const WORD*>(base + ex->AddressOfNameOrdinals);
                const auto* funcs = reinterpret_cast<const DWORD*>(base + ex->AddressOfFunctions);
                for (DWORD n = 0; n < ex->NumberOfNames && !version; ++n)
                    if (std::strcmp(reinterpret_cast<const char*>(base + names[n]), "D3D12SDKVersion") == 0)
                        version = reinterpret_cast<const UINT*>(base + funcs[ords[n]]);
            }
            ComPtr<ID3D12SDKConfiguration1> config;
            ComPtr<ID3D12DeviceFactory> devices;
            std::string path;
            for (const wchar_t c : runtimeDir) path += static_cast<char>(c);
            path += "\\";
            if (!version || FAILED(D3D12GetInterface(CLSID_D3D12SDKConfiguration, IID_PPV_ARGS(&config))) ||
                FAILED(config->CreateDeviceFactory(*version, path.c_str(), IID_PPV_ARGS(&devices)))) {
                std::printf("note the runtime in %ls didn't load (SDK version %u)\n", runtimeDir.c_str(),
                            version ? *version : 0);
                return false;
            }
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(devices->GetConfigurationInterface(CLSID_D3D12Debug, IID_PPV_ARGS(&debug))))
                debug->EnableDebugLayer();
            std::printf("runtime: D3D12Core.dll SDK version %u from %ls\n", *version, runtimeDir.c_str());
            if (FAILED(devices->CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
                return false;
        } else if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
            return false;
        }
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

// ---- F1: one draw, four views by D3D12 view instancing (WARP, the debug layer on) ----

constexpr int kAtlasW = 2 * kView;  // the eye atlas: both eyes side by side; slice 0 the eyes, slice 1 the focus views

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE T, typename V>
struct alignas(void*) Sub {  // one pipeline stream subobject, laid out as d3dx12's
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = T;
    V value{};
};

struct ViStream {
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC> layout;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depthFormat;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    Sub<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
};

// A pipeline with `viewCount` view instances (0: none) at mv12::kViewLocations; `targets` 0: no targets (a vertex
// shader alone), else that many colour targets R32G32B32A32_FLOAT + depth D32_FLOAT.
ComPtr<ID3D12PipelineState> make_vi_pso(ID3D12Device* device, ID3D12RootSignature* root, const std::vector<uint8_t>& vs,
                                        const std::vector<uint8_t>* ps, const D3D12_INPUT_LAYOUT_DESC& layout,
                                        UINT viewCount, D3D12_VIEW_INSTANCING_FLAGS flags, UINT targets,
                                        HRESULT* hr = nullptr) {
    ComPtr<ID3D12Device2> d2;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d2)))) {
        if (hr) *hr = E_NOINTERFACE;
        return pso;
    }
    ViStream s;
    s.root.value = root;
    s.vs.value = {vs.data(), vs.size()};
    if (ps) s.ps.value = {ps->data(), ps->size()};
    s.layout.value = layout;
    s.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    s.raster.value.FillMode = D3D12_FILL_MODE_SOLID;
    s.raster.value.CullMode = D3D12_CULL_MODE_NONE;
    s.raster.value.DepthClipEnable = TRUE;
    s.depth.value.DepthEnable = targets > 0;
    s.depth.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    s.depth.value.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    s.depthFormat.value = targets ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_UNKNOWN;
    s.targets.value.NumRenderTargets = std::min<UINT>(targets, 8);
    for (UINT i = 0; i < s.targets.value.NumRenderTargets; ++i)
        s.targets.value.RTFormats[i] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    s.views.value = {viewCount, viewCount ? mv::kViewLocations : nullptr, flags};
    if (!viewCount) {  // no view instancing: the classic desc (as a game's own pipeline is made)
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root;
        d.VS = s.vs.value;
        d.PS = s.ps.value;
        for (D3D12_RENDER_TARGET_BLEND_DESC& b : d.BlendState.RenderTarget)
            b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState = s.raster.value;
        d.DepthStencilState = s.depth.value;
        d.InputLayout = layout;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = s.targets.value.NumRenderTargets;
        std::memcpy(d.RTVFormats, s.targets.value.RTFormats, sizeof(d.RTVFormats));
        d.DSVFormat = s.depthFormat.value;
        d.SampleDesc.Count = 1;
        const HRESULT made = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        if (hr) *hr = made;
        return pso;
    }
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(s), &s};
    const HRESULT made = d2->CreatePipelineState(&desc, IID_PPV_ARGS(&pso));
    if (hr) *hr = made;
    return pso;
}

int debug_errors(ID3D12Device* device, const char* when) {  // the debug layer's errors since the last call, printed
    ComPtr<ID3D12InfoQueue> iq;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&iq)))) return 0;
    int n = 0;
    for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
        SIZE_T len = 0;
        iq->GetMessage(i, nullptr, &len);
        std::vector<char> buf(len);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        iq->GetMessage(i, m, &len);
        if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
            std::printf("     debug layer (%s): %s\n", when, m->pDescription);
            ++n;
        }
    }
    iq->ClearStoredMessages();
    return n;
}

enum class Submit { kDirect, kIndirect };

struct Atlas {
    std::vector<float> colour[2], depth[2];  // per slice
};

// One stereo draw (2 instances of the square: eye = instance & 1) into a 2-slice colour + depth atlas with 4 viewports
// (0, 1 the eyes; 2, 3 the focus views, each at its eye's place in slice 1): directly, or by ExecuteIndirect whose
// arguments a compute shader writes on the GPU first. `mask` >= 0: SetViewInstanceMask(mask). `slices` 1: the targets'
// views see slice 0 only (a target without a room). A direct draw: `instances` from StartInstanceLocation `start`,
// `perInstance` (8 float2s) in slot 1.
Atlas draw_atlas(Gpu& g, ID3D12RootSignature* root, ID3D12PipelineState* pso, Submit submit, int mask,
                 const float* remapRows, UINT slices = 2, bool freshList = false, UINT instances = 2, UINT start = 0,
                 ID3D12Resource* perInstance = nullptr) {
    Atlas out;
    ID3D12Device* dev = g.device.Get();
    D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC cd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kView,
                           2,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_RESOURCE_DESC dd = cd;
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cc{DXGI_FORMAT_R32G32B32A32_FLOAT, {-1, -1, -1, -1}}, dc{DXGI_FORMAT_D32_FLOAT};
    dc.DepthStencil = {1.0f, 0};
    ComPtr<ID3D12Resource> colour, depth, vb, args, readback;
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cc,
                                 IID_PPV_ARGS(&colour));
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                 IID_PPV_ARGS(&depth));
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
    dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                 IID_PPV_ARGS(&vb));
    void* p = nullptr;
    vb->Map(0, nullptr, &p);
    std::memcpy(p, verts, sizeof(verts));
    vb->Unmap(0, nullptr);
    D3D12_RESOURCE_DESC ad = buf;
    ad.Width = 256;
    ad.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ad, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                 IID_PPV_ARGS(&args));
    // The readback: colour slices 0, 1 then depth slices 0, 1.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fc[2], fd[2];
    UINT64 total = 0, cTotal = 0;
    dev->GetCopyableFootprints(&cd, 0, 2, 0, fc, nullptr, nullptr, &cTotal);
    dev->GetCopyableFootprints(&dd, 0, 2, 0, fd, nullptr, nullptr, &total);
    total += (cTotal + 511) & ~511ull;
    for (D3D12_PLACED_SUBRESOURCE_FOOTPRINT& f : fd) f.Offset += (cTotal + 511) & ~511ull;
    D3D12_RESOURCE_DESC rd = buf;
    rd.Width = total;
    dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&readback));
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart(),
                                      dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rv{DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
    rv.Texture2DArray = {0, 0, slices, 0};
    dev->CreateRenderTargetView(colour.Get(), &rv, rtv);
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
    dv.Texture2DArray = {0, 0, slices};
    dev->CreateDepthStencilView(depth.Get(), &dv, dsv);

    // The arguments, written on the GPU: DrawInstanced(4 vertices, 2 instances), count 1 (as a game's culling writes).
    static const std::vector<uint8_t> cs = compile(
        "RWByteAddressBuffer a : register(u0);\n[numthreads(1, 1, 1)] void main() { a.Store4(0, uint4(4, 2, 0, 0)); "
        "a.Store(16, 1); }\n",
        L"cs_6_0", true);
    ComPtr<ID3D12RootSignature> csRoot;
    ComPtr<ID3D12PipelineState> csPso;
    ComPtr<ID3D12CommandSignature> signature;
    if (submit == Submit::kIndirect) {
        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor = {0, 0};
        D3D12_ROOT_SIGNATURE_DESC rsd{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, err;
        D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
        dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&csRoot));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = csRoot.Get();
        cpd.CS = {cs.data(), cs.size()};
        dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso));
        D3D12_INDIRECT_ARGUMENT_DESC arg{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
        D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DRAW_ARGUMENTS), 1, &arg, 0};
        dev->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&signature));
    }

    if (freshList) {  // a new command list: no state of an earlier draw's list carried over
        g.list.Reset();
        g.allocator.Reset();
        dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.allocator));
        dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocator.Get(), nullptr, IID_PPV_ARGS(&g.list));
    } else {
        g.allocator->Reset();
        g.list->Reset(g.allocator.Get(), nullptr);
    }
    ComPtr<ID3D12GraphicsCommandList1> list1;
    g.list.As(&list1);
    if (submit == Submit::kIndirect) {
        g.list->SetComputeRootSignature(csRoot.Get());
        g.list->SetPipelineState(csPso.Get());
        g.list->SetComputeRootUnorderedAccessView(0, args->GetGPUVirtualAddress());
        g.list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {args.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
        g.list->ResourceBarrier(1, &b);
    }
    const float clear[4] = {-1, -1, -1, -1};
    g.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    g.list->SetPipelineState(pso);
    if (mask >= 0 && list1) list1->SetViewInstanceMask(static_cast<UINT>(mask));
    g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    g.list->SetGraphicsRootSignature(root);
    const float shift[4] = {0, 0, 0, 0};
    g.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
    g.list->SetGraphicsRoot32BitConstants(1, dxil::kRemapRows * 4, remapRows, 0);
    const float x[4] = {0, kView, 0, kView};  // the eyes, then each eye's focus view at its eye's place (slice 1)
    D3D12_VIEWPORT vps[4];
    D3D12_RECT scissors[4];
    for (int i = 0; i < 4; ++i) {
        vps[i] = {x[i], 0, kView, kView, 0, 1};
        scissors[i] = {static_cast<LONG>(x[i]), 0, static_cast<LONG>(x[i]) + kView, kView};
    }
    g.list->RSSetViewports(4, vps);
    g.list->RSSetScissorRects(4, scissors);
    g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
    g.list->IASetVertexBuffers(0, 1, &vbv);
    if (perInstance) {
        const D3D12_VERTEX_BUFFER_VIEW ivb{perInstance->GetGPUVirtualAddress(), 64, 8};
        g.list->IASetVertexBuffers(1, 1, &ivb);
    }
    if (submit == Submit::kDirect)
        g.list->DrawInstanced(4, instances, 0, start);
    else
        g.list->ExecuteIndirect(signature.Get(), 4, args.Get(), 0, args.Get(), 16);
    D3D12_RESOURCE_BARRIER barriers[2] = {};
    barriers[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
    barriers[1].Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                              D3D12_RESOURCE_STATE_COPY_SOURCE};
    g.list->ResourceBarrier(2, barriers);
    for (UINT s = 0; s < 2; ++s) {
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
            src{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.PlacedFootprint = fc[s];
        src.SubresourceIndex = s;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        dst.PlacedFootprint = fd[s];
        src.pResource = depth.Get();
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    g.run();
    readback->Map(0, nullptr, &p);
    for (UINT s = 0; s < 2; ++s) {
        out.colour[s].resize(kAtlasW * kView * 4);
        out.depth[s].resize(kAtlasW * kView);
        for (int y = 0; y < kView; ++y) {
            std::memcpy(&out.colour[s][y * kAtlasW * 4],
                        static_cast<uint8_t*>(p) + fc[s].Offset + y * fc[s].Footprint.RowPitch, kAtlasW * 16);
            std::memcpy(&out.depth[s][y * kAtlasW],
                        static_cast<uint8_t*>(p) + fd[s].Offset + y * fd[s].Footprint.RowPitch, kAtlasW * 4);
        }
    }
    readback->Unmap(0, nullptr);
    return out;
}

// A slice against its copies: colour = each copy's mapped coordinates and depth 0.5 inside, cleared (-1, depth 1)
// elsewhere. Wrong pixels counted (colour or depth).
// `excuse`: pixels that are exactly one of these copies (with depth 0.5) aren't counted, but in `excused`.
int count_wrong_slice(const std::vector<float>& c, const std::vector<float>& d, const std::vector<Copy>& copies,
                      const std::vector<Copy>* excuse = nullptr, int* excused = nullptr) {
    int wrong = 0;
    auto exact = [&](const Copy& k, const float* px, int x, int y, float z) {
        return close_to(px[0], k.ex + (x + 0.5f - k.fx) * k.inv, 1e-3) &&
               close_to(px[1], k.ey + (y + 0.5f - k.fy) * k.inv, 1e-3) && z == 0.5f;
    };
    for (int y = 0; y < kView; ++y)
        for (int x = 0; x < kAtlasW; ++x) {
            const float* px = &c[(y * kAtlasW + x) * 4];
            const float z = d[y * kAtlasW + x];
            const Copy* in = nullptr;
            for (const Copy& k : copies)
                if (x >= k.x0 && x < k.x1 && y >= k.y0 && y < k.y1) in = &k;
            const bool ok = in ? exact(*in, px, x, y, z) : px[0] == -1.0f && px[1] == -1.0f && z == 1.0f;
            bool spared = false;
            if (!ok && !in && excuse)
                for (const Copy& k : *excuse)
                    spared = spared || (x >= k.x0 && x < k.x1 && y >= k.y0 && y < k.y1 && exact(k, px, x, y, z));
            wrong += ok || spared ? 0 : 1;
            if (spared && excused) ++*excused;
        }
    return wrong;
}

struct ViOutcome {
    bool ran = false, pso = false, direct = false, indirect = false, mask = false, control = false, noVi = false,
         noSlice = false, faceTwinMade = false;
    int debugErrors = 0, rasterInputsRefused = 0;
    std::string rasterInputs;  // made/REFUSED per VS x PS kind; (!) where the pair fails without view instancing too
    D3D12_VIEW_INSTANCING_TIER tier = D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED;
};

// `first`: the device's first view-instanced pipelines (WARP then reuses a shader's compiled program, view instancing
// included, for a later pipeline of the same kind made without it: the no-view-instancing control runs first only).
ViOutcome vi_checks(Gpu& g, const wchar_t* sm, bool first) {
    ViOutcome out;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3{};
    g.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3));
    out.tier = o3.ViewInstancingTier;
    const std::wstring vsP = std::wstring(L"vs_") + sm, psP = std::wstring(L"ps_") + sm;
    const auto stereo = compile(kStereoVs, vsP.c_str(), true), pixel = compile(kPixel, psP.c_str(), true);
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuadViewId;
    o.viewOutput = true;
    const dxil::Result vs = dxil::rewrite(stereo.data(), stereo.size(), o);
    o.transform = dxil::Transform::kPixelFocusToEye;
    o.linkedVs = vs.container.data();
    o.linkedVsSize = vs.container.size();
    const dxil::Result ps = dxil::rewrite(pixel.data(), pixel.size(), o);
    if (vs.container.empty() || ps.container.empty()) {
        check(false, ("view instancing: the twin's shaders exist (" + vs.error + ps.error + ")").c_str());
        return out;
    }
    if (dumpTwin)
        std::printf("---- twin VS ----\n%s\n---- twin PS ----\n%s\n",
                    dxil::disassemble(vs.container.data(), vs.container.size()).c_str(),
                    dxil::disassemble(ps.container.data(), ps.container.size()).c_str());
    const char* why = nullptr;
    debug_errors(g.device.Get(), "before");
    ComPtr<ID3D12RootSignature> root = make_root(g.device.Get());
    D3D12_INPUT_ELEMENT_DESC el[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    const D3D12_INPUT_LAYOUT_DESC layout{el, 1};
    HRESULT h1 = E_FAIL, h2 = E_FAIL, h3 = E_FAIL, h4 = E_FAIL;
    // (the twin's shaders without view instancing made and drawn first: WARP keeps a shader's compiled program, view
    // instancing included, for a later pipeline of the same shaders)
    ComPtr<ID3D12PipelineState> twinNoVi = make_vi_pso(g.device.Get(), root.Get(), vs.container, &ps.container, layout,
                                                       0, D3D12_VIEW_INSTANCING_FLAG_NONE, true, &h4);
    float rows[dxil::kRemapRows * 4] = {kLeft.scale,  kLeft.scale,  kLeft.offset,  kLeft.offset,
                                        kRight.scale, kRight.scale, kRight.offset, kRight.offset};
    pixel_rows(rows + 8, kLeft, 0, 0);            // the left focus view at the left eye's place in slice 1
    pixel_rows(rows + 16, kRight, kView, kView);  // the right one at the right eye's
    rows[14] = kView;                             // row 3.z: where the right focus view starts in slice 1
    const std::vector<Copy> eyes = {{4, 8, 8, 12, 0, 0, 0, 0, 1}, {kView + 4, kView + 8, 8, 12, 0, 0, 0, 0, 1}};
    const std::vector<Copy> focus = {
        {4, 12, 4, 12, rows[8], rows[9], rows[10], rows[11], 0.5f},
        {kView + 8, kView + 16, 0, 8, rows[16], rows[17], rows[18], rows[19], 0.5f},
    };
    int nvA = -1, nvB = -1;
    if (twinNoVi && first) {
        const Atlas a = draw_atlas(g, root.Get(), twinNoVi.Get(), Submit::kDirect, -1, rows, 2, true);
        nvA = count_wrong_slice(a.colour[0], a.depth[0], eyes);
        nvB = count_wrong_slice(a.colour[1], a.depth[1], focus);
    }
    ComPtr<ID3D12PipelineState> twin = make_vi_pso(g.device.Get(), root.Get(), vs.container, &ps.container, layout,
                                                   mv::kViewInstances, D3D12_VIEW_INSTANCING_FLAG_NONE, true, &h1);
    ComPtr<ID3D12PipelineState> masked =
        make_vi_pso(g.device.Get(), root.Get(), vs.container, &ps.container, layout, mv::kViewInstances,
                    D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING, true, &h2);
    ComPtr<ID3D12PipelineState> original =
        make_vi_pso(g.device.Get(), root.Get(), stereo, &pixel, layout, 0, D3D12_VIEW_INSTANCING_FLAG_NONE, true, &h3);
    const mv::FourViews route = mv::four_views_route(out.tier, twin != nullptr, why);
    std::printf(
        "view instancing: tier %d, twin 0x%08lx, masked twin 0x%08lx, original 0x%08lx, twin without view "
        "instancing 0x%08lx: route %s (%s)\n",
        static_cast<int>(out.tier), static_cast<unsigned long>(h1), static_cast<unsigned long>(h2),
        static_cast<unsigned long>(h3), static_cast<unsigned long>(h4),
        route == mv::FourViews::kViewInstancing ? "view instancing" : "instance doubling", why);
    out.ran = true;
    out.pso = twin && masked && original && twinNoVi;
    check(out.pso, "view instancing: the pipelines are made");
    if (!out.pso) {
        std::printf("dxil gate F1 fallback: tier=%d -> needs %s\n", static_cast<int>(out.tier),
                    mv::instance_doubling_needs());
        out.debugErrors = debug_errors(g.device.Get(), "pipelines");
        return out;
    }
    auto wrong = [&](const Atlas& a, const std::vector<Copy>& s0, const std::vector<Copy>& s1, int& w0, int& w1) {
        w0 = count_wrong_slice(a.colour[0], a.depth[0], s0);
        w1 = count_wrong_slice(a.colour[1], a.depth[1], s1);
        return w0 + w1;
    };
    char what[240];
    int w0 = 0, w1 = 0;
    // One DrawInstanced(4, 2): the eyes in slice 0 and both focus views in slice 1.
    const int direct = wrong(draw_atlas(g, root.Get(), twin.Get(), Submit::kDirect, -1, rows), eyes, focus, w0, w1);
    int errs = debug_errors(g.device.Get(), "direct draw");
    out.debugErrors += errs;
    std::snprintf(what, sizeof(what),
                  "view instancing: one DrawInstanced (2 instances): eyes in slice 0 (%d wrong), both focus views in "
                  "slice 1 (%d wrong), colour and depth; debug layer errors %d",
                  w0, w1, errs);
    out.direct = direct == 0 && errs == 0;
    check(out.direct, what);
    // One ExecuteIndirect whose arguments (2 instances, count 1) a compute shader wrote: untouched, the same image.
    const int indirect = wrong(draw_atlas(g, root.Get(), twin.Get(), Submit::kIndirect, -1, rows), eyes, focus, w0, w1);
    errs = debug_errors(g.device.Get(), "ExecuteIndirect");
    out.debugErrors += errs;
    std::snprintf(what, sizeof(what),
                  "view instancing: one ExecuteIndirect (GPU-written arguments, untouched): eyes %d wrong, focus "
                  "views %d wrong; debug layer errors %d",
                  w0, w1, errs);
    out.indirect = indirect == 0 && errs == 0;
    check(out.indirect, what);
    // SetViewInstanceMask (a pipeline with masking on): 1 = the eyes only, 3 = all four views.
    int m1a = 0, m1b = 0, m3a = 0, m3b = 0, m0a = 0, m0b = 0;
    const int m1 = wrong(draw_atlas(g, root.Get(), masked.Get(), Submit::kDirect, 1, rows), eyes, {}, m1a, m1b);
    const int m3 = wrong(draw_atlas(g, root.Get(), masked.Get(), Submit::kIndirect, 3, rows), eyes, focus, m3a, m3b);
    // Never set (the spec: "defaults to 0 (all views disabled)"): what this device does, reported, not gated; the
    // service sets the mask with every masking pipeline it binds.
    const int m0 = wrong(draw_atlas(g, root.Get(), masked.Get(), Submit::kDirect, -1, rows, 2, true), {}, {}, m0a, m0b);
    int r0a = 0, r0b = 0;
    const int m0all =
        wrong(draw_atlas(g, root.Get(), masked.Get(), Submit::kDirect, -1, rows, 2, true), eyes, focus, r0a, r0b);
    std::printf(
        "note view instancing: mask never set on a new list: %s (%d pixels off nothing drawn, %d off all four "
        "views)\n",
        m0 == 0      ? "nothing drawn (the spec's default 0)"
        : m0all == 0 ? "all four views drawn"
                     : "?",
        m0, m0all);
    errs = debug_errors(g.device.Get(), "masks");
    out.debugErrors += errs;
    std::snprintf(what, sizeof(what),
                  "view instancing: SetViewInstanceMask 1 = eyes only (%d wrong), 3 = all four views (%d wrong); debug "
                  "layer errors %d",
                  m1, m3, errs);
    out.mask = m1 == 0 && m3 == 0 && errs == 0;
    check(out.mask, what);
    // The twin's shaders in a pipeline without view instancing: SV_ViewID is 0, only the eyes (the same check fails).
    if (first) {
        out.noVi = nvA == 0 && nvB > 0;
        std::snprintf(what, sizeof(what),
                      "view instancing: the twin's shaders without view instancing draw the eyes only (eyes %d wrong, "
                      "focus views %d wrong)",
                      nvA, nvB);
        check(out.noVi, what);
    }
    // A target without slice 1 (a one-slice view): view 1's slice 1 is out of range and goes to slice 0 (the spec), so
    // the focus views land over the eyes: the twin must be bound only where every target has its slice 1.
    int nsA = 0, nsB = 0;
    wrong(draw_atlas(g, root.Get(), twin.Get(), Submit::kDirect, -1, rows, 1), eyes, {}, nsA, nsB);
    out.noSlice = nsA > 0;
    std::snprintf(what, sizeof(what),
                  "view instancing: a target view without slice 1 gets the focus views in slice 0 (%d pixels off the "
                  "eyes-only image)",
                  nsA);
    check(out.noSlice, what);
    // D3D12's rule on a pixel shader's rasterizer inputs in a view-instanced pipeline, on DXC's own shaders: refused
    // ("Internal runtime error validating PS stage") when the PS reads SV_IsFrontFace or SV_PrimitiveID and the VS writes
    // anything besides SV_Position, as ACE's stereo pairs do. Reported, not gated here (the corpus counts ACE's pairs).
    if (first) {
        static const char kIdVs[] = R"(
float4 main(float2 p : POSITION, uint vid : SV_ViewID) : SV_Position { return float4(p * (vid + 1), 0.5, 1.0); }
)";
        static const char kVpVs[] = R"(
struct VOut { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) { VOut o; o.pos = float4(p, 0.5, 1.0); o.vp = id & 1; return o; }
)";
        static const char kRtVs[] = R"(
struct VOut { float4 pos : SV_Position; uint rt : SV_RenderTargetArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) { VOut o; o.pos = float4(p, 0.5, 1.0); o.rt = 0; return o; }
)";
        static const char kUvVs[] = R"(
struct VOut { float4 pos : SV_Position; nointerpolation uint u : TEXCOORD0; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) { VOut o; o.pos = float4(p, 0.5, 1.0); o.u = id; return o; }
)";
        static const char kFace[] = R"(
float4 main(float4 pos : SV_Position, bool f : SV_IsFrontFace) : SV_Target { return float4(pos.xy, f, 1); }
)";
        static const char kPrim[] = R"(
float4 main(float4 pos : SV_Position, uint p : SV_PrimitiveID) : SV_Target { return float4(pos.xy, p, 1); }
)";
        static const char kSample[] = R"(
float4 main(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target { return float4(pos.xy, s, 1); }
)";
        const char* vss[4] = {kIdVs, kVpVs, kRtVs, kUvVs};
        const char* pss[3] = {kFace, kPrim, kSample};
        int refused = 0;
        for (int v = 0; v < 4; ++v) {
            const auto vsx = compile(vss[v], vsP.c_str(), true);
            for (int q = 0; q < 3; ++q) {
                const auto px = compile(pss[q], psP.c_str(), true);
                HRESULT h = E_FAIL, plain = E_FAIL;
                make_vi_pso(g.device.Get(), root.Get(), vsx, &px, layout, mv::kViewInstances,
                            D3D12_VIEW_INSTANCING_FLAG_NONE, 1, &h);
                make_vi_pso(g.device.Get(), root.Get(), vsx, &px, layout, 0, D3D12_VIEW_INSTANCING_FLAG_NONE, 1,
                            &plain);
                out.rasterInputs += std::string(SUCCEEDED(h) ? " made" : " REFUSED") + (SUCCEEDED(plain) ? "" : "(!)");
                refused += FAILED(h) ? 1 : 0;
            }
            out.rasterInputs += v < 3 ? " |" : "";
        }
        // Our pixel twin of such a shader, behind the twin VS: refused the same (moving SV_IsFrontFace to another
        // register, past the VS's or in a free component of its rows, was tried: refused too).
        const auto facePs = compile(kFace, psP.c_str(), true);
        dxil::Options fo;
        fo.transform = dxil::Transform::kPixelFocusToEye;
        fo.linkedVs = vs.container.data();
        fo.linkedVsSize = vs.container.size();
        const dxil::Result faceTwin = dxil::rewrite(facePs.data(), facePs.size(), fo);
        HRESULT faceHr = E_FAIL;
        make_vi_pso(g.device.Get(), root.Get(), vs.container, &faceTwin.container, layout, mv::kViewInstances,
                    D3D12_VIEW_INSTANCING_FLAG_NONE, 1, &faceHr);
        debug_errors(g.device.Get(), "rasterizer inputs (refusals expected)");
        out.rasterInputsRefused = refused;
        out.faceTwinMade = SUCCEEDED(faceHr);
    }
    // The control: the game's own pipeline (no view instancing), the same draw: slice 1 stays clear.
    int cA = 0, cB = 0;
    const int ctrl = wrong(draw_atlas(g, root.Get(), original.Get(), Submit::kDirect, -1, rows), eyes, focus, cA, cB);
    out.control = cA == 0 && ctrl > 0;
    std::snprintf(what, sizeof(what),
                  "view instancing control: the game's pipeline fails the four-view check (eyes %d wrong, focus views "
                  "%d wrong)",
                  cA, cB);
    check(out.control, what);
    out.debugErrors += debug_errors(g.device.Get(), "controls");
    return out;
}

// ---- F1 stage 2: one draw, four views by instance doubling (WARP, the debug layer on) ----

// A stereo vertex shader with a per-instance element (OFFSET, slot 1), as ACE's instanced stereo draws have.
constexpr char kStereoInstVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut {
    float4 pos : SV_Position;
    nointerpolation uint inst : INSTANCE_INDEX;
    uint vp : SV_ViewportArrayIndex;
};
VOut main(float2 p : POSITION, float2 off : OFFSET, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + off + shift.xy, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
}
)";

struct DoublingOutcome {
    bool ran = false, pso = false, direct = false, noDoubling = false, oneSlice = false, startDoubled = false,
         stepKept = false, leak = false;
    int debugErrors = 0, excused = 0;
};

// The doubled twin (kStereoToQuad with arrayIndex and the view output, as the service makes it; its input layout's step
// rate doubled) drawn with InstanceCount x2 from the game's StartInstanceLocation 1. Per-instance data 1 and 2 hold the
// eyes' offset 0; every other element moves the square, so a fetch of the wrong element shows.
DoublingOutcome doubling_checks(Gpu& g, const wchar_t* sm) {
    DoublingOutcome out;
    const std::wstring vsP = std::wstring(L"vs_") + sm, psP = std::wstring(L"ps_") + sm;
    const auto stereo = compile(kStereoInstVs, vsP.c_str(), true), pixel = compile(kPixel, psP.c_str(), true);
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    o.arrayIndex = true;
    o.viewOutput = true;
    int vsIn = 0, vsOut = 0, psIn = 0, psOut = 0;
    dxil::signature_free_rows(stereo.data(), stereo.size(), vsIn, vsOut);
    dxil::signature_free_rows(pixel.data(), pixel.size(), psIn, psOut);
    o.viewRow = std::max(vsOut, psIn);
    const dxil::Result vs = dxil::rewrite(stereo.data(), stereo.size(), o);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.linkedVs = vs.container.data();
    po.linkedVsSize = vs.container.size();
    const dxil::Result ps = dxil::rewrite(pixel.data(), pixel.size(), po);
    if (vs.container.empty() || ps.container.empty()) {
        check(false, ("doubling: the twin's shaders exist (" + vs.error + ps.error + ")").c_str());
        return out;
    }
    debug_errors(g.device.Get(), "before doubling");
    ComPtr<ID3D12RootSignature> root = make_root(g.device.Get());
    auto layout_of = [](UINT step, D3D12_INPUT_ELEMENT_DESC(&el)[2]) {
        el[0] = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        el[1] = {"OFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, step};
        return D3D12_INPUT_LAYOUT_DESC{el, 2};
    };
    D3D12_INPUT_ELEMENT_DESC e1[2], e2[2];
    const D3D12_INPUT_LAYOUT_DESC step1 = layout_of(1, e1), step2 = layout_of(2, e2);
    HRESULT h1 = E_FAIL, h2 = E_FAIL, h3 = E_FAIL;
    ComPtr<ID3D12PipelineState> game =
        make_vi_pso(g.device.Get(), root.Get(), stereo, &pixel, step1, 0, D3D12_VIEW_INSTANCING_FLAG_NONE, 1, &h1);
    ComPtr<ID3D12PipelineState> twin = make_vi_pso(g.device.Get(), root.Get(), vs.container, &ps.container, step2, 0,
                                                   D3D12_VIEW_INSTANCING_FLAG_NONE, 1, &h2);
    ComPtr<ID3D12PipelineState> twinStep1 = make_vi_pso(g.device.Get(), root.Get(), vs.container, &ps.container, step1,
                                                        0, D3D12_VIEW_INSTANCING_FLAG_NONE, 1, &h3);
    out.ran = true;
    out.pso = game && twin && twinStep1;
    char what[240];
    std::snprintf(what, sizeof(what),
                  "doubling sm %ls: pipelines made (game 0x%08lx, twin 0x%08lx, twin step 1 0x%08lx)", sm,
                  static_cast<unsigned long>(h1), static_cast<unsigned long>(h2), static_cast<unsigned long>(h3));
    check(out.pso, what);
    if (!out.pso) return out;
    // The per-instance data (8 float2s, upload heap): elements 1 and 2 the eyes' (0, 0), the rest a shift.
    float inst[16];
    for (int i = 0; i < 8; ++i) inst[2 * i] = inst[2 * i + 1] = (i == 1 || i == 2) ? 0.0f : 0.25f;
    ComPtr<ID3D12Resource> ivb;
    {
        const D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     sizeof(inst),
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        g.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&ivb));
        void* p = nullptr;
        ivb->Map(0, nullptr, &p);
        std::memcpy(p, inst, sizeof(inst));
        ivb->Unmap(0, nullptr);
    }
    float rows[dxil::kRemapRows * 4] = {kLeft.scale,  kLeft.scale,  kLeft.offset,  kLeft.offset,
                                        kRight.scale, kRight.scale, kRight.offset, kRight.offset};
    pixel_rows(rows + 8, kLeft, 0, 0);            // the left focus view at the left eye's place in slice 1
    pixel_rows(rows + 16, kRight, kView, kView);  // the right one at the right eye's
    const std::vector<Copy> eyes = {{4, 8, 8, 12, 0, 0, 0, 0, 1}, {kView + 4, kView + 8, 8, 12, 0, 0, 0, 0, 1}};
    const std::vector<Copy> focus = {
        {4, 12, 4, 12, rows[8], rows[9], rows[10], rows[11], 0.5f},
        {kView + 8, kView + 16, 0, 8, rows[16], rows[17], rows[18], rows[19], 0.5f},
    };
    // WARP's defect (not ours): a per-instance SV_RenderTargetArrayIndex that goes back from 1 to 0 also draws that
    // instance into slice 1. Probed with a plain DXC shader (no rewrite: rt = id & 1, 3 instances); where it shows, the
    // doubled draw's right eye also lands in slice 1 at its own place, exactly its eye copy: those pixels are excused
    // (counted) on such a device, never on one without it.
    bool leak = false;
    {
        constexpr char kRtVs[] = R"(
struct VOut { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; uint rt : SV_RenderTargetArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o; o.pos = float4(p, 0.5, 1); o.vp = (id >> 1) + 2 * (id & 1); o.rt = id & 1; return o; })";
        const auto rv = compile(kRtVs, vsP.c_str(), true);
        D3D12_INPUT_ELEMENT_DESC pe[1] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        ComPtr<ID3D12PipelineState> rp =
            make_vi_pso(g.device.Get(), root.Get(), rv, &pixel, {pe, 1}, 0, D3D12_VIEW_INSTANCING_FLAG_NONE, 1);
        if (rp) {
            const Atlas a = draw_atlas(g, root.Get(), rp.Get(), Submit::kDirect, -1, rows, 2, false, 3, 0, nullptr);
            for (int y = 8; y < 12; ++y)
                for (int x = kView + 4; x < kView + 8; ++x) leak = leak || a.colour[1][(y * kAtlasW + x) * 4] != -1.0f;
        }
        std::printf("doubling sm %ls: device probe, a plain DXC shader's per-instance slice index 0, 1, 0: %s\n", sm,
                    leak ? "instance 2 drawn into slice 1 too (this device's defect: its leaked eye copies excused)"
                         : "as written");
    }
    out.leak = leak;
    auto run = [&](ID3D12PipelineState* pso, UINT instances, UINT start, UINT slices, int& w0, int& w1) {
        const Atlas a =
            draw_atlas(g, root.Get(), pso, Submit::kDirect, -1, rows, slices, false, instances, start, ivb.Get());
        w0 = count_wrong_slice(a.colour[0], a.depth[0], eyes);
        int excused = 0;
        w1 = count_wrong_slice(a.colour[1], a.depth[1], focus, leak ? &eyes : nullptr, &excused);
        return excused;
    };
    int w0 = 0, w1 = 0;
    out.excused = run(twin.Get(), 4, 1, 2, w0, w1);  // the game's DrawInstanced(4, 2, 0, 1), doubled
    const int errs = debug_errors(g.device.Get(), "doubled draw");
    out.debugErrors += errs;
    out.direct = w0 == 0 && w1 == 0 && errs == 0;
    std::snprintf(what, sizeof(what),
                  "doubling sm %ls: one DrawInstanced (2 -> 4 instances, StartInstanceLocation 1, per-instance step "
                  "1 -> 2): eyes in slice 0 (%d wrong), both focus views in slice 1 (%d wrong, %d excused), colour and "
                  "depth; debug layer errors %d",
                  sm, w0, w1, out.excused, errs);
    check(out.direct, what);
    // Controls: each must fail the four-view check.
    int a0 = 0, a1 = 0, b0 = 0, b1 = 0, c0 = 0, c1 = 0, d0 = 0, d1 = 0;
    run(game.Get(), 2, 1, 2, a0, a1);       // no doubling: the game's draw, eyes only
    run(twin.Get(), 4, 1, 1, b0, b1);       // a one-slice target: the focus views over the eyes
    run(twin.Get(), 4, 2, 2, c0, c1);       // StartInstanceLocation doubled too: the wrong elements
    run(twinStep1.Get(), 4, 1, 2, d0, d1);  // the step rate not doubled: the wrong elements
    out.debugErrors += debug_errors(g.device.Get(), "doubling controls");
    out.noDoubling = a0 == 0 && a1 > 0;
    out.oneSlice = b0 > 0;
    out.startDoubled = c0 + c1 > 0;
    out.stepKept = d0 + d1 > 0;
    std::printf(
        "doubling sm %ls controls: no doubling eyes %d / focus %d wrong; one slice eyes %d wrong; start doubled %d; "
        "step rate kept %d\n",
        sm, a0, a1, b0, c0 + c1, d0 + d1);
    return out;
}

// ---- all or none: a depth prepass and its EQUAL pass from the two pipeline sets (the game's, the twins') ----

// A stereo VS with real perspective (w varying per vertex) so depth isn't a constant; the prepass PS writes red, the
// EQUAL pass's green.
constexpr char kDepthVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
VOut main(float3 p : POSITION, uint id : SV_InstanceID) {
    const float w = 0.61 + 0.37 * p.z + 0.05 * p.y;
    const float3 q = float3(p.x * 0.83 + p.y * 0.21 + shift.x, p.y * 0.91 - p.x * 0.17 + shift.y,
                            p.z * 0.73 + 0.13 * p.x + 0.29);
    VOut o;
    o.pos = float4(q.xy * w, q.z * w * 0.9, w);
    o.vp = id & 1;
    return o;
}
)";
constexpr char kRedPs[] = "float4 main(float4 p : SV_Position) : SV_Target { return float4(1, 0, 0, 1); }\n";
constexpr char kGreenPs[] = "float4 main(float4 p : SV_Position) : SV_Target { return float4(0, 1, 0, 1); }\n";

struct DepthMix {
    bool ran = false;
    int gameThenTwin = -1, twinThenGame = -1, sameSet = -1, depthDiffer = -1, covered = 0, errors = 0;
};

DepthMix depth_mix_checks(Gpu& g) {
    DepthMix out;
    constexpr UINT kEyeW = 64, kW = 2 * kEyeW, kH = 64;
    ID3D12Device* dev = g.device.Get();
    const auto vs = compile(kDepthVs, L"vs_6_0", true), red = compile(kRedPs, L"ps_6_0", true),
               green = compile(kGreenPs, L"ps_6_0", true);
    const mv::TwinShaders tr = mv::twin_shaders({vs.data(), vs.size()}, {red.data(), red.size()}, 999, 0, L""),
                          tg = mv::twin_shaders({vs.data(), vs.size()}, {green.data(), green.size()}, 999, 0, L"");
    if (!tr.why.empty() || !tg.why.empty()) {
        check(false, ("depth mix: the twins (" + tr.why + tg.why + ")").c_str());
        return out;
    }
    ComPtr<ID3D12RootSignature> root = make_root(dev);
    const D3D12_INPUT_ELEMENT_DESC el[1] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    auto pso = [&](const std::vector<uint8_t>& v, const std::vector<uint8_t>& p, bool equal) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.VS = {v.data(), v.size()};
        d.PS = {p.data(), p.size()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = equal ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
        d.DepthStencilState.DepthFunc = equal ? D3D12_COMPARISON_FUNC_EQUAL : D3D12_COMPARISON_FUNC_LESS;
        d.InputLayout = {el, 1};
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> made;
        dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made));
        return made;
    };
    const auto gamePre = pso(vs, red, false), gameEq = pso(vs, green, true);
    const auto twinPre = pso(tr.vs, tr.ps.empty() ? red : tr.ps, false),
               twinEq = pso(tg.vs, tg.ps.empty() ? green : tg.ps, true);
    if (!gamePre || !gameEq || !twinPre || !twinEq) {
        check(false, "depth mix: the pipelines are made");
        return out;
    }
    out.ran = true;
    D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC cd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kW,
                           kH,
                           2,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_RESOURCE_DESC dd = cd;
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cc{DXGI_FORMAT_R32G32B32A32_FLOAT, {0, 0, 0, 0}}, dc{DXGI_FORMAT_D32_FLOAT};
    dc.DepthStencil = {1.0f, 0};
    // A strip over most of each eye, its corners at different depths.
    const float verts[12] = {-0.8f, -0.7f, 0.2f, -0.6f, 0.6f, 0.9f, 0.7f, -0.5f, 0.4f, 0.5f, 0.8f, 0.7f};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 sizeof(verts),
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> vb;
    dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                 IID_PPV_ARGS(&vb));
    void* p = nullptr;
    vb->Map(0, nullptr, &p);
    std::memcpy(p, verts, sizeof(verts));
    vb->Unmap(0, nullptr);
    float rows[dxil::kRemapRows * 4] = {kLeft.scale,  kLeft.scale,  kLeft.offset,  kLeft.offset,
                                        kRight.scale, kRight.scale, kRight.offset, kRight.offset};
    pixel_rows(rows + 8, kLeft, 0, 0);
    pixel_rows(rows + 16, kRight, kEyeW, kEyeW);
    // Draws the prepass (pso a, instances na) then the EQUAL pass (pso b, nb) into a fresh 2-slice atlas; slice 0's
    // colour and depth read back.
    auto run = [&](ID3D12PipelineState* a, UINT na, ID3D12PipelineState* b, UINT nb, std::vector<float>& colour,
                   std::vector<float>& depth) {
        ComPtr<ID3D12Resource> ct, dt, back;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cc,
                                     IID_PPV_ARGS(&ct));
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                     IID_PPV_ARGS(&dt));
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fc{}, fd{};
        UINT64 cTotal = 0, dTotal = 0;
        dev->GetCopyableFootprints(&cd, 0, 1, 0, &fc, nullptr, nullptr, &cTotal);
        dev->GetCopyableFootprints(&dd, 0, 1, 0, &fd, nullptr, nullptr, &dTotal);
        fd.Offset = (cTotal + 511) & ~511ull;
        D3D12_RESOURCE_DESC rd = bd;
        rd.Width = fd.Offset + dTotal;
        dev->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                     IID_PPV_ARGS(&back));
        ComPtr<ID3D12DescriptorHeap> rh, dh;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dh));
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rh->GetCPUDescriptorHandleForHeapStart(),
                                          dsv = dh->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC rv{DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
        rv.Texture2DArray = {0, 0, 2, 0};
        dev->CreateRenderTargetView(ct.Get(), &rv, rtv);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
        dv.Texture2DArray = {0, 0, 2};
        dev->CreateDepthStencilView(dt.Get(), &dv, dsv);
        g.allocator->Reset();
        g.list->Reset(g.allocator.Get(), a);
        const float zero[4] = {};
        g.list->ClearRenderTargetView(rtv, zero, 0, nullptr);
        g.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        g.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        g.list->SetGraphicsRootSignature(root.Get());
        g.list->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
        g.list->SetGraphicsRoot32BitConstants(1, dxil::kRemapRows * 4, rows, 0);
        D3D12_VIEWPORT vps[4];
        D3D12_RECT sc[4];
        for (int i = 0; i < 4; ++i) {
            const float x = (i & 1) ? float(kEyeW) : 0.0f;
            vps[i] = {x, 0, float(kEyeW), float(kH), 0, 1};
            sc[i] = {LONG(x), 0, LONG(x) + LONG(kEyeW), LONG(kH)};
        }
        g.list->RSSetViewports(4, vps);
        g.list->RSSetScissorRects(4, sc);
        g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 12};
        g.list->IASetVertexBuffers(0, 1, &vbv);
        g.list->DrawInstanced(4, na, 0, 0);
        if (b) {
            g.list->SetPipelineState(b);
            g.list->DrawInstanced(4, nb, 0, 0);
        }
        D3D12_RESOURCE_BARRIER br[2] = {};
        br[0].Transition = {ct.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
        br[1].Transition = {dt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
        g.list->ResourceBarrier(2, br);
        D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
            src{ct.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.PlacedFootprint = fc;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        dst.PlacedFootprint = fd;
        src.pResource = dt.Get();
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        g.run();
        colour.assign(kW * kH * 4, 0);
        depth.assign(kW * kH, 0);
        back->Map(0, nullptr, &p);
        for (UINT y = 0; y < kH; ++y) {
            std::memcpy(&colour[y * kW * 4], static_cast<uint8_t*>(p) + fc.Offset + y * fc.Footprint.RowPitch, kW * 16);
            std::memcpy(&depth[y * kW], static_cast<uint8_t*>(p) + fd.Offset + y * fd.Footprint.RowPitch, kW * 4);
        }
        back->Unmap(0, nullptr);
    };
    // Missing: pixels the prepass covered (depth < 1) that the EQUAL pass didn't colour green.
    auto missing = [&](const std::vector<float>& c, const std::vector<float>& d) {
        int n = 0, covered = 0;
        for (UINT i = 0; i < kW * kH; ++i) {
            if (d[i] >= 1.0f) continue;
            ++covered;
            n += c[i * 4 + 1] == 1.0f && c[i * 4] == 0.0f ? 0 : 1;
        }
        out.covered = covered;
        return n;
    };
    std::vector<float> c, d, dGame, dTwin;
    run(gamePre.Get(), 2, gameEq.Get(), 2, c, d);
    out.sameSet = missing(c, d);
    run(gamePre.Get(), 2, twinEq.Get(), 4, c, d);
    out.gameThenTwin = missing(c, d);
    run(twinPre.Get(), 4, gameEq.Get(), 2, c, d);
    out.twinThenGame = missing(c, d);
    run(gamePre.Get(), 2, nullptr, 0, c, dGame);
    run(twinPre.Get(), 4, nullptr, 0, c, dTwin);
    out.depthDiffer = 0;
    for (size_t i = 0; i < dGame.size(); ++i) out.depthDiffer += std::memcmp(&dGame[i], &dTwin[i], 4) ? 1 : 0;
    out.errors = debug_errors(dev, "depth mix");
    return out;
}

// ---- the corpus: a game's shader containers ----

// A vertex shader's input layout from its disassembly (non-system inputs, 4 components of the element's type) and a
// root signature from its resources (one descriptor table per range), for a pipeline with that vertex shader alone.
struct VsBinding {
    struct El {  // a signature element: name, semantic index, register and column, semantic kind
        std::string name;
        long long index, row, col, kind;
    };
    std::vector<El> in, out;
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

VsBinding vs_binding(const std::string& ir, bool layout = true) {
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
        for (int side = 0; side < 2; ++side) {
            const int list = sigs.size() > static_cast<size_t>(side) ? ref(sigs[side]) : -1;
            if (list < 0) continue;
            for (const std::string& el : tuple_ops(md[list])) {
                const auto e = tuple_ops(md[ref(el)]);
                if (e.size() < 10) continue;
                const auto indices = tuple_ops(md[ref(e[4])]);
                for (size_t k = 0; k < indices.size(); ++k)  // (an array element: one register per index)
                    (side ? b.out : b.in)
                        .push_back({e[1].substr(2, e[1].size() - 3), num(indices[k]),
                                    num(e[8]) < 0 ? -1 : num(e[8]) + static_cast<long long>(k), num(e[9]), num(e[3])});
            }
        }
        if (const int in = ref(sigs[0]); in >= 0 && layout) {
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

HRESULT vs_only_pso(ID3D12Device* device, const std::vector<uint8_t>& vs, std::string& why, UINT views = 0) {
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
    if (views) {  // view instancing (mv12::kViewLocations), through a pipeline stream
        make_vi_pso(device, root.Get(), vs, nullptr, {b.layout.data(), static_cast<UINT>(b.layout.size())}, views,
                    D3D12_VIEW_INSTANCING_FLAG_NONE, false, &hr);
        if (FAILED(hr)) why = "view-instanced pipeline";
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

// Whether a pixel shader links to a vertex shader: each of its inputs the rasterizer doesn't make is an output of the
// vertex shader at the same register and column (by name and index, SV_Position by kind).
bool links(const VsBinding& vs, const VsBinding& ps) {
    for (const VsBinding::El& in : ps.in) {
        // (made by the rasterizer: SV_PrimitiveID, SV_SampleIndex, SV_IsFrontFace, SV_Coverage, SV_InnerCoverage,
        // SV_ViewID, SV_Barycentrics)
        if (in.row < 0 || in.kind == 10 || (in.kind >= 12 && in.kind <= 15) || in.kind == 23 || in.kind == 24) continue;
        bool found = false;
        for (const VsBinding::El& out : vs.out)
            found = found || (in.kind == 3 ? out.kind == 3
                                           : _stricmp(out.name.c_str(), in.name.c_str()) == 0 &&
                                                 out.index == in.index && out.row == in.row && out.col == in.col);
        if (!found) return false;
    }
    return true;
}

// A pipeline of a vertex and a pixel shader (their bindings: one table per range, both shaders' ranges), `views` view
// instances (0: none), as many colour targets as the pixel shader writes.
HRESULT pair_pso(ID3D12Device* device, const std::vector<uint8_t>& vs, const VsBinding& bv,
                 const std::vector<uint8_t>& ps, const VsBinding& bp, UINT views) {
    std::vector<D3D12_DESCRIPTOR_RANGE1> ranges = bv.ranges;
    for (const D3D12_DESCRIPTOR_RANGE1& r : bp.ranges) {
        bool dup = false;
        for (const D3D12_DESCRIPTOR_RANGE1& h : ranges)
            dup = dup || (h.RangeType == r.RangeType && h.BaseShaderRegister == r.BaseShaderRegister &&
                          h.RegisterSpace == r.RegisterSpace);
        if (!dup) ranges.push_back(r);
    }
    std::vector<D3D12_ROOT_PARAMETER1> params;
    for (const D3D12_DESCRIPTOR_RANGE1& r : ranges) {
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
                                                              IID_PPV_ARGS(&root))))
        return hr;
    UINT targets = 1;
    for (const VsBinding::El& o : bp.out)
        if (o.kind == 16) targets = std::max<UINT>(targets, static_cast<UINT>(o.index) + 1);
    make_vi_pso(device, root.Get(), vs, &ps, {bv.layout.data(), static_cast<UINT>(bv.layout.size())}, views,
                D3D12_VIEW_INSTANCING_FLAG_NONE, targets, &hr);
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
    int viTried = 0, viOk = 0, viPsoTried = 0, viPso = 0, viPixelOk = 0, viPixelSame = 0;
    std::map<std::string, int> psoFailures;
    std::vector<std::vector<uint8_t>> viTwins, stereoOriginals, pixels, stereoAll;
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
            if (stereo) stereoAll.push_back(bytes);
            o.transform = stereo ? dxil::Transform::kStereoToQuad : dxil::Transform::kPerEyeToPair;
            const dxil::Result r = dxil::rewrite(bytes.data(), bytes.size(), o);
            if (r.error.empty())
                ++vsOk;
            else
                ++refusals[std::string(stereo ? "stereo->quad: " : "per-eye->pair: ") + first_line(r.error)];
            if (stereo) {  // F1: the view-instanced twin, as the service would ask for it
                ++viTried;
                dxil::Options vo;
                vo.lowerValidatorVersion = lowerValver;
                vo.transform = dxil::Transform::kStereoToQuadViewId;
                vo.viewOutput = true;
                int in = 0, outRows = 0;
                dxil::signature_free_rows(bytes.data(), bytes.size(), in, outRows);
                vo.viewRow = outRows;
                const dxil::Result v = dxil::rewrite(bytes.data(), bytes.size(), vo);
                if (v.error.empty()) {
                    ++viOk;
                    viTwins.push_back(v.container);
                    stereoOriginals.push_back(bytes);
                } else {
                    ++refusals["view instancing: " + first_line(v.error)];
                }
                if (g && v.error.empty()) {
                    ++viPsoTried;
                    std::string why;
                    const HRESULT h = vs_only_pso(g->device.Get(), v.container, why, mv::kViewInstances);
                    if (SUCCEEDED(h))
                        ++viPso;
                    else {
                        char k[96];
                        std::snprintf(k, sizeof(k), "%s 0x%08lx", why.c_str(), static_cast<unsigned long>(h));
                        ++psoFailures[k];
                    }
                }
            }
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
            pixels.push_back(bytes);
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
    // Each pixel shader behind a view-instanced twin (the pairs aren't known offline: the first twin whose view row is
    // free in the pixel shader's input; the rewrite reads the twin's SQVFR_VIEW, SV_ViewID's tables computed again).
    for (const auto& px : pixels) {
        dxil::Options po;
        po.lowerValidatorVersion = lowerValver;
        po.transform = dxil::Transform::kPixelFocusToEye;
        dxil::Result r;
        for (const auto& twin : viTwins) {
            po.linkedVs = twin.data();
            po.linkedVsSize = twin.size();
            r = dxil::rewrite(px.data(), px.size(), po);
            if (r.error.find("already uses the view's register") == std::string::npos) break;
        }
        if (r.error.empty() && r.changed)
            ++viPixelOk;
        else if (r.error.empty())
            ++viPixelSame;
        else
            ++refusals["view instancing pixel focus->eye: " + first_line(r.error)];
    }
    // Whole pipelines: each stereo vertex shader with each pixel shader that links to it, the game's pair (no view
    // instancing) against the twin pair (2 view instances, the pixel twin behind the vertex twin).
    int pairs = 0, pairOriginal = 0, pairTwin = 0, pairBoth = 0, probed = 0;
    std::map<std::string, int> pairFailures, pairShapes;
    if (g) {
        std::vector<VsBinding> pxB;
        for (const auto& px : pixels) pxB.push_back(vs_binding(dxil::disassemble(px.data(), px.size()), false));
        for (size_t i = 0; i < stereoOriginals.size(); ++i) {
            const VsBinding vo = vs_binding(dxil::disassemble(stereoOriginals[i].data(), stereoOriginals[i].size()));
            const VsBinding vt = vs_binding(dxil::disassemble(viTwins[i].data(), viTwins[i].size()));
            if (!vo.ok || !vt.ok) continue;
            for (size_t j = 0; j < pixels.size(); ++j) {
                if (!pxB[j].ok || !links(vo, pxB[j])) continue;
                ++pairs;
                const bool a = SUCCEEDED(pair_pso(g->device.Get(), stereoOriginals[i], vo, pixels[j], pxB[j], 0));
                dxil::Options po;
                po.lowerValidatorVersion = lowerValver;
                po.transform = dxil::Transform::kPixelFocusToEye;
                po.linkedVs = viTwins[i].data();
                po.linkedVsSize = viTwins[i].size();
                const dxil::Result pt = dxil::rewrite(pixels[j].data(), pixels[j].size(), po);
                if (!pt.error.empty()) {
                    ++pairFailures["pixel twin: " + first_line(pt.error)];
                    continue;
                }
                const VsBinding pb = vs_binding(dxil::disassemble(pt.container.data(), pt.container.size()), false);
                const HRESULT h = pair_pso(g->device.Get(), viTwins[i], vt, pt.container, pb, mv::kViewInstances);
                {  // the pair's shape against the outcome: the VS's viewport index register, the PS's inputs
                    long long vpRow = -1, psMax = -1;
                    bool psVp = false;
                    for (const VsBinding::El& o2 : vo.out)
                        if (o2.kind == 5) vpRow = o2.row;
                    for (const VsBinding::El& i2 : pxB[j].in) {
                        psVp = psVp || i2.kind == 5;
                        if (i2.kind != 13 && i2.kind != 12 && i2.kind != 10) psMax = std::max(psMax, i2.row);
                    }
                    std::string sys;
                    for (const VsBinding::El& i2 : pxB[j].in)
                        if (i2.kind != 0 && i2.kind != 3)
                            sys += " " + i2.name + "@" + std::to_string(i2.row) + "." + std::to_string(i2.col);
                    char k[240];
                    std::snprintf(k, sizeof(k),
                                  "%s: PS reads SV_ViewportArrayIndex %s, a register past it %s, system "
                                  "inputs:%s",
                                  SUCCEEDED(h) ? "made" : "refused", psVp ? "yes" : "no", psMax > vpRow ? "yes" : "no",
                                  sys.empty() ? " none" : sys.c_str());
                    ++pairShapes[k];
                }
                pairOriginal += a ? 1 : 0;
                pairTwin += SUCCEEDED(h) ? 1 : 0;
                pairBoth += a && SUCCEEDED(h) ? 1 : 0;
                if (a && FAILED(h) && pairFailures.size() < 4 && ++probed <= 20) {
                    // Which half D3D12 refuses: the game's own pair under view instancing, each twin with the game's
                    // other shader.
                    const bool gameVi = SUCCEEDED(
                        pair_pso(g->device.Get(), stereoOriginals[i], vo, pixels[j], pxB[j], mv::kViewInstances));
                    const bool vsTwin =
                        SUCCEEDED(pair_pso(g->device.Get(), viTwins[i], vt, pixels[j], pxB[j], mv::kViewInstances));
                    const bool psTwin = SUCCEEDED(
                        pair_pso(g->device.Get(), stereoOriginals[i], vo, pt.container, pb, mv::kViewInstances));
                    char k[160];
                    std::snprintf(k, sizeof(k),
                                  "twin pair 0x%08lx (2 views: the game's pair %s, VS twin + game PS %s, game VS + PS "
                                  "twin %s)",
                                  static_cast<unsigned long>(h), gameVi ? "made" : "refused",
                                  vsTwin ? "made" : "refused", psTwin ? "made" : "refused");
                    ++pairFailures[k];
                }
            }
        }
        if (const int errs = debug_errors(g->device.Get(), "pairs"))
            std::printf("  debug layer errors (pairs): %d\n", errs);
    }
    // F1 stage 2: each stereo vertex shader with each pixel shader that links to it, as the service makes the twin
    // (mv12::twin_shaders: kStereoToQuad doubled, slice index, view output; the pixel twin behind it), no view
    // instancing: the game's pair against the twin pair.
    int dPairs = 0, dGame = 0, dTwin = 0, dBoth = 0, dRefused = 0;
    std::map<std::string, int> dFailures;
    if (g) {
        std::vector<VsBinding> pxB;
        for (const auto& px : pixels) pxB.push_back(vs_binding(dxil::disassemble(px.data(), px.size()), false));
        for (const auto& vsBytes : stereoAll) {
            const VsBinding vo = vs_binding(dxil::disassemble(vsBytes.data(), vsBytes.size()));
            if (!vo.ok) continue;
            for (size_t j = 0; j < pixels.size(); ++j) {
                if (!pxB[j].ok || !links(vo, pxB[j])) continue;
                ++dPairs;
                const bool a = SUCCEEDED(pair_pso(g->device.Get(), vsBytes, vo, pixels[j], pxB[j], 0));
                const mv::TwinShaders t = mv::twin_shaders({vsBytes.data(), vsBytes.size()},
                                                           {pixels[j].data(), pixels[j].size()}, 999, 0, L"");
                if (!t.why.empty()) {
                    ++dRefused;
                    ++dFailures["twin refused: " + first_line(t.why)];
                    dGame += a ? 1 : 0;
                    continue;
                }
                const std::vector<uint8_t>& tps = t.ps.empty() ? pixels[j] : t.ps;
                const VsBinding tv = vs_binding(dxil::disassemble(t.vs.data(), t.vs.size()));
                const VsBinding tp = vs_binding(dxil::disassemble(tps.data(), tps.size()), false);
                const HRESULT h = pair_pso(g->device.Get(), t.vs, tv, tps, tp, 0);
                dGame += a ? 1 : 0;
                dTwin += SUCCEEDED(h) ? 1 : 0;
                dBoth += a && SUCCEEDED(h) ? 1 : 0;
                if (a && FAILED(h)) {
                    char k[96];
                    std::snprintf(k, sizeof(k), "twin pair 0x%08lx", static_cast<unsigned long>(h));
                    ++dFailures[k];
                }
            }
        }
        if (const int errs = debug_errors(g->device.Get(), "doubled pairs"))
            std::printf("  debug layer errors (doubled pairs, expected only for refused ones): %d\n", errs);
    }
    for (const auto& [why, n] : dFailures) std::printf("  doubling pair %4d: %s\n", n, why.c_str());
    std::printf("corpus %s: %d DXIL containers:", folder.string().c_str(), files);
    for (const auto& [why, n] : pairFailures) std::printf("  pair refused %3d: %s\n", n, why.c_str());
    for (const auto& [shape, n] : pairShapes) std::printf("  twin pair %4d %s\n", n, shape.c_str());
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
    const bool viPass = viOk == viTried && viTried > 0 && (!g || viPso == viPsoTried) &&
                        viPixelOk + viPixelSame == static_cast<int>(pixels.size()) &&
                        (!g || (pairs > 0 && pairBoth == pairOriginal));
    std::printf(
        "dxil gate F1 corpus: stereo_vs=%d view_instanced_twins=%d/%d twin_pso_2_views=%d/%d ps_behind_twin=%d/%zu "
        "(unchanged %d) linked_pairs=%d pair_pso_game=%d pair_pso_twin_2_views=%d (both %d) -> %s\n",
        stereoVs, viOk, viTried, viPso, viPsoTried, viPixelOk + viPixelSame, pixels.size(), viPixelSame, pairs,
        pairOriginal, pairTwin, pairBoth, viPass ? "PASS" : "CHECK (see the refusals above)");
    const bool dPass = !g || (dPairs > 0 && dBoth == dGame && dRefused == 0);
    std::printf(
        "dxil gate F1 doubling corpus: stereo_vs=%zu linked_pairs=%d pair_pso_game=%d twins_refused=%d "
        "pair_pso_twin=%d (both %d) -> %s\n",
        stereoAll.size(), dPairs, dGame, dRefused, dTwin, dBoth,
        dPass ? "PASS" : "CHECK (see the doubling pair lines)");
    return pass && dPass ? 0 : 1;
}

}  // namespace

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // (a crash keeps every line printed before it)
    std::filesystem::path corpusFolder;
    bool lowerValver = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--hardware") == 0)
            hardware = true;
        else if (std::strcmp(argv[i], "--dump-twin") == 0)
            dumpTwin = true;
        else if (std::strcmp(argv[i], "--runtime") == 0 && i + 1 < argc)
            for (const char* c = argv[++i]; *c; ++c) runtimeDir += static_cast<wchar_t>(*c);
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
    // The debug layer on before the device (Graphics Tools): view instancing's draws are checked by it.
    ComPtr<ID3D12Debug> debugLayer;
    const bool layer = runtimeDir.empty() ? SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)))
                                          : true;  // (another runtime: its device factory's own)
    if (debugLayer) debugLayer->EnableDebugLayer();
    std::printf("debug layer: %s\n", layer ? "on" : "not installed (its error counts below see nothing)");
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
    ViOutcome v61, v66;
    if (device && gpu.shaderModel >= D3D_SHADER_MODEL_6_1) {
        v61 = vi_checks(gpu, L"6_1", true);
        if (gpu.shaderModel >= D3D_SHADER_MODEL_6_6) v66 = vi_checks(gpu, L"6_6", false);
    } else {
        std::puts("note no D3D12 device with shader model 6.1: the view-instancing draws skipped");
    }
    auto viOk = [](const ViOutcome& v) { return v.ran && v.pso && v.direct && v.indirect && v.mask; };
    const bool viPass = viOk(v61) && (!v66.ran || viOk(v66)) && layer;
    std::printf(
        "dxil gate F1 view instancing: tier=%d pso=%s direct_draw=%s execute_indirect=%s view_instance_mask=%s "
        "sm66=%s debug_layer=%s errors=%d -> %s\n",
        static_cast<int>(v61.tier), v61.pso ? "made" : "no", v61.direct ? "ok" : "no", v61.indirect ? "ok" : "no",
        v61.mask ? "ok" : "no", v66.ran ? (viOk(v66) ? "ok" : "no") : "skipped", layer ? "on" : "missing",
        v61.debugErrors + v66.debugErrors, viPass ? "PASS" : "CHECK (see the FAIL lines)");
    const bool viControl = v61.control && v61.noVi && v61.noSlice;
    std::printf(
        "dxil gate F1 view instancing control: game's pipeline=%s twin_without_view_instancing=%s "
        "one_slice_target=%s -> %s\n",
        v61.control ? "no focus views" : "?", v61.noVi ? "eyes only" : "?", v61.noSlice ? "focus over the eyes" : "?",
        viControl ? "FAIL as it must" : "CHECK (a control passed: the check can't tell)");
    if (!viPass) check(false, "the view-instancing gate passes");
    // (VS writes SV_Position only | + SV_ViewportArrayIndex | + SV_RenderTargetArrayIndex | + a TEXCOORD) x (PS reads
    // SV_IsFrontFace, SV_PrimitiveID, SV_SampleIndex)
    std::printf(
        "dxil gate F1 rasterizer inputs: pairs (VS: position only | +viewport index | +slice index | +texcoord) "
        "x (PS: front face, primitive id, sample index):%s; our pixel twin of a front-face PS %s -> %s\n",
        v61.rasterInputs.c_str(), v61.faceTwinMade ? "made" : "refused",
        v61.rasterInputsRefused ? "CHECK (D3D12 refuses a view-instanced pipeline whose PS reads SV_IsFrontFace "
                                  "or SV_PrimitiveID behind a VS with more outputs than SV_Position)"
                                : "PASS");
    {
        const char* why = nullptr;
        check(mv::four_views_route(D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED, false, why) ==
                      mv::FourViews::kInstanceDoubling &&
                  mv::four_views_route(D3D12_VIEW_INSTANCING_TIER_3, false, why) == mv::FourViews::kInstanceDoubling &&
                  mv::four_views_route(D3D12_VIEW_INSTANCING_TIER_1, true, why) == mv::FourViews::kViewInstancing,
              "four views route: tier 0 or a refused twin -> instance doubling, else view instancing");
        std::printf("dxil gate F1 route: tier 0 or a refused twin -> instance doubling (the service's route), %s\n",
                    mv::instance_doubling_needs());
    }
    DoublingOutcome d60, d66;
    if (device && gpu.viewportFromVs) {
        d60 = doubling_checks(gpu, L"6_0");
        if (gpu.shaderModel >= D3D_SHADER_MODEL_6_6) d66 = doubling_checks(gpu, L"6_6");
    }
    {
        const bool pass = d60.ran && d60.pso && d60.direct && (!d66.ran || (d66.pso && d66.direct)) && layer;
        std::printf(
            "dxil gate F1 instance doubling: device=%s pso=%s direct_draw=%s sm66=%s start_instance=1 "
            "step_rate=1->2 device_slice_defect=%s excused=%d debug_layer=%s errors=%d -> %s\n",
            hardware ? "hardware" : "WARP", d60.pso ? "made" : "no", d60.direct ? "ok" : "no",
            d66.ran ? (d66.direct ? "ok" : "no") : "skipped", d60.leak ? "yes" : "no", d60.excused + d66.excused,
            layer ? "on" : "missing", d60.debugErrors + d66.debugErrors,
            !pass                       ? "CHECK (see the FAIL lines)"
            : d60.excused + d66.excused ? "PASS (this device's slice leak excused: --hardware for the strict run)"
                                        : "PASS");
        const bool ctrl = d60.noDoubling && d60.oneSlice && d60.startDoubled && d60.stepKept;
        std::printf(
            "dxil gate F1 instance doubling control: no_doubling=%s one_slice_target=%s start_doubled=%s "
            "step_rate_kept=%s -> %s\n",
            d60.noDoubling ? "eyes only" : "?", d60.oneSlice ? "focus over the eyes" : "?",
            d60.startDoubled ? "wrong elements" : "?", d60.stepKept ? "wrong elements" : "?",
            ctrl ? "FAIL as it must" : "CHECK (a control passed: the check can't tell)");
        check(pass, "the instance doubling gate passes");
        check(ctrl, "the instance doubling controls fail");
    }
    if (device) {  // (a report: the RTX's answer is what the all-or-none rule rests on; WARP's is WARP's)
        const DepthMix dm = depth_mix_checks(gpu);
        std::printf(
            "dxil gate F1 depth mix: device=%s covered=%d missing: game prepass + game EQUAL=%d, game prepass + twin "
            "EQUAL=%d, twin prepass + game EQUAL=%d; prepass depth bit-different pixels game vs twin=%d; debug errors "
            "%d -> %s\n",
            hardware ? "hardware" : "WARP", dm.covered, dm.sameSet, dm.gameThenTwin, dm.twinThenGame, dm.depthDiffer,
            dm.errors,
            !dm.ran || dm.sameSet != 0 ? "CHECK (the same-set control lost pixels: the check can't tell)"
            : dm.gameThenTwin || dm.twinThenGame || dm.depthDiffer
                ? "MIXED SETS DIFFER (all or none required on this device)"
                : "bit-identical on this device");
        check(dm.ran && dm.sameSet == 0 && dm.errors == 0, "depth mix: the same-set control keeps every pixel");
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
