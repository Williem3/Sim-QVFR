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
//   sim_qvfr_tests dxil_rewrite_test --divisor-container <container> <row> <srcRow> <components>   (live eyes' edit)
//   sim_qvfr_tests dxil_rewrite_test [--hardware] --eye-corpus <folder>   (every stereo pair's eyes, the game's against
//                                    the doubled twin's, bit for bit; --eye-pair <vs> <ps>: one pair, its child process)
// The corpus run (local only, never a game's shaders in the repository) counts round trips, transforms and pipelines
// made from each vertex shader, with the reasons of the refusals. The DXC folder: SIM_QVFR_DXC_DIR, else the Windows SDK's.
#include <algorithm>
#include <chrono>
#include <atomic>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <ole2.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include "engine/d3d12_multiview.h"
#include "engine/d3d12_multiview_logic.h"
#include "engine/d3d12_multiview_live_consts.h"
#include "engine/dxbc_patch.h"
#include "engine/dxil_rewrite.h"
#include "games/ace/shader_names.h"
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
// `bind`: more of the draw's root arguments (descriptor heaps, tables), after the root signature is set.
Atlas draw_atlas(Gpu& g, ID3D12RootSignature* root, ID3D12PipelineState* pso, Submit submit, int mask,
                 const float* remapRows, UINT slices = 2, bool freshList = false, UINT instances = 2, UINT start = 0,
                 ID3D12Resource* perInstance = nullptr,
                 const std::function<void(ID3D12GraphicsCommandList*)>& bind = nullptr) {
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
    if (bind) bind(g.list.Get());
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
    rows[27] = 1;                                 // row 6.w: the focus views in slice 1 (the service's)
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
    rows[27] = 1;                                 // row 6.w: the focus views in slice 1 (the service's)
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
    {  // Row 6.w (the focus views' array slice): 0, as in a focus texture of one slice, writes no focus pixel into slice
        // 1; 1 (above) writes them all there. The slice comes from the constants, not from the instance alone.
        rows[27] = 0;
        const Atlas z = draw_atlas(g, root.Get(), twin.Get(), Submit::kDirect, -1, rows, 2, false, 4, 1, ivb.Get());
        rows[27] = 1;
        int excused = 0;  // (this device's defect: an eye's copy in slice 1 at its own place, excused as above)
        const int inSlice1 = count_wrong_slice(z.colour[1], z.depth[1], {}, leak ? &eyes : nullptr, &excused);
        const int zErrs = debug_errors(g.device.Get(), "row 6.w 0");
        const bool ok = !inSlice1 && !zErrs && out.direct;
        std::printf(
            "dxil gate row-6w sm %ls: 6.w=0 focus pixels in slice 1=%d (6.w=1: all of them, %s) errors=%d -> %s\n", sm,
            inSlice1, out.direct ? "as the gate above" : "NOT as the gate above", zErrs,
            ok ? "PASS" : "CHECK (a focus pixel in slice 1 with 6.w 0)");
        std::printf("dxil gate row-6w sm %ls control: 6.w=1 slice 1 wrong=%d -> %s\n", sm, w1,
                    w1 == 0 ? "FAIL as it must (the focus views there)" : "CHECK (the control drew none)");
        check(ok, "doubling: row 6.w 0 keeps the focus views out of slice 1 (the slice from the constants)");
    }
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

// ---- texture detail per view (Options::mipBias): the eyes sample a coarser mip, the focus views the game's ----

// A stereo square whose UV spans one 4x4 texture over its 4 eye pixels (LOD 0 in an eye, -1 in a focus view at 2x).
constexpr char kMipVs[] = R"(
struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o; o.pos = float4(p, 0.5, 1.0); o.uv = (p + 0.5) * 2.0; o.vp = id & 1; return o; }
)";
// r: an implicit-LOD Sample of the mip chain; g: a one-mip texture (a render target read as a texture); b: an explicit
// SampleLevel (left as the game's); a: SampleGrad + 2 x SampleBias(0) of the chain. SV_Position declared, not read.
constexpr char kMipPs[] = R"(
Texture2D chain : register(t0); Texture2D flat : register(t1); SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target {
    return float4(chain.Sample(s, uv).r, flat.Sample(s, uv).r, chain.SampleLevel(s, uv, 0).r,
                  chain.SampleGrad(s, uv, ddx(uv), ddy(uv)).r + 2.0 * chain.SampleBias(s, uv, 0.0).r); }
)";
constexpr float kMip[3] = {0.25f, 0.5f, 0.75f};  // the chain's mips 0-2 (4x4, 2x2, 1x1)
constexpr float kFlat = 0.875f;

struct MipOutcome {
    bool ran = false, made = false, pass = false, control = false, split = false;
    int eyeWrong = 0, focusWrong = 0, eyePx = 0, focusPx = 0, biased = 0, errors = 0;
    int ctrlEyeWrong = 0, plainEyeWrong = 0, splitWrong = 0, splitPx = 0;
    std::string why;
};

// Offline: the rewrite's text. The implicit-LOD samples biased (2 Sample made SampleBias, 1 SampleBias, 1 SampleGrad),
// SampleLevel left, the Sample declaration gone, the container validated and signed; a comparison-only pixel shader
// (a shadow map's) left unchanged.
void mip_bias_offline() {
    const auto stereo = compile(kMipVs, L"vs_6_0", true), pixel = compile(kMipPs, L"ps_6_0", true);
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    o.arrayIndex = true;
    o.viewOutput = true;
    const dxil::Result vs = dxil::rewrite(stereo.data(), stereo.size(), o);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.linkedVs = vs.container.data();
    po.linkedVsSize = vs.container.size();
    po.mipBias = true;
    const dxil::Result ps = dxil::rewrite(pixel.data(), pixel.size(), po);
    const std::string ir =
        ps.container.empty() ? std::string() : dxil::disassemble(ps.container.data(), ps.container.size());
    auto count = [&](const char* what) {
        int n = 0;
        for (size_t at = ir.find(what); at != std::string::npos; at = ir.find(what, at + 1)) ++n;
        return n;
    };
    const int sampleCalls = count("call %dx.types.ResRet.f32 @dx.op.sample.f32("),
              biasCalls = count("call %dx.types.ResRet.f32 @dx.op.sampleBias.f32("),
              levelCalls = count("call %dx.types.ResRet.f32 @dx.op.sampleLevel.f32("),
              sampleDecl = count("declare %dx.types.ResRet.f32 @dx.op.sample.f32(");
    const bool pass = ps.error.empty() && ps.validated && ps.mipBiased == 4 && sampleCalls == 0 && biasCalls == 3 &&
                      levelCalls == 1 && sampleDecl == 0;
    std::printf(
        "dxil gate mip-bias offline: validated=%d biased=%d sample=%d sampleBias=%d sampleLevel=%d sample_decl=%d "
        "notes=\"%s\" -> %s\n",
        ps.validated ? 1 : 0, ps.mipBiased, sampleCalls, biasCalls, levelCalls, sampleDecl, ps.notes.c_str(),
        pass ? "PASS" : ("CHECK (" + ps.error + ")").c_str());
    check(pass, "mip bias offline: the implicit-LOD samples biased, SampleLevel left, validated");
    // A shadow-map read (SampleCmpLevelZero) and no SV_Position read: nothing to do, the game's shader stays.
    constexpr char kCmpPs[] = R"(
Texture2D<float> shadow : register(t0); SamplerComparisonState c : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target {
    return shadow.SampleCmpLevelZero(c, uv, 0.5).xxxx; }
)";
    const auto cmp = compile(kCmpPs, L"ps_6_0", true);
    const dxil::Result cr = dxil::rewrite(cmp.data(), cmp.size(), po);
    // Control: the same chain pixel shader without the option is left unchanged (it reads no SV_Position).
    po.mipBias = false;
    const dxil::Result off = dxil::rewrite(pixel.data(), pixel.size(), po);
    std::printf("dxil gate mip-bias comparison: changed=%d biased=%d error=\"%s\" -> %s\n", cr.changed ? 1 : 0,
                cr.mipBiased, cr.error.c_str(), cr.error.empty() && !cr.changed && !cr.mipBiased ? "PASS" : "CHECK");
    std::printf("dxil gate mip-bias offline control: option off changed=%d biased=%d -> %s\n", off.changed ? 1 : 0,
                off.mipBiased, !off.changed && !off.mipBiased ? "FAIL as it must" : "CHECK");
    check(cr.error.empty() && !cr.changed && !cr.mipBiased,
          "mip bias: a comparison-only pixel shader stays the game's");
    check(!off.changed && !off.mipBiased, "mip bias control: without the option the pixel shader stays the game's");
}

MipOutcome mip_bias_checks(Gpu& g, const wchar_t* sm) {
    MipOutcome out;
    ID3D12Device* dev = g.device.Get();
    const std::wstring vsP = std::wstring(L"vs_") + sm, psP = std::wstring(L"ps_") + sm;
    const auto stereo = compile(kMipVs, vsP.c_str(), true), pixel = compile(kMipPs, psP.c_str(), true);
    // The doubled twin as the service makes it (twin_shaders: viewOutput, arrayIndex), its PS with and without the bias;
    // the focus-flag twin (split lists) with it.
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    o.arrayIndex = true;
    o.viewOutput = true;
    int vsIn = 0, vsOut = 0, psIn = 0, psOut = 0;
    dxil::signature_free_rows(stereo.data(), stereo.size(), vsIn, vsOut);
    dxil::signature_free_rows(pixel.data(), pixel.size(), psIn, psOut);
    o.viewRow = std::max(vsOut, psIn);
    const dxil::Result vs = dxil::rewrite(stereo.data(), stereo.size(), o);
    dxil::Options fo = o;
    fo.focusFromFlag = true;
    const dxil::Result vsFlag = dxil::rewrite(stereo.data(), stereo.size(), fo);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.linkedVs = vs.container.data();
    po.linkedVsSize = vs.container.size();
    po.mipBias = true;
    const dxil::Result ps = dxil::rewrite(pixel.data(), pixel.size(), po);
    po.mipBias = false;
    const dxil::Result plain = dxil::rewrite(pixel.data(), pixel.size(), po);
    out.biased = ps.mipBiased;
    if (vs.container.empty() || vsFlag.container.empty() || ps.container.empty() || plain.container.empty()) {
        out.why = vs.error + vsFlag.error + ps.error + plain.error;
        check(false, ("mip bias: the twin's shaders exist (" + out.why + ")").c_str());
        return out;
    }
    // Root: the game's constants, our rows, a table of two SRVs (t0, t1); a point sampler (one mip, by LOD rounded).
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {dxil::kRemapRegister, dxil::kRemapSpace, dxil::kRemapRows * 4};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &range};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_INPUT_ELEMENT_DESC el[1] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    const D3D12_INPUT_LAYOUT_DESC layout{el, 1};
    ComPtr<ID3D12PipelineState> twin, twinPlain, flagTwin;
    if (root) {
        twin = make_vi_pso(dev, root.Get(), vs.container, &ps.container, layout, 0, D3D12_VIEW_INSTANCING_FLAG_NONE, 1);
        twinPlain =
            make_vi_pso(dev, root.Get(), vs.container, &plain.container, layout, 0, D3D12_VIEW_INSTANCING_FLAG_NONE, 1);
        flagTwin = make_vi_pso(dev, root.Get(), vsFlag.container, &ps.container, layout, 0,
                               D3D12_VIEW_INSTANCING_FLAG_NONE, 1);
    }
    out.ran = true;
    out.made = root && twin && twinPlain && flagTwin;
    check(out.made, "mip bias: the root signature and the twins' pipelines are made");
    if (!out.made) return out;
    // The textures: the chain (R32_FLOAT 4x4, 3 mips, each one value) and the flat one (4x4, 1 mip), uploaded.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           4,
                           4,
                           1,
                           3,
                           DXGI_FORMAT_R32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_NONE};
    D3D12_RESOURCE_DESC fd = td;
    fd.MipLevels = 1;
    ComPtr<ID3D12Resource> chain, flat, upload;
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&chain));
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &fd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&flat));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[4];
    UINT rows[4];
    UINT64 total = 0;
    dev->GetCopyableFootprints(&td, 0, 3, 0, fp, rows, nullptr, &total);
    UINT64 flatTotal = 0;
    dev->GetCopyableFootprints(&fd, 0, 1, 0, &fp[3], &rows[3], nullptr, &flatTotal);
    fp[3].Offset = (total + 511) & ~511ull;
    const D3D12_RESOURCE_DESC ud{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 fp[3].Offset + flatTotal,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                 IID_PPV_ARGS(&upload));
    uint8_t* mapped = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    for (int s = 0; s < 4; ++s)
        for (UINT y = 0; y < fp[s].Footprint.Height; ++y)
            for (UINT x = 0; x < fp[s].Footprint.Width; ++x)
                std::memcpy(mapped + fp[s].Offset + y * fp[s].Footprint.RowPitch + x * 4, s < 3 ? &kMip[s] : &kFlat, 4);
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE at = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(chain.Get(), nullptr, at);
    at.ptr += step;
    dev->CreateShaderResourceView(flat.Get(), nullptr, at);
    g.allocator->Reset();
    g.list->Reset(g.allocator.Get(), nullptr);
    for (int s = 0; s < 4; ++s) {
        D3D12_TEXTURE_COPY_LOCATION dst{s < 3 ? chain.Get() : flat.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
            src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.SubresourceIndex = s < 3 ? s : 0;
        src.PlacedFootprint = fp[s];
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER tb[2] = {};
    tb[0].Transition = {chain.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    tb[1].Transition = {flat.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    g.list->ResourceBarrier(2, tb);
    g.run();
    const auto bind = [&](ID3D12GraphicsCommandList* l) {
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetGraphicsRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
    };
    // The remap rows (as doubling_checks'), row 6: x the focus flag, y the eyes' mip levels, z the focus views' (as
    // the service writes them: periphery_mip_rows).
    auto rows_of = [](float flag, float eyes, float focus, float (&r)[dxil::kRemapRows* 4]) {
        float full[mv::kRows * 4] = {kLeft.scale,  kLeft.scale,  kLeft.offset,  kLeft.offset,
                                     kRight.scale, kRight.scale, kRight.offset, kRight.offset};
        pixel_rows(full + 8, kLeft, 0, 0);
        pixel_rows(full + 16, kRight, kView, kView);
        mv::periphery_mip_rows(full, eyes, focus);
        full[24] = flag;
        full[27] = 1;  // (the focus views in slice 1)
        std::memcpy(r, full, sizeof(r));
    };
    // The eye squares in slice 0 and the focus squares in slice 1 (doubling_checks' copies); each pixel's four
    // channels against what it must read. `eye`, `focus`: the chain's mip the implicit-LOD reads take there.
    struct Rect {
        int x0, x1, y0, y1;
    };
    const Rect eyeRects[2] = {{4, 8, 8, 12}, {kView + 4, kView + 8, 8, 12}};
    const Rect focusRects[2] = {{4, 12, 4, 12}, {kView + 8, kView + 16, 0, 8}};
    auto wrong = [](const std::vector<float>& px, const Rect(&rects)[2], int mip, int& count) {
        int bad = 0;
        for (const Rect& r : rects)
            for (int y = r.y0; y < r.y1; ++y)
                for (int x = r.x0; x < r.x1; ++x) {
                    const float* c = &px[(y * kAtlasW + x) * 4];
                    const float want[4] = {kMip[mip], kFlat, kMip[0], 3.0f * kMip[mip]};
                    ++count;
                    bool ok = true;
                    for (int k = 0; k < 4; ++k) ok = ok && std::fabs(c[k] - want[k]) < 1e-4f;
                    if (!ok && bad++ < 2)
                        std::printf("     mip bias: (%d, %d) reads %.3f %.3f %.3f %.3f, wants %.3f %.3f %.3f %.3f\n", x,
                                    y, c[0], c[1], c[2], c[3], want[0], want[1], want[2], want[3]);
                }
        return bad;
    };
    float r[dxil::kRemapRows * 4];
    debug_errors(dev, "before the mip bias draws");
    // The doubled twin, eyes +1 mip level: the eyes read mip 1, the focus views mip 0 (their LOD -1, clamped).
    rows_of(0, 1.0f, 0, r);
    Atlas a = draw_atlas(g, root.Get(), twin.Get(), Submit::kDirect, -1, r, 2, false, 4, 0, nullptr, bind);
    out.eyeWrong = wrong(a.colour[0], eyeRects, 1, out.eyePx);
    out.focusWrong = wrong(a.colour[1], focusRects, 0, out.focusPx);
    // Control: the same twin with the bias 0 (the switch off): the eyes read mip 0, so the coarser-mip check fails.
    rows_of(0, 0.0f, 0, r);
    a = draw_atlas(g, root.Get(), twin.Get(), Submit::kDirect, -1, r, 2, false, 4, 0, nullptr, bind);
    int n = 0;
    out.ctrlEyeWrong = wrong(a.colour[0], eyeRects, 1, n);
    const int offEye = wrong(a.colour[0], eyeRects, 0, n);  // ... and reads what the game's shader reads
    // Control: the twin's pixel shader made without the bias, the rows asking for 1: the eyes stay at mip 0.
    rows_of(0, 1.0f, 0, r);
    a = draw_atlas(g, root.Get(), twinPlain.Get(), Submit::kDirect, -1, r, 2, false, 4, 0, nullptr, bind);
    out.plainEyeWrong = wrong(a.colour[0], eyeRects, 1, n);
    // A split list's eye call: the focus-flag twin with the flag-0 rows, the game's 2 instances: the eyes at mip 1.
    rows_of(0, 1.0f, 0, r);
    a = draw_atlas(g, root.Get(), flagTwin.Get(), Submit::kDirect, -1, r, 2, false, 2, 0, nullptr, bind);
    out.splitWrong = wrong(a.colour[0], eyeRects, 1, out.splitPx);
    out.errors = debug_errors(dev, "mip bias draws");
    out.pass = out.eyePx == 32 && out.focusPx == 128 && out.eyeWrong == 0 && out.focusWrong == 0 && offEye == 0 &&
               out.errors == 0;
    out.split = out.splitPx == 32 && out.splitWrong == 0;
    out.control = out.ctrlEyeWrong == 32 && out.plainEyeWrong == 32;
    return out;
}

// ---- focus quality's texture detail: the focus views drawn at half their size a level sharper (row 6.z -1) ----

// A 16x16 chain over the square's 4 eye pixels: LOD 2 in an eye, 1 in a focus view at 2x, 0 with 6.z at -1.
constexpr char kFocusMipPs[] = R"(
Texture2D chain : register(t0); SamplerState s : register(s0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target { return chain.Sample(s, uv).rrrr; }
)";
// Its per-eye pass: one eye's square, no viewport written (the per-eye twin adds its focus view).
constexpr char kFocusMipEyeVs[] = R"(
struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD; };
VOut main(float2 p : POSITION) { VOut o; o.pos = float4(p, 0.5, 1.0); o.uv = (p + 0.5) * 2.0; return o; }
)";
constexpr float kFocusMip[5] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f};  // mips 0-4 (16x16 .. 1x1)

struct FocusMipOutcome {
    bool ran = false, made = false;
    int stereoFocusPx = 0, stereoFocusWrong = 0, eyePx = 0, eyeWrong = 0, perEyePx = 0, perEyeWrong = 0;
    int ctrlStereoWrong = 0, ctrlPerEyeWrong = 0, biasedStereo = 0, biasedPerEye = 0, errors = 0;
    std::string why;
};

// The drawn pixels of a slice (cleared to -1) against the chain's mip `mip`: how many drawn, how many read another.
int focus_mip_wrong(const std::vector<float>& px, int mip, int& drawn) {
    int bad = 0;
    drawn = 0;
    for (size_t i = 0; i + 3 < px.size(); i += 4) {
        if (px[i] == -1.0f) continue;
        ++drawn;
        if (std::fabs(px[i] - kFocusMip[mip]) > 1e-4f && bad++ < 2)
            std::printf("     focus mip: pixel %zu reads %.3f, wants mip %d's %.3f\n", i / 4, px[i], mip,
                        kFocusMip[mip]);
    }
    return bad;
}

FocusMipOutcome focus_mip_checks(Gpu& g) {
    FocusMipOutcome out;
    ID3D12Device* dev = g.device.Get();
    const auto stereo = compile(kMipVs, L"vs_6_0", true), eyeVs = compile(kFocusMipEyeVs, L"vs_6_0", true),
               pixel = compile(kFocusMipPs, L"ps_6_0", true);
    // The stereo pair's focus-flag twin and the per-eye twin, as twin_shaders makes them, their PS with the bias.
    dxil::Options o;
    o.transform = dxil::Transform::kStereoToQuad;
    o.arrayIndex = true;
    o.viewOutput = true;
    int vsIn = 0, vsOut = 0, psIn = 0, psOut = 0;
    dxil::signature_free_rows(stereo.data(), stereo.size(), vsIn, vsOut);
    dxil::signature_free_rows(pixel.data(), pixel.size(), psIn, psOut);
    o.viewRow = std::max(vsOut, psIn);
    const dxil::Result vs = dxil::rewrite(stereo.data(), stereo.size(), o);
    dxil::Options fo = o;
    fo.focusFromFlag = true;
    const dxil::Result vsFlag = dxil::rewrite(stereo.data(), stereo.size(), fo);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.linkedVs = vs.container.data();
    po.linkedVsSize = vs.container.size();
    po.mipBias = true;
    const dxil::Result ps = dxil::rewrite(pixel.data(), pixel.size(), po);
    dxil::Options eo;
    eo.transform = dxil::Transform::kPerEyeToPair;
    eo.focusFromFlag = eo.arrayIndex = eo.viewOutput = true;
    dxil::signature_free_rows(eyeVs.data(), eyeVs.size(), vsIn, vsOut);
    eo.viewRow = std::max(vsOut, psIn);
    const dxil::Result vsEye = dxil::rewrite(eyeVs.data(), eyeVs.size(), eo);
    dxil::Options epo = eo;
    epo.transform = dxil::Transform::kPixelFocusToEye;
    epo.firstFocusViewport = 1;
    epo.linkedVs = vsEye.container.data();
    epo.linkedVsSize = vsEye.container.size();
    epo.mipBias = true;
    const dxil::Result psEye = dxil::rewrite(pixel.data(), pixel.size(), epo);
    out.biasedStereo = ps.mipBiased;
    out.biasedPerEye = psEye.mipBiased;
    if (vsFlag.container.empty() || ps.container.empty() || vsEye.container.empty() || psEye.container.empty()) {
        out.why = vsFlag.error + ps.error + vsEye.error + psEye.error;
        check(false, ("focus mip: the twins' shaders exist (" + out.why + ")").c_str());
        return out;
    }
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants = {dxil::kRemapRegister, dxil::kRemapSpace, dxil::kRemapRows * 4};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &range};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_INPUT_ELEMENT_DESC el[1] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    const D3D12_INPUT_LAYOUT_DESC layout{el, 1};
    ComPtr<ID3D12PipelineState> flagTwin, perEyeTwin;
    if (root) {
        flagTwin = make_vi_pso(dev, root.Get(), vsFlag.container, &ps.container, layout, 0,
                               D3D12_VIEW_INSTANCING_FLAG_NONE, 1);
        perEyeTwin = make_vi_pso(dev, root.Get(), vsEye.container, &psEye.container, layout, 0,
                                 D3D12_VIEW_INSTANCING_FLAG_NONE, 1);
    }
    out.ran = true;
    out.made = root && flagTwin && perEyeTwin;
    check(out.made, "focus mip: the root signature and the twins' pipelines are made");
    if (!out.made) return out;
    // The chain: R32_FLOAT 16x16, 5 mips, each one value, uploaded.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 16,
                                 16,
                                 1,
                                 5,
                                 DXGI_FORMAT_R32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> chain, upload;
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&chain));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[5];
    UINT64 total = 0;
    dev->GetCopyableFootprints(&td, 0, 5, 0, fp, nullptr, nullptr, &total);
    const D3D12_RESOURCE_DESC ud{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                 IID_PPV_ARGS(&upload));
    uint8_t* mapped = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    for (int s = 0; s < 5; ++s)
        for (UINT y = 0; y < fp[s].Footprint.Height; ++y)
            for (UINT x = 0; x < fp[s].Footprint.Width; ++x)
                std::memcpy(mapped + fp[s].Offset + y * fp[s].Footprint.RowPitch + x * 4, &kFocusMip[s], 4);
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    dev->CreateShaderResourceView(chain.Get(), nullptr, heap->GetCPUDescriptorHandleForHeapStart());
    g.allocator->Reset();
    g.list->Reset(g.allocator.Get(), nullptr);
    for (UINT s = 0; s < 5; ++s) {
        D3D12_TEXTURE_COPY_LOCATION dst{chain.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
            src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.SubresourceIndex = s;
        src.PlacedFootprint = fp[s];
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER tb{};
    tb.Transition = {chain.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    g.list->ResourceBarrier(1, &tb);
    g.run();
    const auto bind = [&](ID3D12GraphicsCommandList* l) {
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        l->SetGraphicsRootDescriptorTable(2, heap->GetGPUDescriptorHandleForHeapStart());
    };
    // The rows as the service writes them: the remap, 6.x the flag, 6.y the eyes' 0, 6.z the focus views' levels
    // (focus_mip_rows at 50%: focus_mip_levels 48x48 of 96x96, -1; the control: the eyes' old clamp, 0).
    const float levels = mv::focus_mip_levels(48, 48, 96, 96);
    auto rows_of = [](float flag, float focus, bool oldClamp, float (&r)[dxil::kRemapRows* 4]) {
        float full[mv::kRows * 4] = {kLeft.scale,  kLeft.scale,  kLeft.offset,  kLeft.offset,
                                     kRight.scale, kRight.scale, kRight.offset, kRight.offset};
        pixel_rows(full + 8, kLeft, 0, 0);
        pixel_rows(full + 16, kRight, kView, kView);
        mv::periphery_mip_rows(full, 0.0f, 0.0f);
        if (oldClamp)
            full[26] = mv::periphery_mip_clamp(focus);
        else
            mv::focus_mip_rows(full, focus);
        full[24] = flag;
        full[27] = 1;  // (the focus views in slice 1)
        std::memcpy(r, full, sizeof(r));
    };
    float r[dxil::kRemapRows * 4];
    debug_errors(dev, "before the focus mip draws");
    // The stereo pair's focus views by the focus-flag twin (flag 1): mip 0 where the game's shader reads mip 1.
    rows_of(1, levels, false, r);
    Atlas a = draw_atlas(g, root.Get(), flagTwin.Get(), Submit::kDirect, -1, r, 2, false, 2, 0, nullptr, bind);
    out.stereoFocusWrong = focus_mip_wrong(a.colour[1], 0, out.stereoFocusPx);
    // Its eyes (flag 0) with the same rows: mip 2, the game's.
    rows_of(0, levels, false, r);
    a = draw_atlas(g, root.Get(), flagTwin.Get(), Submit::kDirect, -1, r, 2, false, 2, 0, nullptr, bind);
    out.eyeWrong = focus_mip_wrong(a.colour[0], 2, out.eyePx);
    // A per-eye pass's focus view by its per-eye twin (flag 1, viewport 1, slice 1): mip 0.
    rows_of(1, levels, false, r);
    a = draw_atlas(g, root.Get(), perEyeTwin.Get(), Submit::kDirect, -1, r, 2, false, 1, 0, nullptr, bind);
    out.perEyeWrong = focus_mip_wrong(a.colour[1], 0, out.perEyePx);
    // Controls: the old 0..4 clamp on 6.z: the focus views read mip 1 (not sharper).
    int n = 0;
    rows_of(1, levels, true, r);
    a = draw_atlas(g, root.Get(), flagTwin.Get(), Submit::kDirect, -1, r, 2, false, 2, 0, nullptr, bind);
    out.ctrlStereoWrong = focus_mip_wrong(a.colour[1], 0, n);
    a = draw_atlas(g, root.Get(), perEyeTwin.Get(), Submit::kDirect, -1, r, 2, false, 1, 0, nullptr, bind);
    out.ctrlPerEyeWrong = focus_mip_wrong(a.colour[1], 0, n);
    out.errors = debug_errors(dev, "focus mip draws");
    return out;
}

// ---- a mask producer's eye-size read while the eyes are live: x the region's share (row 15.zw) ----

// ACE's deferredShadows: depth and normals read at the eye-atlas UV; the normals a texture of the eyes' (not remade for
// the focus views), drawn packed into the region while live (the atlas's coordinates x the share).
constexpr char kLiveProducerPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
Texture2D<float2> normalTex : register(t1);
SamplerState samPoint : register(s0);
float4 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float2 n = normalTex.SampleLevel(samPoint, uv, 0);
    const float4 ndc = float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1);
    const float4 w = mul(inverseViewProjection, ndc);
    const float3 world = w.xyz / w.w;
    return float4(n, (world.x < edge.x ? 1 : 0) + world.y * 1e-3, 1);
})";

constexpr char kLiveProducerVs[] = R"(
struct O { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    const float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.tc = p;
    return o;
})";

struct LiveProducerOutcome {
    bool ran = false, made = false;
    int px = 0, launchWrong = 0, liveWrong = 0, ctrlWrong = 0, errors = 0;
    float liveMost = 0;  // (the largest error of the live read, in the normals' units)
    std::string why;
};

LiveProducerOutcome live_producer_checks(Gpu& g) {
    LiveProducerOutcome out;
    ID3D12Device* dev = g.device.Get();
    const auto vs = compile(kLiveProducerVs, L"vs_6_5", true, L"main"),
               ps = compile(kLiveProducerPs, L"ps_6_5", true, L"main");
    dxil::Options o;
    o.transform = dxil::Transform::kPerEyeToPair;
    o.focusFromFlag = o.arrayIndex = o.viewOutput = true;
    const dxil::Result v = dxil::rewrite(vs.data(), vs.size(), o);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.firstFocusViewport = 1;
    po.linkedVs = v.container.data();
    po.linkedVsSize = v.container.size();
    po.maskProducer = true;
    const dxil::Result p = dxil::rewrite(ps.data(), ps.size(), po);
    const auto at = std::find(p.producerMapped.begin(), p.producerMapped.end(), 1u);  // (t1: the normals)
    if (v.container.empty() || p.container.empty() || !p.producer || at == p.producerMapped.end()) {
        out.why = v.error + p.error + " producer=" + std::to_string(p.producer ? 1 : 0) + " " + p.producerWhy + " " +
                  p.notes + " shape: " + dxil::producer_shape(dxil::disassemble(ps.data(), ps.size())).why;
        check(false, ("live producer: the twin's shaders exist (" + out.why + ")").c_str());
        return out;
    }
    const uint32_t normalsBit = 1u << static_cast<uint32_t>(at - p.producerMapped.begin());
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor = {0, 0};
    params[1].Descriptor = {dxil::kRemapRegister, dxil::kRemapSpace};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &range};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rd{3, params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    ComPtr<ID3D12PipelineState> pso;
    if (root) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.VS = {v.container.data(), v.container.size()};
        d.PS = {p.container.data(), p.container.size()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        d.SampleDesc.Count = 1;
        dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    }
    out.ran = true;
    out.made = root && pso;
    check(out.made, "live producer: the root signature and the twin's pipeline are made");
    if (!out.made) return out;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    const UINT W = kAtlasW, H = kView;  // (the eye atlas: both eyes; the textures read are its size)
    auto texture = [&](DXGI_FORMAT f, UINT slices, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES s,
                       const D3D12_CLEAR_VALUE* c) {
        const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    W, H,
                                     static_cast<UINT16>(slices),        1,    f, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
        ComPtr<ID3D12Resource> t;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, s, c, IID_PPV_ARGS(&t));
        return t;
    };
    auto buffer = [&](const D3D12_HEAP_PROPERTIES& h, UINT64 bytes, D3D12_RESOURCE_STATES s) {
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                     0,
                                     bytes,
                                     1,
                                     1,
                                     1,
                                     DXGI_FORMAT_UNKNOWN,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                     D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> b;
        dev->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &bd, s, nullptr, IID_PPV_ARGS(&b));
        return b;
    };
    // The normals: at the launch size each eye-atlas pixel its own centre ((x + .5) / W, (y + .5) / H); while live
    // (the share 1/2 each way) packed into the region: pixel (x, y) there the launch pixel at (x, y) / the share, 0
    // outside it (the region's outside clear).
    constexpr float kShare = 0.5f;
    auto normals = [&](bool packed) {
        std::vector<float> n(W * H * 2, 0.0f);
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                if (packed && (x >= W * kShare || y >= H * kShare)) continue;
                const float s = packed ? kShare : 1.0f;
                n[(y * W + x) * 2] = (x + 0.5f) / s / W;
                n[(y * W + x) * 2 + 1] = (y + 0.5f) / s / H;
            }
        return n;
    };
    ComPtr<ID3D12Resource> launchN = texture(DXGI_FORMAT_R32G32_FLOAT, 1, D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr),
                           liveN = texture(DXGI_FORMAT_R32G32_FLOAT, 1, D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr),
                           depth = texture(DXGI_FORMAT_R32_FLOAT, 1, D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr);
    const D3D12_CLEAR_VALUE cc{DXGI_FORMAT_R32G32B32A32_FLOAT, {-1, -1, -1, -1}};
    ComPtr<ID3D12Resource> colour = texture(DXGI_FORMAT_R32G32B32A32_FLOAT, 2, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, &cc);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpN{}, fpD{}, fpC{};
    const D3D12_RESOURCE_DESC nd = launchN->GetDesc(), dd = depth->GetDesc(), cd = colour->GetDesc();
    dev->GetCopyableFootprints(&nd, 0, 1, 0, &fpN, nullptr, nullptr, nullptr);
    dev->GetCopyableFootprints(&dd, 0, 1, 0, &fpD, nullptr, nullptr, nullptr);
    dev->GetCopyableFootprints(&cd, 1, 1, 0, &fpC, nullptr, nullptr, nullptr);
    const UINT64 nBytes = fpN.Footprint.RowPitch * H, dBytes = fpD.Footprint.RowPitch * H;
    ComPtr<ID3D12Resource> upload = buffer(up, 2 * nBytes + dBytes + 512, D3D12_RESOURCE_STATE_GENERIC_READ),
                           params0 = buffer(up, 256, D3D12_RESOURCE_STATE_GENERIC_READ),
                           rows = buffer(up, 256, D3D12_RESOURCE_STATE_GENERIC_READ),
                           readback = buffer(rb, fpC.Footprint.RowPitch * H, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* mapped = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    const std::vector<float> ln = normals(false), pn = normals(true);
    for (UINT y = 0; y < H; ++y) {
        std::memcpy(mapped + y * fpN.Footprint.RowPitch, &ln[y * W * 2], W * 8);
        std::memcpy(mapped + nBytes + y * fpN.Footprint.RowPitch, &pn[y * W * 2], W * 8);
        for (UINT x = 0; x < W; ++x) {
            const float half = 0.5f;
            std::memcpy(mapped + 2 * nBytes + y * fpD.Footprint.RowPitch + x * 4, &half, 4);
        }
    }
    upload->Unmap(0, nullptr);
    // The game's constants: the identity block, the left eye's half (uv = tc x (0.5, 1)), no edge.
    float game[24] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0.5f, 1, 0, 0, 0, 0, 0, 0};
    params0->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    std::memcpy(mapped, game, sizeof(game));
    params0->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap, rtvHeap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtvHeap));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = [&](UINT i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += i * step;
        return h;
    };
    // (slots 0, 1: depth and the launch normals; 2, 3: depth and the packed normals)
    dev->CreateShaderResourceView(depth.Get(), nullptr, cpu(0));
    dev->CreateShaderResourceView(launchN.Get(), nullptr, cpu(1));
    dev->CreateShaderResourceView(depth.Get(), nullptr, cpu(2));
    dev->CreateShaderResourceView(liveN.Get(), nullptr, cpu(3));
    D3D12_RENDER_TARGET_VIEW_DESC rv{DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
    rv.Texture2DArray = {0, 0, 2, 0};
    dev->CreateRenderTargetView(colour.Get(), &rv, rtvHeap->GetCPUDescriptorHandleForHeapStart());
    g.allocator->Reset();
    g.list->Reset(g.allocator.Get(), nullptr);
    ID3D12Resource* const into[3] = {launchN.Get(), liveN.Get(), depth.Get()};
    const UINT64 offsets[3] = {0, nBytes, 2 * nBytes};
    for (int i = 0; i < 3; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{into[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.SubresourceIndex = 0;
        src.PlacedFootprint = i == 2 ? fpD : fpN;
        src.PlacedFootprint.Offset = offsets[i];
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {into[i], 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        g.list->ResourceBarrier(1, &b);
    }
    g.run();
    // The twin's rows as the service writes a producer's (per_eye_rows, per_eye_producer_cbv): the focus view the
    // left eye's whole at its own size (scale 1), the flag, slice 1, the atlas size, the normals' bit (left at the
    // eye-atlas UV) and 15.zw = 1 - the share (0 at the launch size).
    auto draw = [&](float share, bool packed) {
        float r[dxil::kMaskRows * 4] = {};
        r[0] = r[1] = 1;    // (row 0: the focus view's transform, scale 1, offset 0)
        r[12] = r[13] = 1;  // (row 3.xy: the pixel map's inverse scale)
        r[15] = r[23] = 1;  // (3.w, 5.w: the store scale, slice 1)
        r[20] = r[21] = 1;  // (row 5.xy: the right eye's)
        r[24] = 1;          // (6.x: the focus view)
        r[27] = 1;          // (6.w: slice 1)
        r[28] = static_cast<float>(W), r[29] = static_cast<float>(H);
        std::memcpy(&r[31], &normalsBit, 4);
        r[dxil::kProducerLiveRow * 4 + 2] = 1.0f - share;
        r[dxil::kProducerLiveRow * 4 + 3] = 1.0f - share;
        rows->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
        std::memcpy(mapped, r, sizeof(r));
        rows->Unmap(0, nullptr);
        g.allocator->Reset();
        g.list->Reset(g.allocator.Get(), pso.Get());
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        const float clear[4] = {-1, -1, -1, -1};
        g.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        g.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        g.list->SetGraphicsRootSignature(root.Get());
        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        g.list->SetDescriptorHeaps(1, heaps);
        g.list->SetGraphicsRootConstantBufferView(0, params0->GetGPUVirtualAddress());
        g.list->SetGraphicsRootConstantBufferView(1, rows->GetGPUVirtualAddress());
        D3D12_GPU_DESCRIPTOR_HANDLE table = heap->GetGPUDescriptorHandleForHeapStart();
        table.ptr += (packed ? 2 : 0) * step;
        g.list->SetGraphicsRootDescriptorTable(2, table);
        const D3D12_VIEWPORT vps[2] = {{0, 0, static_cast<float>(kView), static_cast<float>(kView), 0, 1},
                                       {0, 0, static_cast<float>(kView), static_cast<float>(kView), 0, 1}};
        const D3D12_RECT sc[2] = {{0, 0, kView, kView}, {0, 0, kView, kView}};
        g.list->RSSetViewports(2, vps);
        g.list->RSSetScissorRects(2, sc);
        g.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g.list->DrawInstanced(3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        g.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = fpC;
        dst.PlacedFootprint.Offset = 0;
        src.SubresourceIndex = 1;
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        g.list->ResourceBarrier(1, &b);
        g.run();
        std::vector<float> px(kView * kView * 4);
        uint8_t* back = nullptr;
        readback->Map(0, nullptr, reinterpret_cast<void**>(&back));
        for (int y = 0; y < kView; ++y) std::memcpy(&px[y * kView * 4], back + y * fpC.Footprint.RowPitch, kView * 16);
        readback->Unmap(0, nullptr);
        return px;
    };
    // Against the launch size's reads: the focus pixel (x, y) reads the left eye's eye-atlas pixel (x, y) (the focus
    // view the eye's whole at its size). `tol`: exact at the launch size; one live texel live (the packed texture
    // holds a launch pixel only every 1 / share: the read can't be finer than what the cut pass drew).
    auto wrong = [&](const std::vector<float>& px, float tolX, float tolY, float* most) {
        int bad = 0;
        out.px = 0;
        for (int y = 0; y < kView; ++y)
            for (int x = 0; x < kView; ++x) {
                const float* c = &px[(y * kView + x) * 4];
                if (c[3] != 1.0f) continue;
                ++out.px;
                const float ex = std::fabs(c[0] - (x + 0.5f) / W), ey = std::fabs(c[1] - (y + 0.5f) / H);
                if (most) *most = std::max(*most, std::max(ex, ey));
                bad += ex > tolX || ey > tolY ? 1 : 0;
            }
        return bad;
    };
    const float tolX = 1.0f / (kShare * W) + 1e-6f, tolY = 1.0f / (kShare * H) + 1e-6f;
    out.launchWrong = wrong(draw(1.0f, false), 0, 0, nullptr);
    out.liveWrong = wrong(draw(kShare, true), tolX, tolY, &out.liveMost);
    out.ctrlWrong = wrong(draw(1.0f, true), tolX, tolY, nullptr);  // (control: the packed normals, 15.zw 0)
    out.errors = debug_errors(dev, "live producer draws");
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
    rows[27] = 1;  // row 6.w: the focus views in slice 1 (the service's)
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

// ---- eye equivalence: the eyes drawn by the game's pair and by its doubled twin, bit for bit ----
//
// One pair a child process (a shader fed made-up data may fault WARP: the pair is then counted, the run goes on). Its
// data is deterministic: each constant buffer's dwords the shaders load as integers (cbufferLoadLegacy.i32/i16/i64)
// small integers 0..15 (bindless indices stay in the 256 descriptors each unbounded table gets), every other dword a
// float in [-1.2, 1.2]; each texture 8x8 (arrays, cubes, 3D as declared), floats in [0, 1] or small integers by its
// element type; buffers small integers; vertex attributes floats, or small integers for integer elements. The game's
// pair draws 2 instances, the twin 4 (doubled); slice 0's colour and depth (ALWAYS, written) compared per eye.

// A call's arguments: "(a, b, c)" split at the top-level commas.
std::vector<std::string> split_args(const std::string& call) {
    std::vector<std::string> out;
    const size_t open = call.find('(');
    if (open == std::string::npos) return out;
    int depth = 0;
    size_t from = open + 1;
    for (size_t i = open + 1; i < call.size(); ++i) {
        const char c = call[i];
        if (c == '(' || c == '{' || c == '[' || c == '<') {
            ++depth;
        } else if (c == ')' || c == '}' || c == ']' || c == '>') {
            if (depth == 0) {
                out.push_back(call.substr(from, i - from));
                break;
            }
            --depth;
        } else if (c == ',' && depth == 0) {
            out.push_back(call.substr(from, i - from));
            from = i + 1;
        }
    }
    for (std::string& a : out) {
        a.erase(0, a.find_first_not_of(' '));
        a.erase(a.find_last_not_of(' ') + 1);
    }
    return out;
}

struct ResInfo {
    int cls = 0;  // 0 SRV, 1 UAV, 2 CBV, 3 sampler
    long long space = 0, lb = 0, size = 1;
    int kind = 0, comp = 0, samplerKind = 0;
    uint32_t stride = 0, cbBytes = 0;
    int rangeId = 0;
};

struct ShaderData {
    std::vector<ResInfo> res;
    std::map<std::pair<long long, long long>, std::vector<int>>
        intRows;                  // (space, lb) -> rows loaded as ints (-1: all)
    std::vector<int> targetComp;  // per SV_Target index: component type (0 none)
    // (space, lb, dword) -> the float constants a constant-buffer dword is compared with (fcmp oeq/une/ueq/one): a
    // mode switch, given one of its own values instead of a random float that takes none of its branches.
    std::map<std::tuple<long long, long long, long long>, std::vector<uint32_t>> enums;
};

// The eye corpus's made-up data (--eye-data N): 0 random floats (the default: about 7x the covered pixels of the others
// on ACE's corpus; pairs whose output that leaves undefined are told apart and still compared), 1 mode switches take one
// of their compared values, 2 constant floats near identity matrices, 3 both. Every Nth pair with --eye-sample N.
int g_eyeData = 0, g_eyeSample = 1;

// An LLVM float literal (decimal, or 0x + a double's 16 hex digits) as float bits; false when not a literal.

bool float_literal(const std::string& t, uint32_t& bits) {
    float f = 0;
    if (t.rfind("0x", 0) == 0 && t.size() == 18) {
        const uint64_t u = std::strtoull(t.c_str() + 2, nullptr, 16);
        double d;
        std::memcpy(&d, &u, 8);
        f = static_cast<float>(d);
    } else if (!t.empty() && (std::isdigit(static_cast<unsigned char>(t[0])) || t[0] == '-' || t[0] == '+')) {
        f = static_cast<float>(std::strtod(t.c_str(), nullptr));
    } else {
        return false;
    }
    std::memcpy(&bits, &f, 4);
    return true;
}

ShaderData shader_data(const std::string& ir) {
    ShaderData d;
    std::map<int, std::string> md;
    std::map<std::string, std::string> named;
    std::vector<std::string> body;
    size_t from = 0;
    while (from < ir.size()) {
        size_t to = ir.find('\n', from);
        if (to == std::string::npos) to = ir.size();
        const std::string l = ir.substr(from, to - from);
        from = to + 1;
        if (l.size() > 1 && l[0] == '!') {
            if (std::isdigit(static_cast<unsigned char>(l[1])))
                md[std::atoi(l.c_str() + 1)] = l;
            else
                named[l.substr(1, l.find(' ') - 1)] = l;
        } else {
            body.push_back(l);
        }
    }
    const auto ep = tuple_ops(named["dx.entryPoints"]);
    const auto entry = ep.empty() ? std::vector<std::string>{} : tuple_ops(md[ref(ep[0])]);
    if (entry.size() != 5) return d;
    if (const int res = ref(entry[3]); res >= 0) {
        const auto lists = tuple_ops(md[res]);
        for (size_t k = 0; k < lists.size() && k < 4; ++k) {
            if (ref(lists[k]) < 0) continue;
            int id = 0;
            for (const std::string& r : tuple_ops(md[ref(lists[k])])) {
                const auto t = tuple_ops(md[ref(r)]);
                if (t.size() < 6) continue;
                ResInfo ri;
                ri.cls = static_cast<int>(k);
                ri.rangeId = id++;
                ri.space = num(t[3]);
                ri.lb = num(t[4]);
                ri.size = num(t[5]);
                if (k < 2 && t.size() > 6) ri.kind = static_cast<int>(num(t[6]));
                if (k == 2 && t.size() > 6) ri.cbBytes = static_cast<uint32_t>(num(t[6]));
                if (k == 3 && t.size() > 6) ri.samplerKind = static_cast<int>(num(t[6]));
                const std::string& extra = t.back();
                if (ref(extra) >= 0) {
                    const auto x = tuple_ops(md[ref(extra)]);
                    for (size_t i = 0; i + 1 < x.size(); i += 2) {
                        if (num(x[i]) == 0) ri.comp = static_cast<int>(num(x[i + 1]));
                        if (num(x[i]) == 1) ri.stride = static_cast<uint32_t>(num(x[i + 1]));
                    }
                }
                d.res.push_back(ri);
            }
        }
    }
    if (const int sig = ref(entry[2]); sig >= 0) {  // SV_Target outputs (pixel shaders)
        const auto sigs = tuple_ops(md[sig]);
        if (sigs.size() > 1 && ref(sigs[1]) >= 0)
            for (const std::string& el : tuple_ops(md[ref(sigs[1])])) {
                const auto e = tuple_ops(md[ref(el)]);
                if (e.size() < 10 || num(e[3]) != 16) continue;
                for (const std::string& idx : tuple_ops(md[ref(e[4])])) {
                    const size_t i = static_cast<size_t>(num(idx));
                    if (d.targetComp.size() <= i) d.targetComp.resize(i + 1, 0);
                    d.targetComp[i] = static_cast<int>(num(e[2]));
                }
            }
    }
    // Constant buffer loads as integers: by handle (createHandle's range id, or createHandleFromBinding's binding).
    std::map<std::string, std::pair<long long, long long>> cbOf;  // handle value -> (space, lb)
    std::map<std::string, std::tuple<long long, long long, long long>> rowOf, dwordOf;  // load -> row, value -> dword
    auto cb_by_range = [&](long long rangeId) -> std::pair<long long, long long> {
        for (const ResInfo& r : d.res)
            if (r.cls == 2 && r.rangeId == rangeId) return {r.space, r.lb};
        return {-1, -1};
    };
    for (const std::string& l : body) {
        const size_t eq = l.find(" = ");
        const size_t pct = l.find('%');
        if (eq == std::string::npos || pct == std::string::npos || pct > eq) continue;
        const std::string lhs = l.substr(pct, eq - pct);
        size_t at;
        if ((at = l.find("@dx.op.createHandle(")) != std::string::npos) {
            const auto a = split_args(l.substr(at));
            if (a.size() >= 3 && num(a[1]) == 2) cbOf[lhs] = cb_by_range(num(a[2]));
        } else if ((at = l.find("@dx.op.createHandleFromBinding(")) != std::string::npos) {
            const size_t b = l.find("ResBind {", at);
            if (b != std::string::npos) {
                const auto f = split_args("(" + l.substr(b + 9, l.find('}', b) - b - 9) + ")");
                if (f.size() == 4 && num(f[3]) == 2) cbOf[lhs] = {num(f[2]), num(f[0])};
            }
        } else if ((at = l.find("@dx.op.annotateHandle(")) != std::string::npos) {
            const auto a = split_args(l.substr(at));
            if (a.size() >= 2) {
                const std::string h = a[1].substr(a[1].rfind(' ') + 1);
                if (cbOf.count(h)) cbOf[lhs] = cbOf[h];
            }
        } else if ((at = l.find("@dx.op.cbufferLoadLegacy.i")) != std::string::npos) {
            const auto a = split_args(l.substr(at));
            if (a.size() < 3) continue;
            const std::string h = a[1].substr(a[1].rfind(' ') + 1);
            const auto it = cbOf.find(h);
            if (it == cbOf.end()) continue;
            const std::string row = a[2].substr(a[2].rfind(' ') + 1);
            d.intRows[it->second].push_back(!row.empty() && row[0] == '%' ? -1 : std::atoi(row.c_str()));
        } else if ((at = l.find("@dx.op.cbufferLoadLegacy.f32(")) != std::string::npos) {
            const auto a = split_args(l.substr(at));
            if (a.size() < 3) continue;
            const auto it = cbOf.find(a[1].substr(a[1].rfind(' ') + 1));
            const std::string row = a[2].substr(a[2].rfind(' ') + 1);
            if (it != cbOf.end() && !row.empty() && row[0] != '%')
                rowOf[lhs] = {it->second.first, it->second.second, std::atoll(row.c_str())};
        } else if ((at = l.find(" = extractvalue %dx.types.CBufRet.f32 ")) != std::string::npos) {
            const auto a = split_args("(" + l.substr(at + 38) + ")");
            if (a.size() != 2) continue;
            const auto it = rowOf.find(a[0]);
            if (it != rowOf.end())
                dwordOf[lhs] = {std::get<0>(it->second), std::get<1>(it->second),
                                std::get<2>(it->second) * 4 + std::atoll(a[1].c_str())};
        } else if ((at = l.find(" = fcmp ")) != std::string::npos) {
            const size_t ty = l.find(" float ", at);
            if (ty == std::string::npos) continue;
            const std::string pred = l.substr(at + 8, ty - at - 8);
            const std::string kind = pred.substr(pred.rfind(' ') + 1);
            if (kind != "oeq" && kind != "une" && kind != "ueq" && kind != "one") continue;
            const auto a = split_args("(" + l.substr(ty + 7) + ")");
            if (a.size() != 2) continue;
            for (int k = 0; k < 2; ++k) {
                const auto it = dwordOf.find(a[k]);
                uint32_t bits = 0;
                if (it != dwordOf.end() && float_literal(a[1 - k], bits)) d.enums[it->second].push_back(bits);
            }
        }
    }
    return d;
}

uint32_t mix32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ (x >> 16);
}
float rnd_float(uint32_t seed, float lo, float hi) {
    return lo + (hi - lo) * static_cast<float>(mix32(seed) & 0xffffff) / 16777215.0f;
}

DXGI_FORMAT format_of_comp(int comp) {
    return comp == 5 || comp == 7   ? DXGI_FORMAT_R32G32B32A32_UINT
           : comp == 4 || comp == 6 ? DXGI_FORMAT_R32G32B32A32_SINT
                                    : DXGI_FORMAT_R32G32B32A32_FLOAT;
}
bool int_comp(int comp) {
    return comp >= 4 && comp <= 7;
}

// The pair's draw: fresh resources each run (UAV writes of one never seen by the other).
struct EyeRun {
    std::vector<std::vector<float>> colour;  // per target: slice 0, RGBA32 bits (compared bitwise)
    std::vector<float> depth;
    bool ok = false;
    std::string why;
};

constexpr UINT kEyeW = 128, kEyeH = 64;

// `pad`: the view heap's slots past the tables hold views of a 1x1 texture of this value (an index past a table's
// descriptors, e.g. a bindless index made from a float, reads it): two runs with different pads tell a pair whose
// picture depends on such reads.
EyeRun eye_draw(ID3D12Device* dev, ID3D12CommandQueue* queue, const std::vector<uint8_t>& vs,
                const std::vector<uint8_t>& ps, UINT instances, uint32_t seed, float pad = 0.5f) {
    EyeRun out;
    const std::string vsIr = dxil::disassemble(vs.data(), vs.size()), psIr = dxil::disassemble(ps.data(), ps.size());
    const VsBinding bv = vs_binding(vsIr);
    const ShaderData dv = shader_data(vsIr), dp = shader_data(psIr);
    if (!bv.ok) {
        out.why = "vs binding: " + bv.why;
        return out;
    }
    // The ranges of both shaders, one each (by class, space, lower bound).
    std::vector<ResInfo> res;
    std::map<std::pair<long long, long long>, std::vector<int>> intRows = dv.intRows;
    for (const auto& [k, v] : dp.intRows) intRows[k].insert(intRows[k].end(), v.begin(), v.end());
    std::map<std::tuple<long long, long long, long long>, std::vector<uint32_t>> enums = dv.enums;
    for (const auto& [k, v] : dp.enums) enums[k].insert(enums[k].end(), v.begin(), v.end());
    for (const ShaderData* sd : {&dv, &dp})
        for (const ResInfo& r : sd->res)
            if (std::none_of(res.begin(), res.end(),
                             [&](const ResInfo& h) { return h.cls == r.cls && h.space == r.space && h.lb == r.lb; }))
                res.push_back(r);
    std::sort(res.begin(), res.end(), [](const ResInfo& a, const ResInfo& b) {
        return std::tie(a.cls, a.space, a.lb) < std::tie(b.cls, b.space, b.lb);
    });
    constexpr UINT kUnbounded = 256;
    auto count_of = [&](const ResInfo& r) { return r.size < 0 || r.size > 1024 ? kUnbounded : UINT(r.size); };
    std::vector<D3D12_DESCRIPTOR_RANGE1> ranges(res.size());
    std::vector<D3D12_ROOT_PARAMETER1> params(res.size());
    UINT viewSlots = 0, samplerSlots = 0;
    std::vector<UINT> slotOf(res.size());
    const D3D12_DESCRIPTOR_RANGE_TYPE types[4] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                                                  D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER};
    for (size_t i = 0; i < res.size(); ++i) {
        const ResInfo& r = res[i];
        ranges[i] = {types[r.cls],
                     r.size < 0 ? UINT_MAX : static_cast<UINT>(r.size),
                     static_cast<UINT>(r.lb),
                     static_cast<UINT>(r.space),
                     D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,
                     0};
        if (r.cls != 3) ranges[i].Flags |= D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1, &ranges[i]};
        UINT& slots = r.cls == 3 ? samplerSlots : viewSlots;
        slotOf[i] = slots;
        slots += count_of(r);
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rdesc{D3D_ROOT_SIGNATURE_VERSION_1_1};
    rdesc.Desc_1_1 = {static_cast<UINT>(params.size()), params.data(), 0, nullptr,
                      D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeVersionedRootSignature(&rdesc, &blob, &error)) ||
        FAILED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
        out.why = "root signature";
        return out;
    }
    // Targets: as many as the PS writes (its component types), 2 slices; depth D32, 2 slices.
    const size_t nRt = std::max<size_t>(1, dp.targetComp.size());
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = {vs.data(), vs.size()};
    pd.PS = {ps.data(), ps.size()};
    for (auto& b : pd.BlendState.RenderTarget) b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pd.InputLayout = {bv.layout.data(), static_cast<UINT>(bv.layout.size())};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = static_cast<UINT>(nRt);
    std::vector<DXGI_FORMAT> rtFormats(nRt);
    for (size_t i = 0; i < nRt; ++i)
        pd.RTVFormats[i] = rtFormats[i] = format_of_comp(i < dp.targetComp.size() ? dp.targetComp[i] : 9);
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (const HRESULT hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)); FAILED(hr)) {
        char t[48];
        std::snprintf(t, sizeof(t), "pipeline 0x%08lx", static_cast<unsigned long>(hr));
        out.why = t;
        return out;
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};
    std::vector<ComPtr<ID3D12Resource>> keep;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
    auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        const D3D12_HEAP_PROPERTIES hp{type};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0,    size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  flags};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&r));
        keep.push_back(r);
        return r.Get();
    };
    // Every subresource of `r` (made in COPY_DEST) filled from `fill(word index)`.
    auto upload = [&](ID3D12Resource* r, const std::function<uint32_t(uint32_t)>& fill) {
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            ID3D12Resource* u =
                buffer(D3D12_HEAP_TYPE_UPLOAD, rd.Width, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            uint32_t* p = nullptr;
            u->Map(0, nullptr, reinterpret_cast<void**>(&p));
            for (uint32_t i = 0; i < rd.Width / 4; ++i) p[i] = fill(i);
            u->Unmap(0, nullptr);
            list->CopyBufferRegion(r, 0, u, 0, rd.Width);
            return;
        }
        const UINT subs =
            rd.MipLevels * (rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : rd.DepthOrArraySize);
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subs);
        std::vector<UINT> rowsN(subs);
        std::vector<UINT64> rowBytes(subs);
        UINT64 total = 0;
        dev->GetCopyableFootprints(&rd, 0, subs, 0, fp.data(), rowsN.data(), rowBytes.data(), &total);
        ID3D12Resource* u =
            buffer(D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* p = nullptr;
        u->Map(0, nullptr, reinterpret_cast<void**>(&p));
        uint32_t w = 0;
        for (UINT s2 = 0; s2 < subs; ++s2)
            for (UINT z = 0; z < fp[s2].Footprint.Depth; ++z)
                for (UINT y = 0; y < rowsN[s2]; ++y) {
                    auto* row = reinterpret_cast<uint32_t*>(p + fp[s2].Offset +
                                                            (UINT64(z) * rowsN[s2] + y) * fp[s2].Footprint.RowPitch);
                    for (UINT x = 0; x < rowBytes[s2] / 4; ++x) row[x] = fill(w++);
                }
        u->Unmap(0, nullptr);
        for (UINT s2 = 0; s2 < subs; ++s2) {
            D3D12_TEXTURE_COPY_LOCATION dst{r, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                src{u, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.SubresourceIndex = s2;
            src.PlacedFootprint = fp[s2];
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
    };
    constexpr UINT kPad = 65536;
    const D3D12_DESCRIPTOR_HEAP_DESC hv{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, viewSlots + kPad,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    const D3D12_DESCRIPTOR_HEAP_DESC hs{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, std::max<UINT>(1, samplerSlots),
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> views, samplers;
    dev->CreateDescriptorHeap(&hv, IID_PPV_ARGS(&views));
    dev->CreateDescriptorHeap(&hs, IID_PPV_ARGS(&samplers));
    const UINT vStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               sStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    std::vector<D3D12_RESOURCE_BARRIER> bars;  // (after the uploads: each into the state its view reads it in)
    auto ready = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        bars.push_back(b);
    };
    std::vector<ComPtr<ID3D12DescriptorHeap>> msHeaps;
    {  // the pad: one view made in a CPU heap, copied over every slot past the tables
        const D3D12_RESOURCE_DESC pd1{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                      0,
                                      1,
                                      1,
                                      1,
                                      1,
                                      DXGI_FORMAT_R32G32B32A32_FLOAT,
                                      {1, 0},
                                      D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> padTex;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pd1, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                     IID_PPV_ARGS(&padTex));
        keep.push_back(padTex);
        uint32_t bits;
        std::memcpy(&bits, &pad, 4);
        upload(padTex.Get(), [&](uint32_t) { return bits; });
        ready(padTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        ComPtr<ID3D12DescriptorHeap> cpu;
        const D3D12_DESCRIPTOR_HEAP_DESC cd1{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1024};
        dev->CreateDescriptorHeap(&cd1, IID_PPV_ARGS(&cpu));
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        for (UINT k = 0; k < 1024; ++k) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = cpu->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(k) * vStep;
            dev->CreateShaderResourceView(padTex.Get(), &v, h);
        }
        for (UINT at = 0; at < kPad; at += 1024) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = views->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(viewSlots + at) * vStep;
            dev->CopyDescriptorsSimple(1024, h, cpu->GetCPUDescriptorHandleForHeapStart(),
                                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    }
    for (size_t i = 0; i < res.size(); ++i) {
        const ResInfo& r = res[i];
        for (UINT k = 0; k < count_of(r); ++k) {
            const uint32_t base = mix32(seed ^ (static_cast<uint32_t>(i) * 7919u) ^ (k * 104729u));
            if (r.cls == 3) {
                D3D12_SAMPLER_DESC sd{};
                sd.Filter =
                    r.samplerKind == 1 ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
                sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
                sd.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
                sd.MaxLOD = D3D12_FLOAT32_MAX;
                D3D12_CPU_DESCRIPTOR_HANDLE h = samplers->GetCPUDescriptorHandleForHeapStart();
                h.ptr += static_cast<SIZE_T>(slotOf[i] + k) * sStep;
                dev->CreateSampler(&sd, h);
                continue;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE h = views->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<SIZE_T>(slotOf[i] + k) * vStep;
            if (r.cls == 2) {  // a constant buffer: 64 KB, its integer rows small, mode switches one of their
                               // values, the rest floats near an identity matrix (draws land on screen)
                const auto rowsIt = intRows.find({r.space, r.lb});
                const bool allInt = rowsIt != intRows.end() &&
                                    std::find(rowsIt->second.begin(), rowsIt->second.end(), -1) != rowsIt->second.end();
                ID3D12Resource* cb =
                    buffer(D3D12_HEAP_TYPE_DEFAULT, 65536, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
                upload(cb, [&](uint32_t w) {
                    const int row = static_cast<int>(w / 4);
                    const bool asInt =
                        allInt || (rowsIt != intRows.end() && std::find(rowsIt->second.begin(), rowsIt->second.end(),
                                                                        row) != rowsIt->second.end());
                    if (const auto e = enums.find({r.space, r.lb, w}); (g_eyeData & 1) && e != enums.end())
                        return e->second[mix32(base + w) % e->second.size()];
                    if (asInt) return mix32(base + w) & 15u;
                    // Each 16 dwords a 4x4 near the identity (row or column major alike): positions keep their
                    // place through the game's matrices instead of being thrown off screen.
                    const float f = (g_eyeData & 2)
                                        ? ((w % 16) % 5 == 0 ? 1.0f : 0.0f) + rnd_float(base + w, -0.1f, 0.1f)
                                        : rnd_float(base + w, -1.2f, 1.2f);
                    uint32_t b;
                    std::memcpy(&b, &f, 4);
                    return b;
                });
                ready(cb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
                const D3D12_CONSTANT_BUFFER_VIEW_DESC cv{cb->GetGPUVirtualAddress(), 65536};
                dev->CreateConstantBufferView(&cv, h);
                continue;
            }
            const bool uav = r.cls == 1;
            const DXGI_FORMAT f = format_of_comp(r.comp);
            const bool ints = int_comp(r.comp);
            auto texel = [&](uint32_t w) -> uint32_t {
                if (ints) return mix32(base + w) & 15u;
                const float v = rnd_float(base + w, 0.0f, 1.0f);
                uint32_t b;
                std::memcpy(&b, &v, 4);
                return b;
            };
            const D3D12_RESOURCE_FLAGS flags =
                uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
            const D3D12_RESOURCE_STATES state =
                uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
            if (r.kind >= 10 && r.kind <= 12) {  // typed, raw, structured buffers
                ID3D12Resource* b = buffer(D3D12_HEAP_TYPE_DEFAULT, 65536, flags, D3D12_RESOURCE_STATE_COPY_DEST);
                upload(b, [&](uint32_t w) { return r.kind == 10 ? texel(w) : (mix32(base + w) & 15u); });
                ready(b, D3D12_RESOURCE_STATE_COPY_DEST, state);
                const uint32_t stride = r.kind == 12 ? (r.stride ? r.stride : 16) : r.kind == 11 ? 4 : 16;
                if (uav) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
                    u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    u.Format = r.kind == 10 ? f : r.kind == 11 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
                    u.Buffer = {0, 65536 / stride, r.kind == 12 ? stride : 0, 0,
                                r.kind == 11 ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE};
                    dev->CreateUnorderedAccessView(b, nullptr, &u, h);
                } else {
                    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                    v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    v.Format = r.kind == 10 ? f : r.kind == 11 ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
                    v.Buffer = {0, 65536 / stride, r.kind == 12 ? stride : 0,
                                r.kind == 11 ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE};
                    dev->CreateShaderResourceView(b, &v, h);
                }
                continue;
            }
            // Textures: 1D (1, 6), 2D (2, 7), 2D MS (3, 8: cleared, not uploaded), 3D (4), cubes (5, 9).
            D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0,    8, 8, 1, 1, f, {1, 0},
                                   D3D12_TEXTURE_LAYOUT_UNKNOWN,       flags};
            if (r.kind == 1 || r.kind == 6) td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D, td.Height = 1;
            if (r.kind == 4) td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D, td.DepthOrArraySize = 4;
            if (r.kind == 6 || r.kind == 7) td.DepthOrArraySize = 2;
            if (r.kind == 5) td.DepthOrArraySize = 6;
            if (r.kind == 9) td.DepthOrArraySize = 12;
            const bool ms = r.kind == 3 || r.kind == 8;
            if (ms) {
                if (uav) continue;
                td.SampleDesc = {4, 0};
                td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                td.DepthOrArraySize = r.kind == 8 ? 2 : 1;
            }
            const D3D12_CLEAR_VALUE cv{f, {0.25f, 0.5f, 0.75f, 1.0f}};
            ComPtr<ID3D12Resource> made;
            if (FAILED(dev->CreateCommittedResource(
                    &def, D3D12_HEAP_FLAG_NONE, &td,
                    ms ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_COPY_DEST, ms ? &cv : nullptr,
                    IID_PPV_ARGS(&made))))
                continue;
            keep.push_back(made);
            if (ms) {
                ComPtr<ID3D12DescriptorHeap> rh;
                const D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rh));
                dev->CreateRenderTargetView(made.Get(), nullptr, rh->GetCPUDescriptorHandleForHeapStart());
                list->ClearRenderTargetView(rh->GetCPUDescriptorHandleForHeapStart(), cv.Color, 0, nullptr);
                msHeaps.push_back(rh);
                ready(made.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            } else {
                upload(made.Get(), texel);
                ready(made.Get(), D3D12_RESOURCE_STATE_COPY_DEST, state);
            }
            if (uav) {
                D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
                u.Format = f;
                u.ViewDimension = r.kind == 1   ? D3D12_UAV_DIMENSION_TEXTURE1D
                                  : r.kind == 6 ? D3D12_UAV_DIMENSION_TEXTURE1DARRAY
                                  : r.kind == 4 ? D3D12_UAV_DIMENSION_TEXTURE3D
                                  : r.kind == 2 ? D3D12_UAV_DIMENSION_TEXTURE2D
                                                : D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                if (u.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
                    u.Texture2DArray.ArraySize = td.DepthOrArraySize;
                if (u.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY) u.Texture1DArray.ArraySize = 2;
                if (u.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D) u.Texture3D.WSize = 4;
                dev->CreateUnorderedAccessView(made.Get(), nullptr, &u, h);
            } else {
                D3D12_SHADER_RESOURCE_VIEW_DESC v{};
                v.Format = f;
                v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                switch (r.kind) {
                    case 1:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
                        v.Texture1D.MipLevels = 1;
                        break;
                    case 6:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
                        v.Texture1DArray = {0, 1, 0, 2, 0};
                        break;
                    case 3:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
                        break;
                    case 8:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
                        v.Texture2DMSArray = {0, 2};
                        break;
                    case 4:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                        v.Texture3D.MipLevels = 1;
                        break;
                    case 5:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                        v.TextureCube.MipLevels = 1;
                        break;
                    case 9:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
                        v.TextureCubeArray = {0, 1, 0, 2, 0};
                        break;
                    case 7:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                        v.Texture2DArray = {0, 1, 0, 2, 0, 0};
                        break;
                    default:
                        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        v.Texture2D.MipLevels = 1;
                        break;
                }
                dev->CreateShaderResourceView(made.Get(), &v, h);
            }
        }
    }
    // Targets and depth.
    std::vector<ComPtr<ID3D12Resource>> rts(nRt);
    ComPtr<ID3D12Resource> ds;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, static_cast<UINT>(nRt)};
    dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtvHeap));
    rhd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    dev->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&dsvHeap));
    const UINT rtvStep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> rtvs(nRt);
    for (size_t i = 0; i < nRt; ++i) {
        const D3D12_RESOURCE_DESC cd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                     0,
                                     kEyeW,
                                     kEyeH,
                                     2,
                                     1,
                                     rtFormats[i],
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                     IID_PPV_ARGS(&rts[i]));
        rtvs[i] = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtvs[i].ptr += i * rtvStep;
        D3D12_RENDER_TARGET_VIEW_DESC rv{rtFormats[i], D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
        rv.Texture2DArray = {0, 0, 2, 0};
        dev->CreateRenderTargetView(rts[i].Get(), &rv, rtvs[i]);
    }
    const D3D12_RESOURCE_DESC dd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 kEyeW,
                                 kEyeH,
                                 2,
                                 1,
                                 DXGI_FORMAT_D32_FLOAT,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D32_FLOAT};
    dc.DepthStencil = {1.0f, 0};
    dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                 IID_PPV_ARGS(&ds));
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC dv2{DXGI_FORMAT_D32_FLOAT, D3D12_DSV_DIMENSION_TEXTURE2DARRAY};
    dv2.Texture2DArray = {0, 0, 2};
    dev->CreateDepthStencilView(ds.Get(), &dv2, dsv);
    // The vertex buffer: 6 vertices (two triangles), floats, or small integers for integer elements.
    UINT stride = 0;
    std::vector<std::pair<UINT, bool>> elems;  // (bytes, integer)
    for (const D3D12_INPUT_ELEMENT_DESC& e : bv.layout) {
        const UINT bytes = e.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 16u;
        elems.push_back(
            {bytes, e.Format == DXGI_FORMAT_R32G32B32A32_UINT || e.Format == DXGI_FORMAT_R32G32B32A32_SINT});
        stride += bytes;
    }
    ID3D12Resource* vb = nullptr;
    if (stride) {
        vb = buffer(D3D12_HEAP_TYPE_UPLOAD, std::max<UINT>(stride * 6, 256), D3D12_RESOURCE_FLAG_NONE,
                    D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* p = nullptr;
        vb->Map(0, nullptr, reinterpret_cast<void**>(&p));
        uint32_t w = 0;
        for (UINT v = 0; v < 6; ++v) {
            UINT at = v * stride;
            for (const auto& [bytes, ints] : elems) {
                const UINT n = 4;  // (4 components: half or full)
                for (UINT c = 0; c < n; ++c, ++w) {
                    if (bytes == 8) {  // (half floats: 0.5 .. 1)
                        const uint16_t hf = static_cast<uint16_t>(0x3800 + (mix32(seed * 31 + w) & 0x3ff));
                        std::memcpy(p + at + c * 2, &hf, 2);
                    } else if (ints) {
                        const uint32_t x = mix32(seed * 31 + w) & 15u;
                        std::memcpy(p + at + c * 4, &x, 4);
                    } else {
                        const float fl = rnd_float(seed * 31 + w, -1.2f, 1.2f);
                        std::memcpy(p + at + c * 4, &fl, 4);
                    }
                }
                at += bytes;
            }
        }
        vb->Unmap(0, nullptr);
    }
    if (!bars.empty()) list->ResourceBarrier(static_cast<UINT>(bars.size()), bars.data());
    const float zero[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < nRt; ++i) list->ClearRenderTargetView(rtvs[i], zero, 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    list->OMSetRenderTargets(static_cast<UINT>(nRt), rtvs.data(), FALSE, &dsv);
    ID3D12DescriptorHeap* heaps[2] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetPipelineState(pso.Get());
    list->SetGraphicsRootSignature(root.Get());
    for (size_t i = 0; i < res.size(); ++i) {
        D3D12_GPU_DESCRIPTOR_HANDLE gh = (res[i].cls == 3 ? samplers : views)->GetGPUDescriptorHandleForHeapStart();
        gh.ptr += static_cast<UINT64>(slotOf[i]) * (res[i].cls == 3 ? sStep : vStep);
        list->SetGraphicsRootDescriptorTable(static_cast<UINT>(i), gh);
    }
    D3D12_VIEWPORT vps[4];
    D3D12_RECT scs[4];
    for (int i = 0; i < 4; ++i) {  // the eyes side by side; the focus views (2, 3) at their eye's place in slice 1
        const float x = (i & 1) ? kEyeW / 2.0f : 0.0f;
        vps[i] = {x, 0, kEyeW / 2.0f, float(kEyeH), 0, 1};
        scs[i] = {LONG(x), 0, LONG(x) + LONG(kEyeW / 2), LONG(kEyeH)};
    }
    list->RSSetViewports(4, vps);
    list->RSSetScissorRects(4, scs);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (vb) {
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), stride * 6, stride};
        list->IASetVertexBuffers(0, 1, &vbv);
    }
    list->DrawInstanced(6, instances, 0, 0);
    // Slice 0 of every target and of the depth, read back.
    std::vector<D3D12_RESOURCE_BARRIER> back;
    for (size_t i = 0; i <= nRt; ++i) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {i < nRt ? rts[i].Get() : ds.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        i < nRt ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        D3D12_RESOURCE_STATE_COPY_SOURCE};
        back.push_back(b);
    }
    list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
    const UINT pitch = kEyeW * 16;  // (2048: 256-aligned)
    ID3D12Resource* rbBuf = buffer(D3D12_HEAP_TYPE_READBACK, UINT64(pitch) * kEyeH * (nRt + 1),
                                   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    for (size_t i = 0; i <= nRt; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{rbBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            src{i < nRt ? rts[i].Get() : ds.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst.PlacedFootprint = {UINT64(pitch) * kEyeH * i,
                               {i < nRt ? rtFormats[i] : DXGI_FORMAT_D32_FLOAT, kEyeW, kEyeH, 1, pitch}};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (FAILED(list->Close())) {
        out.why = "list";
        return out;
    }
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    queue->Signal(fence.Get(), 1);
    const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, e);
    const bool finished = WaitForSingleObject(e, 20000) == WAIT_OBJECT_0;
    CloseHandle(e);
    if (!finished || dev->GetDeviceRemovedReason() != S_OK) {
        out.why = finished ? "device removed" : "the GPU didn't finish";
        return out;
    }
    uint8_t* p = nullptr;
    rbBuf->Map(0, nullptr, reinterpret_cast<void**>(&p));
    out.colour.resize(nRt);
    for (size_t i = 0; i < nRt; ++i) {
        out.colour[i].resize(kEyeW * kEyeH * 4);
        for (UINT y = 0; y < kEyeH; ++y)
            std::memcpy(&out.colour[i][y * kEyeW * 4], p + UINT64(pitch) * kEyeH * i + y * pitch, kEyeW * 16);
    }
    out.depth.resize(kEyeW * kEyeH);
    for (UINT y = 0; y < kEyeH; ++y)
        std::memcpy(&out.depth[y * kEyeW], p + UINT64(pitch) * kEyeH * nRt + y * pitch, kEyeW * 4);
    rbBuf->Unmap(0, nullptr);
    out.ok = true;
    return out;
}

std::vector<uint8_t> read_bytes(const std::filesystem::path& path) {
    std::vector<uint8_t> b;
    if (FILE* f = nullptr; _wfopen_s(&f, path.c_str(), L"rb") == 0 && f) {
        std::fseek(f, 0, SEEK_END);
        b.resize(static_cast<size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        b.resize(std::fread(b.data(), 1, b.size(), f));
        std::fclose(f);
    }
    return b;
}

// A disassembly assembled again and signed by dxil.dll's validator (both from dxc_load's folder). Empty: refused.
std::vector<uint8_t> assemble_signed(const std::string& ir, std::string& why) {
    const std::wstring folder = dxil::dxc_load().folder;
    const HMODULE c = LoadLibraryW((folder + L"\\dxcompiler.dll").c_str()),
                  v = LoadLibraryW((folder + L"\\dxil.dll").c_str());
    const auto cc = c ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(c, "DxcCreateInstance")) : nullptr;
    const auto vc = v ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(v, "DxcCreateInstance")) : nullptr;
    ComPtr<IDxcLibrary> lib;
    ComPtr<IDxcAssembler> as;
    ComPtr<IDxcValidator> val;
    ComPtr<IDxcBlobEncoding> text;
    ComPtr<IDxcOperationResult> res, checked;
    ComPtr<IDxcBlob> out;
    HRESULT status = E_FAIL;
    if (!cc || !vc || FAILED(cc(CLSID_DxcLibrary, IID_PPV_ARGS(&lib))) ||
        FAILED(cc(CLSID_DxcAssembler, IID_PPV_ARGS(&as))) || FAILED(vc(CLSID_DxcValidator, IID_PPV_ARGS(&val))) ||
        FAILED(lib->CreateBlobWithEncodingFromPinned(ir.data(), static_cast<UINT32>(ir.size()), DXC_CP_UTF8, &text)) ||
        FAILED(as->AssembleToContainer(text.Get(), &res)) || FAILED(res->GetStatus(&status)) || FAILED(status) ||
        FAILED(res->GetResult(&out)) || !out) {
        why = "assembling";
        return {};
    }
    std::vector<uint8_t> b(static_cast<const uint8_t*>(out->GetBufferPointer()),
                           static_cast<const uint8_t*>(out->GetBufferPointer()) + out->GetBufferSize());
    ComPtr<IDxcBlobEncoding> blob;
    lib->CreateBlobWithEncodingFromPinned(b.data(), static_cast<UINT32>(b.size()), 0, &blob);
    if (FAILED(val->Validate(blob.Get(), DxcValidatorFlags_InPlaceEdit, &checked)) ||
        FAILED(checked->GetStatus(&status)) || FAILED(status)) {
        why = "validation";
        return {};
    }
    return b;  // (signed in place)
}

// The shader with every phi's undef incoming value made a constant: a legal choice for undef, so where the original's
// output doesn't depend on an undefined value the two draw the same; where it does, they don't (register allocation
// decides the original's). `had`: the shader has such phis (else the shader itself is returned).
std::vector<uint8_t> undef_defined(const std::vector<uint8_t>& shader, bool& had, std::string& why) {
    const std::string ir = dxil::disassemble(shader.data(), shader.size());
    std::string out;
    had = false;
    size_t from = 0;
    while (from < ir.size()) {
        size_t to = ir.find('\n', from);
        if (to == std::string::npos) to = ir.size();
        std::string l = ir.substr(from, to - from);
        from = to + 1;
        const size_t phi = l.find(" = phi ");
        if (phi != std::string::npos && l.find("undef") != std::string::npos) {
            const std::string ty = l.substr(phi + 7, l.find(' ', phi + 7) - phi - 7);
            const char* k = ty == "float" || ty == "double"             ? "-7.777000e+03"
                            : ty == "i32" || ty == "i16" || ty == "i64" ? "7777"
                            : ty == "i1"                                ? "true"
                                                                        : nullptr;
            if (k) {
                for (size_t at; (at = l.find("[ undef,")) != std::string::npos;) l.replace(at + 2, 5, k);
                had = true;
            }
        }
        out += l;
        out += '\n';
    }
    if (!had) return shader;
    return assemble_signed(out, why);
}

// One pair (a child process): its game draw (2 instances), its twin's (4) and the control (the twin, 2), compared.
// Prints one EYEPAIR line.
int eye_pair(const char* vsPath, const char* psPath) {
    const auto vs = read_bytes(vsPath), ps = read_bytes(psPath);
    if (!dxil::dxc_load().compiler) return std::printf("EYEPAIR err=no-dxc\n"), 1;
    const mv::TwinShaders t = mv::twin_shaders({vs.data(), vs.size()}, {ps.data(), ps.size()}, 999, 0, L"");
    if (!t.why.empty()) return std::printf("EYEPAIR err=twin-refused %s\n", first_line(t.why).c_str()), 1;
    Gpu g;
    if (!g.make()) return std::printf("EYEPAIR err=no-device\n"), 1;
    const std::vector<uint8_t>& tps = t.ps.empty() ? ps : t.ps;
    const uint32_t seed = 0x5157u;
    const EyeRun game = eye_draw(g.device.Get(), g.queue.Get(), vs, ps, 2, seed);
    // (the game's pair again, another pad: a picture made from reads past the tables isn't compared)
    const EyeRun again = eye_draw(g.device.Get(), g.queue.Get(), vs, ps, 2, seed, 0.125f);
    const EyeRun again2 = eye_draw(g.device.Get(), g.queue.Get(), vs, ps, 2, seed);
    const EyeRun twin = eye_draw(g.device.Get(), g.queue.Get(), t.vs, tps, 4, seed);
    const EyeRun ctrl = eye_draw(g.device.Get(), g.queue.Get(), t.vs, tps, 2, seed);  // not doubled
    if (!game.ok || !again.ok || !again2.ok || !twin.ok || !ctrl.ok)
        return std::printf("EYEPAIR err=game %s|again %s|again2 %s|twin %s|control %s\n", game.why.c_str(),
                           again.why.c_str(), again2.why.c_str(), twin.why.c_str(), ctrl.why.c_str()),
               1;
    // The game's output under undefined values: the pair drawn again with its phis' undef made constants. Where that
    // moves the game's picture (made-up data took a path the game leaves undefined, e.g. a mode switch none of whose
    // cases matched), the twin is compared with its own undef made the same constants instead.
    bool hv = false, hp = false, htv = false, htp = false;
    std::string why;
    const std::vector<uint8_t> dvs = undef_defined(vs, hv, why), dps = undef_defined(ps, hp, why),
                               dtvs = undef_defined(t.vs, htv, why), dtps = undef_defined(tps, htp, why);
    if (dvs.empty() || dps.empty() || dtvs.empty() || dtps.empty())
        return std::printf("EYEPAIR err=undef-defined %s\n", why.c_str()), 1;
    int undefPx = 0;
    std::optional<EyeRun> defGame, defTwin;
    if (hv || hp) defGame = eye_draw(g.device.Get(), g.queue.Get(), dvs, dps, 2, seed);
    int covered[2] = {}, diff[2] = {}, ctrlDiff[2] = {}, repeatDiff = 0;
    double maxRel = 0;  // (the largest relative difference of a float colour channel or depth, game against twin)
    auto rel = [](float a, float b) {
        if (std::isnan(a) || std::isnan(b)) return std::isnan(a) == std::isnan(b) ? 0.0 : 1.0;
        const double m = std::max(std::fabs(a), std::fabs(b));
        return m > 0 ? std::fabs(double(a) - double(b)) / m : 0.0;
    };
    auto differs = [&](const EyeRun& a, const EyeRun& b, size_t i) {
        bool d = std::memcmp(&a.depth[i], &b.depth[i], 4) != 0;
        for (size_t r = 0; r < a.colour.size(); ++r)
            d = d || std::memcmp(&a.colour[r][i * 4], &b.colour[r][i * 4], 16) != 0;
        return d;
    };
    if (defGame && !defGame->ok) return std::printf("EYEPAIR err=%s\n", defGame->why.c_str()), 1;
    if (defGame)
        for (size_t i = 0; i < size_t(kEyeW) * kEyeH; ++i) undefPx += differs(game, *defGame, i) ? 1 : 0;
    if (undefPx) {
        defTwin = eye_draw(g.device.Get(), g.queue.Get(), dtvs, dtps, 4, seed);
        if (!defTwin->ok) return std::printf("EYEPAIR err=%s\n", defTwin->why.c_str()), 1;
    }
    const EyeRun& refGame = undefPx ? *defGame : game;
    const EyeRun& refTwin = undefPx ? *defTwin : twin;
    for (UINT y = 0; y < kEyeH; ++y)
        for (UINT x = 0; x < kEyeW; ++x) {
            const int eye = x < kEyeW / 2 ? 0 : 1;
            const size_t i = y * kEyeW + x;
            covered[eye] += game.depth[i] != 1.0f ? 1 : 0;
            diff[eye] += differs(refGame, refTwin, i) ? 1 : 0;
            for (size_t r = 0; r < game.colour.size(); ++r)
                for (int c = 0; c < 4; ++c)
                    maxRel = std::max(maxRel, rel(refGame.colour[r][i * 4 + c], refTwin.colour[r][i * 4 + c]));
            ctrlDiff[eye] += differs(game, ctrl, i) ? 1 : 0;
            repeatDiff += differs(game, again, i) || differs(game, again2, i) ? 1 : 0;
        }
    const ShaderData psd = shader_data(dxil::disassemble(ps.data(), ps.size()));
    const bool psUav = std::any_of(psd.res.begin(), psd.res.end(), [](const ResInfo& r) { return r.cls == 1; });
    const bool sky = simqvfr::ace_names::dxil_declares_name(ps.data(), ps.size(), "cbSky") ||
                     simqvfr::ace_names::dxil_declares_name(vs.data(), vs.size(), "cbSky");
    std::printf("EYEPAIR covered=%d,%d diff=%d,%d ctrl=%d,%d sky=%d targets=%zu repeat=%d uav=%d maxrel=%g undef=%d\n",
                covered[0], covered[1], diff[0], diff[1], ctrlDiff[0], ctrlDiff[1], sky ? 1 : 0, game.colour.size(),
                repeatDiff, psUav ? 1 : 0, maxRel, undefPx);
    return 0;
}

// The corpus's pairs, each in a child process (4 at a time, 120 s each at most). First on WARP; a pair WARP draws
// differently from the twin, or that the game's own pipeline doesn't draw the same twice there (WARP isn't
// repeatable on some of ACE's pixel shaders), is drawn again on the hardware device, whose answer is the pair's verdict.
struct EyeResult {
    bool drawn = false;
    std::string err;
    int cl = 0, cr = 0, dl = 0, dr = 0, xl = 0, xr = 0, sky = 0, repeat = 0, uav = 0, undef = 0;
    double maxRel = 0;
};

// One pair in a child process (120 s at most): its EYEPAIR line parsed.
EyeResult eye_child(const std::pair<std::filesystem::path, std::filesystem::path>& job, bool hw) {
    EyeResult r;
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) {
        r.err = "no pipe";
        return r;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" dxil_rewrite_test " + std::wstring(hw ? L"--hardware " : L"") +
                       L"--eye-data " + std::to_wstring(g_eyeData) + L" " + L"--eye-pair \"" + job.first.wstring() +
                       L"\" \"" + job.second.wstring() + L"\"";
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        r.err = "not started";
        return r;
    }
    CloseHandle(wr);
    std::string text;
    auto drain = [&] {
        DWORD got = 0;
        char buf[4096];
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &got, nullptr) && got &&
               ReadFile(rd, buf, std::min<DWORD>(got, sizeof(buf)), &got, nullptr) && got)
            text.append(buf, got);
    };
    const ULONGLONG started = GetTickCount64();
    bool late = false;
    while (WaitForSingleObject(pi.hProcess, 200) != WAIT_OBJECT_0) {
        drain();
        if (GetTickCount64() - started > 120000) {
            late = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    drain();
    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    const size_t at = text.find("EYEPAIR ");
    const std::string line = at == std::string::npos ? std::string() : first_line(text.substr(at + 8));
    if (late || line.empty() || line.rfind("err=", 0) == 0) {
        r.err = late ? "timed out" : line.empty() ? "crashed (no result)" : line.substr(0, 70);
        return r;
    }
    size_t targets = 0;
    sscanf_s(line.c_str(),
             "covered=%d,%d diff=%d,%d ctrl=%d,%d sky=%d targets=%zu repeat=%d uav=%d maxrel=%lf undef=%d", &r.cl,
             &r.cr, &r.dl, &r.dr, &r.xl, &r.xr, &r.sky, &targets, &r.repeat, &r.uav, &r.maxRel, &r.undef);
    r.drawn = true;
    return r;
}

// The jobs on 4 threads, each running one child at a time.
std::vector<EyeResult> eye_children(const std::vector<std::pair<std::filesystem::path, std::filesystem::path>>& jobs,
                                    bool hw) {
    std::vector<EyeResult> results(jobs.size());
    std::atomic<size_t> next{0}, done{0};
    std::mutex printLock;
    auto worker = [&] {
        for (;;) {
            const size_t k = next.fetch_add(1);
            if (k >= jobs.size()) return;
            results[k] = eye_child(jobs[k], hw);
            const size_t d = done.fetch_add(1) + 1;
            if (d % 25 == 0) {
                std::lock_guard<std::mutex> lock(printLock);
                std::printf("eye corpus (%s): %zu of %zu pairs\n", hw ? "hardware" : "WARP", d, jobs.size());
            }
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back(worker);
    for (std::thread& t : threads) t.join();
    return results;
}

int eye_corpus(const std::filesystem::path& folder) {
    std::vector<std::filesystem::path> stereo, pixel;
    std::vector<VsBinding> stereoB, pixelB;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        if (entry.path().extension() != ".dxil" && entry.path().extension() != ".bin") continue;
        const std::vector<uint8_t> b = read_bytes(entry.path());
        if (!dxil::is_dxil_container(b.data(), b.size())) continue;
        const std::string ir = dxil::disassemble(b.data(), b.size());
        if (ir.find("!\"vs\", i32 6") != std::string::npos && ir.find("SV_InstanceID") != std::string::npos &&
            ir.find("SV_ViewportArrayIndex") != std::string::npos) {
            stereo.push_back(entry.path());
            stereoB.push_back(vs_binding(ir));
        } else if (ir.find("!\"ps\", i32 6") != std::string::npos) {
            pixel.push_back(entry.path());
            pixelB.push_back(vs_binding(ir, false));
        }
    }
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> jobs;
    for (size_t i = 0; i < stereo.size(); ++i)
        for (size_t j = 0; j < pixel.size(); ++j)
            if (stereoB[i].ok && pixelB[j].ok && links(stereoB[i], pixelB[j])) jobs.push_back({stereo[i], pixel[j]});
    if (g_eyeSample > 1) {
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> every;
        for (size_t k = 0; k < jobs.size(); k += static_cast<size_t>(g_eyeSample)) every.push_back(jobs[k]);
        jobs.swap(every);
    }
    std::vector<EyeResult> res = eye_children(jobs, hardware);
    // WARP's doubtful pairs (differing, or the game's pipeline not repeatable) drawn again on the hardware device.
    int warpDiff = 0, warpUnrepeatable = 0;
    std::vector<size_t> again;
    if (!hardware) {
        for (size_t k = 0; k < res.size(); ++k) {
            if (!res[k].drawn) continue;
            warpDiff += !res[k].repeat && (res[k].dl + res[k].dr) ? 1 : 0;
            warpUnrepeatable += res[k].repeat ? 1 : 0;
            if (res[k].repeat || res[k].dl + res[k].dr) again.push_back(k);
        }
        std::vector<std::pair<std::filesystem::path, std::filesystem::path>> sub;
        for (const size_t k : again) sub.push_back(jobs[k]);
        const std::vector<EyeResult> hw = eye_children(sub, true);
        for (size_t n = 0; n < again.size(); ++n) res[again[n]] = hw[n];
    }
    int compared = 0, coveredPairs = 0, differing = 0, failed = 0, unrepeatable = 0, ctrlChecked = 0, ctrlFailed = 0,
        skyPairs = 0, skyCovered = 0, skyDiff = 0, undefinedOut = 0;
    long long coveredPixels = 0, diffPixels = 0;
    std::map<std::string, int> errs;
    for (size_t k = 0; k < res.size(); ++k) {
        const EyeResult& r = res[k];
        const std::string name = jobs[k].first.stem().string() + " + " + jobs[k].second.stem().string();
        if (!r.drawn) {
            ++failed;
            ++errs[r.err];
            std::printf("  eye pair not drawn (%s): %s\n", r.err.c_str(), name.c_str());
            continue;
        }
        if (r.repeat) {
            ++unrepeatable;
            std::printf("  eye pair not repeatable (the game's own pipeline, %d px): %s%s\n", r.repeat, name.c_str(),
                        r.sky ? " (sky)" : "");
            continue;
        }
        if (r.undef) {  // (compared all the same: game and twin with their undef made the same constants)
            ++undefinedOut;
            std::printf(
                "  eye pair game output undefined (made-up data, %d px): %s; twin with undef defined: left %d "
                "right %d of covered %d / %d%s\n",
                r.undef, name.c_str(), r.dl, r.dr, r.cl, r.cr, r.sky ? " (sky)" : "");
        }
        ++compared;
        skyPairs += r.sky;
        if (r.cl + r.cr) {
            ++coveredPairs;
            coveredPixels += r.cl + r.cr;
            skyCovered += r.sky;
        }
        if (r.dl + r.dr) {
            ++differing;
            diffPixels += r.dl + r.dr;
            skyDiff += r.sky;
            std::printf("  eye pair DIFFERS: %s: left %d right %d of covered %d / %d, largest relative %.3g%s\n",
                        name.c_str(), r.dl, r.dr, r.cl, r.cr, r.maxRel, r.sky ? " (sky)" : "");
        }
        if (r.cr) {  // (the control: the twin not doubled draws no right eye)
            ++ctrlChecked;
            ctrlFailed += r.xr ? 1 : 0;
        }
    }
    for (const auto& [why, n] : errs) std::printf("  eye pair not drawn %4d: %s\n", n, why.c_str());
    const bool pass = compared > 0 && differing == 0 && unrepeatable == 0 && coveredPairs > 0;
    std::printf(
        "dxil gate F1 eye equivalence corpus: device=%s data=%d sample=1/%d stereo_vs=%zu ps=%zu linked_pairs=%zu "
        "compared=%d covered=%d "
        "(%lld eye pixels) differing=%d (%lld pixels) game_output_undefined=%d not_repeatable=%d not_drawn=%d "
        "sky_pairs=%d (covered %d, "
        "differing %d); WARP's doubtful pairs drawn again on the hardware: %zu (WARP: %d differing, %d not "
        "repeatable) -> %s\n",
        hardware ? "hardware" : "WARP, doubtful pairs hardware", g_eyeData, g_eyeSample, stereo.size(), pixel.size(),
        jobs.size(), compared, coveredPairs, coveredPixels, differing, diffPixels, undefinedOut, unrepeatable, failed,
        skyPairs, skyCovered, skyDiff, again.size(), warpDiff, warpUnrepeatable,
        pass ? "PASS" : "CHECK (see the lines above)");
    const bool ctrl = ctrlChecked > 0 && ctrlFailed == ctrlChecked;
    std::printf(
        "dxil gate F1 eye equivalence corpus control: the twin drawn without doubling (2 instances), right eye "
        "differs in %d of %d pairs that cover it -> %s\n",
        ctrlFailed, ctrlChecked, ctrl ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
    return pass && ctrl ? 0 : 1;
}

// ---- focus_aa's projection pair: the projection SV_Position is drawn with and the shader's other one ----

constexpr char kProjVs[] = R"(
cbuffer Pass : register(b1) {
    float4x4 view0, view1, proj0, proj1, plain0, plain1, prev0, prev1;  // (each clip component one register)
};
cbuffer Obj : register(b2) { float4x4 model; };
struct VOut { float4 pos : SV_Position; float4 cur : SCREEN_POS; float4 old : SCREEN_POS_PREVIOUS;
              uint vp : SV_ViewportArrayIndex; };
VOut main(float3 p : POSITION, uint id : SV_InstanceID) {
    const bool right = (id & 1) != 0;
    const float4 w = mul(float4(p, 1), model);
    const float4 v = mul(w, right ? view1 : view0);
    VOut o;
    o.pos = mul(v, right ? proj1 : proj0);
    o.cur = mul(v, right ? plain1 : plain0);
    o.old = mul(w, right ? prev1 : prev0);
    o.vp = id & 1;
    return o;
})";

// focus_aa's vectors encoding: a pixel shader writing k x (A.xy / A.w - B.xy / B.w) found by structure (k, which
// input is the minuend); control: one without the divide by w (not clip positions' NDC) isn't taken.
constexpr char kVelocityPs[] = R"(
float2 main(float4 pos : SV_Position, float4 cur : SCREEN_POS, float4 old : SCREEN_POS_PREVIOUS) : SV_Target {
    return 0.5 * (cur.xy / cur.w - old.xy / old.w);
})";
void velocity_checks() {
    const auto ps = compile(kVelocityPs, L"ps_6_0", true, L"main");
    const dxil::VelocityEncoding e = dxil::velocity_encoding(dxil::disassemble(ps.data(), ps.size()));
    const bool ok = e.found && e.k == 0.5f && e.minuend == "SCREEN_POS" && e.subtrahend == "SCREEN_POS_PREVIOUS";
    std::string flipped = kVelocityPs;
    flipped.replace(flipped.find("cur.xy / cur.w - old.xy / old.w"), 31, "old.xy / old.w - cur.xy / cur.w");
    const auto ps2 = compile(flipped.c_str(), L"ps_6_0", true, L"main");
    const dxil::VelocityEncoding f = dxil::velocity_encoding(dxil::disassemble(ps2.data(), ps2.size()));
    const bool flipOk = f.found && f.minuend == "SCREEN_POS_PREVIOUS" && f.subtrahend == "SCREEN_POS";
    std::string noW = kVelocityPs;
    noW.replace(noW.find("cur.xy / cur.w - old.xy / old.w"), 31, "cur.xy - old.xy");
    const auto ps3 = compile(noW.c_str(), L"ps_6_0", true, L"main");
    const dxil::VelocityEncoding n = dxil::velocity_encoding(dxil::disassemble(ps3.data(), ps3.size()));
    std::printf("dxil gate focus aa velocity encoding: found=%d k=%.3g %s - %s; flipped %s - %s -> %s\n",
                e.found ? 1 : 0, e.k, e.minuend.c_str(), e.subtrahend.c_str(), f.minuend.c_str(), f.subtrahend.c_str(),
                ok && flipOk ? "PASS" : "CHECK");
    std::printf("dxil gate focus aa velocity encoding control: no divide by w, found=%d (%s) -> %s\n", n.found ? 1 : 0,
                n.why.c_str(), n.found ? "CHECK (taken)" : "FAIL as it must");
    check(ok && flipOk && !n.found,
          "focus aa: a vectors shader's k x (current - previous) of NDC found by structure, either order; not without "
          "the divide by w");
}

// focus_aa's camera motion: a packing pass that, where a pixel's motion texel is zero, rebuilds its position from
// depth with an inverse and writes k x (current - previous) NDC of two projections in the texel's own convention.
// Found by structure: its constant buffer, the three 4-register blocks, the factor, y negated, the pixel offset row.
// Control: the same pass without the zero test (camera motion everywhere: not standing in for the texel) isn't taken.
constexpr char kPackingCs[] = R"(
cbuffer Pack : register(b0, space3) {
    column_major float4x4 inverseViewProj; column_major float4x4 viewProj; column_major float4x4 prevViewProj;
    float2 rcpRes; float2 jitter; int4 indices; float4 misc; float2 pixelOffset; float2 pad;
};
Texture2D<float> depthT : register(t0);
Texture2D<float2> velT : register(t1);
RWTexture2D<float2> outT : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 px = uint2(pixelOffset + float2(id.xy));
    const float d = depthT.Load(int3(px, 0));
    const float2 v = velT.Load(int3(px, 0));
    float2 o = 0;
    if (v.x == 0 && v.y == 0) {
        const float2 uv = (float2(id.xy) + 0.5) * rcpRes;
        const float4 ndc = float4(uv.x * 2 - 1, -(uv.y * 2 - 1), d, 1);
        const float4 p = mul(inverseViewProj, ndc);
        const float4 w = float4(p.xyz / p.w, 1);
        const float4 c = mul(viewProj, w), q = mul(prevViewProj, w);
        o = (c.xy / c.w - q.xy / q.w) * float2(0.5, -0.5);
    }
    const float2 own = float2(v.x, -v.y);
    outT[px] = (v.x != 0 || v.y != 0 ? own : o) * misc.z;
})";
void camera_motion_checks() {
    const auto cs = compile(kPackingCs, L"cs_6_0", true, L"main");
    const dxil::CameraMotionEncoding e = dxil::camera_motion_encoding(dxil::disassemble(cs.data(), cs.size()));
    const bool ok = e.found && e.cbSpace == 3 && e.cbReg == 0 && e.inverse == 0 && e.current == 4 && e.previous == 8 &&
                    e.factor[0] == 0.5f && e.factor[1] == 0.5f && e.yNegated && e.pixelOffsetRow == 15;
    std::string all = kPackingCs;
    all.replace(all.find("if (v.x == 0 && v.y == 0) {"), 27, "{");
    all.replace(all.find("(v.x != 0 || v.y != 0 ? own : o)"), 32, "o");
    const auto cs2 = compile(all.c_str(), L"cs_6_0", true, L"main");
    const dxil::CameraMotionEncoding n = dxil::camera_motion_encoding(dxil::disassemble(cs2.data(), cs2.size()));
    std::printf(
        "dxil gate focus aa camera motion: found=%d cb space %u register %u, rows %d-%d inverse, %d-%d current, "
        "%d-%d previous, factor %.2f,%.2f, y negated %d, pixel offset row %d (%s) -> %s\n",
        e.found ? 1 : 0, e.cbSpace, e.cbReg, e.inverse, e.inverse + 3, e.current, e.current + 3, e.previous,
        e.previous + 3, e.factor[0], e.factor[1], e.yNegated ? 1 : 0, e.pixelOffsetRow, e.why.c_str(),
        ok ? "PASS" : "CHECK");
    std::printf(
        "dxil gate focus aa camera motion control: camera motion everywhere (no zero test), found=%d (%s) -> %s\n",
        n.found ? 1 : 0, n.why.c_str(), n.found ? "CHECK (taken)" : "FAIL as it must");
    check(ok && !n.found,
          "focus aa: a packing pass's camera motion found by structure (its buffer, inverse, current and previous "
          "blocks, factor, y, pixel offset row); not without the zero test");
}

void projection_checks() {
    const auto vs = compile(kProjVs, L"vs_6_5", true, L"main");
    const dxil::ProjectionPair p = dxil::projection_pair(dxil::disassemble(vs.data(), vs.size()));
    // Rows: view0 0-3, view1 4-7, proj0 8-11, proj1 12-15, plain0 16-19, plain1 20-23 (x, y, w: rows 0, 1, 3).
    const bool rowsOk = p.found && p.space == 0 && p.reg == 1 && p.rows[0][0][0] == 8 && p.rows[0][0][1] == 9 &&
                        p.rows[0][0][2] == 11 && p.rows[1][0][0] == 12 && p.rows[1][0][2] == 15 &&
                        p.rows[0][1][0] == 16 && p.rows[0][1][1] == 17 && p.rows[0][1][2] == 19 &&
                        p.rows[1][1][0] == 20 && p.rows[1][1][2] == 23 && p.otherName == "SCREEN_POS";
    std::printf(
        "dxil gate focus aa projections: found=%d cb space %u register %u, SV_Position's x,y,w rows %d,%d,%d / "
        "%d,%d,%d, "
        "%s's %d,%d,%d / %d,%d,%d (%d matched) -> %s\n",
        p.found ? 1 : 0, p.space, p.reg, p.rows[0][0][0], p.rows[0][0][1], p.rows[0][0][2], p.rows[1][0][0],
        p.rows[1][0][1], p.rows[1][0][2], p.otherName.c_str(), p.rows[0][1][0], p.rows[0][1][1], p.rows[0][1][2],
        p.rows[1][1][0], p.rows[1][1][1], p.rows[1][1][2], p.candidates, rowsOk ? "PASS" : "CHECK");
    if (!rowsOk) {
        std::printf("  (why: %s)\n", p.why.c_str());
    }
    check(rowsOk, "focus aa: the drawn and the plain projection found by structure (SCREEN_POS, not the previous one)");
    // Eyes traced from SV_InstanceID & 1, the view rows by eye (view0 0-3 the left eye's, view1 4-7 the right's).
    const bool viewOk = p.eyeOrder == "from SV_InstanceID & 1" && p.viewRows[0] == 4 && p.viewRows[1] == 4 &&
                        p.view[0][0] == 0 && p.view[0][3] == 3 && p.view[1][0] == 4 && p.view[1][3] == 7;
    std::printf("dxil gate focus aa projection eyes: eyes %s, view rows %d..%d (left) %d..%d (right) -> %s\n",
                p.eyeOrder.c_str(), p.view[0][0], p.view[0][3], p.view[1][0], p.view[1][3], viewOk ? "PASS" : "CHECK");
    check(viewOk, "focus aa: each eye's projection and view rows by SV_InstanceID & 1");
    // The control: a shader whose right eye reads the lower rows (its matrices declared the other way round) must
    // come out with the right eye on the lower rows, which "the lower rows are the left eye's" would get wrong.
    std::string swapped = kProjVs;
    swapped.replace(swapped.find("view0, view1, proj0, proj1, plain0, plain1"), 42,
                    "view1, view0, proj1, proj0, plain1, plain0");
    const auto sw = compile(swapped.c_str(), L"vs_6_5", true, L"main");
    const dxil::ProjectionPair q = dxil::projection_pair(dxil::disassemble(sw.data(), sw.size()));
    const bool swappedOk = q.found && q.rows[0][0][0] == 12 && q.rows[1][0][0] == 8;
    std::printf(
        "dxil gate focus aa projection eyes control: the right eye on the lower rows: left x row %d, right %d -> %s\n",
        q.rows[0][0][0], q.rows[1][0][0],
        swappedOk ? "FAIL as it must (\"the lower rows the left eye's\" would read 8 for the left)" : "CHECK");
    check(swappedOk, "focus aa: the eye of each row traced, not assumed from the row order");
    // The control: the other output made with a view of its own (the previous frame's only): no pair.
    std::string source = kProjVs;
    source.replace(source.find("o.cur = mul(v, right ? plain1 : plain0);"), 40,
                   "o.cur = mul(mul(w, right ? prev1 : prev0), right ? plain1 : plain0);");
    source.replace(source.find("o.old = mul(w, right ? prev1 : prev0);"), 38, "o.old = w;");
    const auto other = compile(source.c_str(), L"vs_6_5", true, L"main");
    const dxil::ProjectionPair c = dxil::projection_pair(dxil::disassemble(other.data(), other.size()));
    std::printf("dxil gate focus aa projections control: no output shares SV_Position's view -> %s (%s)\n",
                c.found ? "CHECK (a pair found)" : "FAIL as it must", c.why.c_str());
    check(!c.found, "focus aa: no pair when no other output shares SV_Position's matrices but the last");
}

// ---- focus screen masks: the producer found by structure, its reads mapped; a mask's read through its index ----

// A screen-space mask's producer as a deferred-shadows pass makes one: a per-eye full-screen pass whose TEXCOORD x k + c
// (eye-atlas UV) reads depth, the position rebuilt from (2 tc - 1, -(2 tc - 1), depth, 1) by an inverse block; plus a
// read at a world coordinate (a cloud map), which stays as it is.
constexpr char kProducerPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
Texture2D<float4> cloud : register(t1);
SamplerState samPoint : register(s0);
float2 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float4 ndc = float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1);
    const float4 w = mul(inverseViewProjection, ndc);
    const float3 world = w.xyz / w.w;
    const float c = cloud.SampleLevel(samPoint, world.xz * 0.01, 0).x;
    return float2(world.x < edge.x ? 1 : 0, c);
})";
constexpr char kFullScreenVs[] = R"(
struct O { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    const float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.tc = p;
    return o;
})";
// A material reading a screen-space mask at SV_Position / screen through a bindless index in its frame constants (the
// index at register 5.y, the screen size at register 3: nothing of any game's layout).
constexpr char kMaskReadPs[] = R"(
cbuffer Frame : register(b0) { float4 pad0[3]; float4 screen; float4 pad1; uint4 idx; };
Texture2D<float4> bindless[] : register(t0, space1);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position) : SV_Target {
    const float m = bindless[NonUniformResourceIndex(idx.y)].SampleLevel(s, pos.xy / screen.xy, 0).x;
    return float4(m, m * 0.5, pos.x * 0.001, 1);
})";

void screen_mask_checks() {
    // The producer, found; the control without the rebuilt position (a depth compare at eye UV only) isn't.
    const auto ps = compile(kProducerPs, L"ps_6_5", true, L"main");
    const dxil::ProducerShape p = dxil::producer_shape(dxil::disassemble(ps.data(), ps.size()));
    std::string flat = kProducerPs;
    flat.replace(flat.find("mul(inverseViewProjection, ndc)"), 31, "ndc * edge.yzwx");  // (no 4x4 block)
    const auto ps2 = compile(flat.c_str(), L"ps_6_5", true, L"main");
    const dxil::ProducerShape n = dxil::producer_shape(dxil::disassemble(ps2.data(), ps2.size()));
    const bool found = p.found && p.reads == 1 && p.block == 0 && p.cbSpace == 0 && p.cbReg == 0;
    std::printf("dxil gate screen masks producer: found=%d reads=%d block=%d cb space %u register %u -> %s\n",
                p.found ? 1 : 0, p.reads, p.block, p.cbSpace, p.cbReg, found ? "PASS" : "CHECK");
    std::printf("dxil gate screen masks producer control: no 4x4 block on (ndc, depth, 1), found=%d (%s) -> %s\n",
                n.found ? 1 : 0, n.why.c_str(), n.found ? "CHECK (taken)" : "FAIL as it must");
    if (!found) std::printf("%s\n", dxil::disassemble(ps.data(), ps.size()).c_str());  // (what the detector saw)
    check(found && !n.found,
          "screen masks: a producer found by structure (a read at TEXCOORD x k + c, the position rebuilt from its "
          "depth by an inverse block); not without that block");

    // Its per-eye twin: the vertex shader kPerEyeToPair, the pixel shader's eye-atlas reads mapped (t0), the cloud
    // read at a world coordinate not (t1). Control: the same shader without the producer rule is left unchanged.
    const auto vs = compile(kFullScreenVs, L"vs_6_5", true, L"main");
    dxil::Options o;
    o.transform = dxil::Transform::kPerEyeToPair;
    o.focusFromFlag = o.arrayIndex = o.viewOutput = true;
    const dxil::Result v = dxil::rewrite(vs.data(), vs.size(), o);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.firstFocusViewport = 1;
    po.linkedVs = v.container.data();
    po.linkedVsSize = v.container.size();
    po.maskProducer = true;
    const dxil::Result pr = dxil::rewrite(ps.data(), ps.size(), po);
    po.maskProducer = false;
    const dxil::Result pn = dxil::rewrite(ps.data(), ps.size(), po);
    const bool mapped = pr.error.empty() && pr.changed && pr.validated && pr.producer &&
                        pr.producerMapped.size() == 1 && pr.producerMapped[0] == 0u &&
                        pr.producerUnmapped.size() == 1 && pr.producerUnmapped[0] == 1u;
    std::printf(
        "dxil gate screen masks producer rule: validated=%d producer=%d mapped=%zu (t%u) unmapped=%zu (t%u) (%s%s) -> "
        "%s\n",
        pr.validated ? 1 : 0, pr.producer ? 1 : 0, pr.producerMapped.size(),
        pr.producerMapped.empty() ? 99u : pr.producerMapped[0] & 0xffff, pr.producerUnmapped.size(),
        pr.producerUnmapped.empty() ? 99u : pr.producerUnmapped[0] & 0xffff, pr.error.c_str(), pr.notes.c_str(),
        mapped ? "PASS" : "CHECK");
    std::printf(
        "dxil gate screen masks producer rule control: the rule off, changed=%d producer=%d; the world-coordinate "
        "read mapped=%d -> FAIL as it must\n",
        pn.changed ? 1 : 0, pn.producer ? 1 : 0,
        std::find(pr.producerMapped.begin(), pr.producerMapped.end(), 1u) != pr.producerMapped.end() ? 1 : 0);
    check(mapped && !pn.changed && !pn.producer,
          "screen masks: the producer's per-eye twin maps its eye-atlas reads (validated), never a read at another "
          "coordinate; the rule off leaves it unchanged");

    // A mask's read through its bindless index: the stereo twin's pixel shader (behind kStereoToQuad's view output).
    const auto mps = compile(kMaskReadPs, L"ps_6_5", true, L"main");
    dxil::Options mo;
    mo.transform = dxil::Transform::kPixelFocusToEye;
    mo.firstFocusViewport = 2;
    mo.screenMasks = true;
    const dxil::Result mr = dxil::rewrite(mps.data(), mps.size(), mo);
    const bool readOk = mr.error.empty() && mr.validated && mr.maskReads.size() == 1 && mr.maskReads[0].reg == 5 &&
                        mr.maskReads[0].comp == 1 && mr.maskReads[0].slot == dxil::mask_slot(0, 5, 1) &&
                        mr.maskReads[0].srvSpace == 1 && mr.maskReads[0].srvLower == 0 &&
                        mr.maskReads[0].cbSpace == 0 && mr.maskReads[0].cbReg == 0;
    // Control: SV_Position / screen used, but not as a read's coordinate (the mask read at a constant one).
    std::string other = kMaskReadPs;
    other.replace(other.find("SampleLevel(s, pos.xy / screen.xy, 0)"), 37, "SampleLevel(s, float2(0.5, 0.5), 0)");
    other.replace(other.find("pos.x * 0.001"), 13, "pos.x / screen.x");
    const auto ops = compile(other.c_str(), L"ps_6_5", true, L"main");
    const dxil::Result or2 = dxil::rewrite(ops.data(), ops.size(), mo);
    std::printf(
        "dxil gate screen masks read rule: validated=%d reads=%zu index at %d.%d slot %d bindless t%u space%u (%s%s) "
        "-> %s\n",
        mr.validated ? 1 : 0, mr.maskReads.size(), mr.maskReads.empty() ? -1 : mr.maskReads[0].reg,
        mr.maskReads.empty() ? -1 : mr.maskReads[0].comp, mr.maskReads.empty() ? -1 : mr.maskReads[0].slot,
        mr.maskReads.empty() ? 0u : mr.maskReads[0].srvLower, mr.maskReads.empty() ? 0u : mr.maskReads[0].srvSpace,
        mr.error.c_str(), mr.notes.c_str(), readOk ? "PASS" : "CHECK");
    std::printf(
        "dxil gate screen masks read rule control: SV_Position / screen not a read's coordinate, reads=%zu -> FAIL as "
        "it must\n",
        or2.maskReads.size());
    check(readOk && or2.error.empty() && or2.maskReads.empty(),
          "screen masks: a read at SV_Position / k through a constant-buffer index rewritten (validated, its slot from "
          "where the index is); not where SV_Position isn't the coordinate");
}

// The rules' refusals and conversions: a producer whose depth is also read by Load, or at the eye-atlas UV with a texel
// offset, is not mapped (its slice 1 would be read at the eye's place); a mask read by Sample and SampleCmp is rewritten
// (as SampleLevel / SampleCmpLevelZero), validated; an index with another constant added is left the game's.
void screen_mask_refusal_checks() {
    const auto vs = compile(kFullScreenVs, L"vs_6_5", true, L"main");
    dxil::Options o;
    o.transform = dxil::Transform::kPerEyeToPair;
    o.focusFromFlag = o.arrayIndex = o.viewOutput = true;
    const dxil::Result v = dxil::rewrite(vs.data(), vs.size(), o);
    dxil::Options po = o;
    po.transform = dxil::Transform::kPixelFocusToEye;
    po.firstFocusViewport = 1;
    po.linkedVs = v.container.data();
    po.linkedVsSize = v.container.size();
    po.maskProducer = true;
    auto producer = [&](const char* from, size_t n, const char* to) {
        std::string src = kProducerPs;
        src.replace(src.find(from), n, to);
        const auto ps = compile(src.c_str(), L"ps_6_5", true, L"main");
        return dxil::rewrite(ps.data(), ps.size(), po);
    };
    const dxil::Result load = producer("return float2(world.x < edge.x ? 1 : 0, c);", 43,
                                       "return float2(world.x < edge.x ? 1 : 0, c + depthTex.Load(int3(3, 4, 0)));");
    const dxil::Result offset =
        producer("depthTex.SampleLevel(samPoint, uv, 0)", 37, "depthTex.SampleLevel(samPoint, uv, 0, int2(1, 0))");
    // (the offset read isn't at the eye-atlas UV: no read is, so the pass isn't a producer at all, nothing mapped)
    const bool refusedOk = load.error.empty() && !load.producer && !load.producerWhy.empty() && offset.error.empty() &&
                           !offset.producer && offset.producerMapped.empty() && !offset.changed;
    std::printf(
        "dxil gate screen masks producer refusals: depth also by Load producer=%d (%s); at uv with a texel offset "
        "producer=%d changed=%d (not a producer: no read at the plain eye-atlas UV) -> %s\n",
        load.producer ? 1 : 0, load.producerWhy.c_str(), offset.producer ? 1 : 0, offset.changed ? 1 : 0,
        refusedOk ? "PASS" : "CHECK");
    check(refusedOk, "screen masks: a producer whose depth is also read by Load or with a texel offset is not mapped");
    // Sample and SampleCmp reads of a mask: rewritten, validated.
    dxil::Options mo;
    mo.transform = dxil::Transform::kPixelFocusToEye;
    mo.firstFocusViewport = 2;
    mo.screenMasks = true;
    auto material = [&](const char* from, size_t n, const char* to) {
        std::string src = kMaskReadPs;
        src.replace(src.find(from), n, to);
        const auto ps = compile(src.c_str(), L"ps_6_5", true, L"main");
        return dxil::rewrite(ps.data(), ps.size(), mo);
    };
    const dxil::Result sample = material("SampleLevel(s, pos.xy / screen.xy, 0)", 37, "Sample(s, pos.xy / screen.xy)");
    std::string cmpSrc = kMaskReadPs;
    cmpSrc.replace(cmpSrc.find("SamplerState s : register(s0);"), 30, "SamplerComparisonState s : register(s0);");
    cmpSrc.replace(cmpSrc.find("SampleLevel(s, pos.xy / screen.xy, 0).x"), 39,
                   "SampleCmpLevelZero(s, pos.xy / screen.xy, 0.5)");
    const auto cps = compile(cmpSrc.c_str(), L"ps_6_5", true, L"main");
    const dxil::Result cmp = dxil::rewrite(cps.data(), cps.size(), mo);
    std::string cmp2Src = cmpSrc;
    cmp2Src.replace(cmp2Src.find("SampleCmpLevelZero(s, pos.xy / screen.xy, 0.5)"), 46,
                    "SampleCmp(s, pos.xy / screen.xy, 0.5)");
    const auto c2 = compile(cmp2Src.c_str(), L"ps_6_5", true, L"main");
    const dxil::Result cmp2 = dxil::rewrite(c2.data(), c2.size(), mo);
    const dxil::Result added =
        material("bindless[NonUniformResourceIndex(idx.y)]", 40, "bindless[NonUniformResourceIndex(idx.y + 3)]");
    const bool convOk = sample.validated && sample.maskReads.size() == 1 && cmp.validated &&
                        cmp.maskReads.size() == 1 && cmp2.validated && cmp2.maskReads.size() == 1;
    std::printf(
        "dxil gate screen masks conversions: Sample validated=%d reads=%zu, SampleCmpLevelZero validated=%d reads=%zu, "
        "SampleCmp validated=%d reads=%zu (%s%s%s) -> %s\n",
        sample.validated ? 1 : 0, sample.maskReads.size(), cmp.validated ? 1 : 0, cmp.maskReads.size(),
        cmp2.validated ? 1 : 0, cmp2.maskReads.size(), sample.error.c_str(), cmp.error.c_str(), cmp2.error.c_str(),
        convOk ? "PASS" : "CHECK");
    std::printf(
        "dxil gate screen masks index control: the index plus 3 (not its range's first register), reads=%zu -> FAIL as "
        "it must\n",
        added.maskReads.size());
    check(convOk && added.error.empty() && added.maskReads.empty(),
          "screen masks: Sample and SampleCmp mask reads rewritten and validated; an index with another constant added "
          "is left the game's");
}

// A screen-space ambient occlusion pass in compute (nothing of any game's layout): each thread one texel of a
// half-resolution mask, its pixel the thread id plus a dispatch offset, the depth sampled at that pixel's UV in the
// full-resolution depth, a position rebuilt by the inverse projection, and a few neighbours compared with it.
constexpr char kAoCs[] = R"(
cbuffer Data : register(b0) {
    float4x4 projection; float4x4 inverseProjection; float2 rcpSize; float radius; float pad0;
    float2 dispatchOffset; float2 pad1;
};
Texture2D<float> depth : register(t0);
SamplerState s : register(s0);
RWTexture2D<float> ao : register(u0);
float3 position_at(float2 uv, float z) {
    const float4 p = mul(inverseProjection, float4(uv.x * 2 - 1, -(uv.y * 2 - 1), z, 1));
    return p.xyz / p.w;
}
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 px = uint2(float2(id.xy) + dispatchOffset);
    const float2 uv = (float2(px * 2) + 0.5) * rcpSize;
    const float z = depth.SampleLevel(s, uv, 0);
    const float3 c = position_at(uv, z);
    float occ = 0;
    for (int i = 0; i < 4; ++i) {
        const float2 o = float2(i & 1 ? radius : -radius, i & 2 ? radius : -radius) * rcpSize;
        const float3 q = position_at(uv + o, depth.SampleLevel(s, uv + o, 0));
        occ += saturate(dot(normalize(q - c), float3(0, 0, -1)));
    }
    ao[px] = 1 - occ * 0.25;
})";

void compute_producer_checks() {
    const auto cs = compile(kAoCs, L"cs_6_5", true, L"main");
    const dxil::ComputeProducerShape p = dxil::compute_producer_shape(dxil::disassemble(cs.data(), cs.size()));
    std::string rows;
    for (const int r : p.uvRows) rows += (rows.empty() ? "" : ",") + std::to_string(r);
    // (rows 8: rcpSize, 9: dispatchOffset; the block at 4: inverseProjection)
    const bool found = p.found && p.block == 4 && p.cbSpace == 0 && p.cbReg == 0 && p.uavReg == 0 && rows == "8,9";
    std::printf(
        "dxil gate screen masks compute producer: found=%d reads=%d block=%d cb space %u register %u uv_rows=%s "
        "store u%u space%u -> %s\n",
        p.found ? 1 : 0, p.reads, p.block, p.cbSpace, p.cbReg, rows.c_str(), p.uavReg, p.uavSpace,
        found ? "PASS" : "CHECK");
    if (!found) std::printf("why: %s\n%s\n", p.why.c_str(), dxil::disassemble(cs.data(), cs.size()).c_str());
    // Controls: the position made without the 4x4 block (a blur of the mask by depth); the depth read at a UV that
    // isn't the thread's (a constant one); the same producer as a pixel shader (producer_shape's, not this rule's).
    auto swapped = [](std::string text, const std::string& from, const char* to) {
        return text.replace(text.find(from), from.size(), to);
    };
    const std::string flat = swapped(kAoCs, "mul(inverseProjection, float4(uv.x * 2 - 1, -(uv.y * 2 - 1), z, 1))",
                                     "float4(uv * 2 - 1, z, 1) * inverseProjection[1]");
    const auto cs2 = compile(flat.c_str(), L"cs_6_5", true, L"main");
    const dxil::ComputeProducerShape n = dxil::compute_producer_shape(dxil::disassemble(cs2.data(), cs2.size()));
    const std::string fixedUv = swapped(kAoCs, "const float2 uv = (float2(px * 2) + 0.5) * rcpSize;",
                                        "const float2 uv = dispatchOffset * rcpSize;");
    const auto cs3 = compile(fixedUv.c_str(), L"cs_6_5", true, L"main");
    const dxil::ComputeProducerShape n2 = dxil::compute_producer_shape(dxil::disassemble(cs3.data(), cs3.size()));
    const auto ps = compile(kProducerPs, L"ps_6_5", true, L"main");
    const dxil::ComputeProducerShape n3 = dxil::compute_producer_shape(dxil::disassemble(ps.data(), ps.size()));
    std::printf(
        "dxil gate screen masks compute producer control: no 4x4 block found=%d (%s); depth at a UV not the thread's "
        "found=%d (%s); a pixel shader found=%d (%s) -> %s\n",
        n.found ? 1 : 0, n.why.c_str(), n2.found ? 1 : 0, n2.why.c_str(), n3.found ? 1 : 0, n3.why.c_str(),
        n.found || n2.found || n3.found ? "CHECK (taken)" : "FAIL as it must");
    check(found && !n.found && !n2.found && !n3.found,
          "screen masks: a compute producer found by structure (a sample at a UV made from the thread id, the position "
          "rebuilt from its depth by an inverse block, a store at the thread's pixel); not without the block, not at "
          "another UV, not a pixel shader");
    // The diagnostics' reads: the depth by its register (t0, one read for the five samples); a bindless depth whose
    // index is a constant (row 9.z) traced to it. Control: an index from the thread id: bindless, not traced.
    auto all = [](std::string text, const std::string& from, const std::string& to) {
        for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size()))
            text.replace(at, from.size(), to);
        return text;
    };
    std::string bindless =
        all(kAoCs, "Texture2D<float> depth : register(t0);", "Texture2D<float> depths[] : register(t0, space1);");
    bindless =
        all(bindless, "float2 dispatchOffset; float2 pad1;", "float2 dispatchOffset; uint depthIndex; uint pad1;");
    const std::string fromThread = all(bindless, "depth.SampleLevel", "depths[id.x & 1].SampleLevel");
    bindless = all(bindless, "depth.SampleLevel", "depths[depthIndex].SampleLevel");
    const auto cs4 = compile(bindless.c_str(), L"cs_6_5", true, L"main"),
               cs5 = compile(fromThread.c_str(), L"cs_6_5", true, L"main");
    const dxil::ComputeProducerShape b = dxil::compute_producer_shape(dxil::disassemble(cs4.data(), cs4.size())),
                                     bt = dxil::compute_producer_shape(dxil::disassemble(cs5.data(), cs5.size()));
    auto reads = [](const dxil::ComputeProducerShape& s) {
        std::string t;
        for (const auto& r : s.uvReads)
            t += (t.empty() ? "" : ",") + std::string(r.bindless ? "bindless " : "") + "t" + std::to_string(r.reg) +
                 " space" + std::to_string(r.space) + " cb" + std::to_string(r.cbReg) + " " + std::to_string(r.cbRow) +
                 "." + std::to_string(r.cbComp);
        return t;
    };
    const bool readsOk = p.uvReads.size() == 1 && !p.uvReads[0].bindless && p.uvReads[0].reg == 0 && b.found &&
                         b.uvReads.size() == 1 && b.uvReads[0].bindless && b.uvReads[0].space == 1 &&
                         b.uvReads[0].cbRow == 9 && b.uvReads[0].cbComp == 2 && b.uvReads[0].cbReg == 0;
    const bool threadLeft = bt.uvReads.size() == 1 && bt.uvReads[0].bindless && bt.uvReads[0].cbRow < 0;
    std::printf("dxil gate screen masks compute reads: register [%s] bindless [%s] -> %s\n", reads(p).c_str(),
                reads(b).c_str(), readsOk ? "PASS" : "CHECK");
    std::printf("dxil gate screen masks compute reads control: an index from the thread id [%s] -> %s\n",
                reads(bt).c_str(), threadLeft ? "FAIL as it must" : "CHECK (traced to a constant, or not read)");
    check(readsOk && threadLeft,
          "screen masks: a compute producer's reads named (a register, or the constant a bindless index is); an index "
          "from the thread id isn't traced to a constant");
}

// An MSAA resolve with a temporal history in compute (nothing of any game's code: the structure such a pass has): one
// dispatch per viewport, its pixel the thread id plus the viewport's offset, the samples averaged, a position rebuilt
// from depth by an inverse block, projected by the previous frame's block (its w checked) into the history.
constexpr char kMsaaResolveCs[] = R"(
cbuffer Resolve : register(b0) {
    float2 atlasSize; float blend; float pad0;
    float4x4 inverseViewProj; float4x4 currentViewProj; float4x4 previousViewProj;
    float2 viewportOffset; float2 viewportSize;
};
Texture2DMS<float4> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float4> history : register(t2);
RWTexture2D<float4> output : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (float(id.x) >= viewportSize.x || float(id.y) >= viewportSize.y) return;
    const uint2 px = uint2(float2(id.xy) + viewportOffset);
    float4 c = 0;
    [unroll] for (uint s = 0; s < 4; ++s) c += scene.Load(px, s);
    c *= 0.25;
    const float2 uv = (float2(id.xy) + 0.5) / viewportSize;
    const float4 w = mul(inverseViewProj, float4(uv.x * 2 - 1, (1 - uv.y) * 2 - 1, depth.Load(int3(px, 0)), 1));
    const float4 p = mul(previousViewProj, float4(w.xyz / w.w, 1));
    if (p.w > 1e-5) {
        const float2 q = float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5) * viewportSize + viewportOffset;
        c = lerp(c, history.Load(int3(q, 0)), blend);
    }
    output[px] = c;
})";

void msaa_resolve_checks() {
    const auto cs = compile(kMsaaResolveCs, L"cs_6_5", true, L"main");
    const dxil::MsaaResolveShape r = dxil::msaa_resolve_shape(dxil::disassemble(cs.data(), cs.size()));
    // (registers: 0 atlasSize, 1-4 inverse, 5-8 current, 9-12 previous, 13 the viewport)
    const bool found = r.found && r.offsetRow == 13 && r.inverse == 1 && r.previous == 9 && r.yUp && r.msReg == 0 &&
                       r.depthReg == 1 && r.historyReg == 2 && r.uavReg == 0 && r.cbReg == 0 && r.cbSize == 224;
    std::printf(
        "dxil gate msaa resolve shape: found=%d offset_row=%d inverse=%d previous=%d y_up=%d t%u(ms) t%u(depth) "
        "t%u(history) u%u cb%u %u bytes -> %s\n",
        r.found ? 1 : 0, r.offsetRow, r.inverse, r.previous, r.yUp ? 1 : 0, r.msReg, r.depthReg, r.historyReg, r.uavReg,
        r.cbReg, r.cbSize, found ? "PASS" : "CHECK");
    if (!found) std::printf("why: %s\n", r.why.c_str());
    auto swapped = [](std::string text, const std::string& from, const char* to) {
        return text.replace(text.find(from), from.size(), to);
    };
    // Controls: the store at the thread id alone (an atlas-wide resolve: the viewport can't be moved); no guard on
    // the previous w (a reset couldn't be told); the old rule (none: the focus views off under MSAA).
    const std::string wide =
        swapped(kMsaaResolveCs, "const uint2 px = uint2(float2(id.xy) + viewportOffset);", "const uint2 px = id.xy;");
    const std::string unguarded = swapped(kMsaaResolveCs, "if (p.w > 1e-5) {", "{");
    const auto c1 = compile(wide.c_str(), L"cs_6_5", true, L"main"),
               c2 = compile(unguarded.c_str(), L"cs_6_5", true, L"main");
    const dxil::MsaaResolveShape n1 = dxil::msaa_resolve_shape(dxil::disassemble(c1.data(), c1.size())),
                                 n2 = dxil::msaa_resolve_shape(dxil::disassemble(c2.data(), c2.size()));
    std::printf("dxil gate msaa resolve shape control: atlas-wide found=%d (%s); unguarded found=%d (%s) -> %s\n",
                n1.found ? 1 : 0, n1.why.c_str(), n2.found ? 1 : 0, n2.why.c_str(),
                n1.found || n2.found ? "CHECK (taken)" : "FAIL as it must");
    check(found && !n1.found && !n2.found,
          "msaa: a resolve with history found by structure (pixel = thread id + viewport offset, the inverse and "
          "previous blocks, depth and history reads); not an atlas-wide one, not one without a guard on w");
    // A resolve whose PSV0 binding records are 16 bytes (before PSV version 2: no resource kind; ACE's x2/x4 resolves,
    // f1d31): PSV0 can't say it reads a Texture2DMS, so it is queued for the shape check, which finds it. Control: the
    // rule before (queued only on PSV0's yes) never examined it.
    {
        std::vector<uint8_t> old(cs.begin(), cs.end());
        bool patched = false;
        uint32_t parts = 0;
        std::memcpy(&parts, old.data() + 28, 4);
        for (uint32_t i = 0; i < parts && !patched; ++i) {
            uint32_t at = 0;
            std::memcpy(&at, old.data() + 32 + 4 * i, 4);
            if (std::memcmp(old.data() + at, "PSV0", 4) != 0) continue;
            uint32_t infoSize = 0;
            std::memcpy(&infoSize, old.data() + at + 8, 4);
            const uint32_t sixteen = 16;  // (the record size field, before the records)
            std::memcpy(old.data() + at + 8 + 8 + infoSize, &sixteen, 4);
            patched = true;
        }
        const int now = mv::psv_ms_srv(cs.data(), cs.size()), was = mv::psv_ms_srv(old.data(), old.size());
        const bool queued = patched && now == 1 && was == -1 && mv::msaa_shape_wanted(was) &&
                            mv::msaa_shape_wanted(now) && !mv::msaa_shape_wanted(0);
        std::printf(
            "dxil gate msaa resolve old PSV: 24-byte records psv=%d, 16-byte records psv=%d: queued=%d, shape found=%d "
            "-> %s\n",
            now, was, mv::msaa_shape_wanted(was) ? 1 : 0, found ? 1 : 0, queued && found ? "PASS" : "CHECK");
        std::printf("dxil gate msaa resolve old PSV control: the rule before (psv == 1), queued=%d -> %s\n",
                    was == 1 ? 1 : 0, was != 1 ? "FAIL as it must" : "CHECK (queued anyway)");
        check(queued && found, "msaa: a resolve whose PSV0 records carry no resource kind is examined and found");
    }
    // The core stands in one-mip copies for the depth and the history: a resolve reading its depth at mip 1 (ACE's
    // depth input has 12 mips; its resolves load mip 0 only, f1d29's bindings and the corpus) isn't taken. Control:
    // the rule before (any mip) took it.
    const std::string mip1 = swapped(kMsaaResolveCs, "depth.Load(int3(px, 0))", "depth.Load(int3(px / 2, 1))");
    const std::string level0 =
        swapped(kMsaaResolveCs, "depth.Load(int3(px, 0))", "depth.SampleLevel(pointClamp, uv, 0)");
    const std::string withSampler =
        swapped(level0, "RWTexture2D<float4> output : register(u0);",
                "RWTexture2D<float4> output : register(u0);\nSamplerState pointClamp : register(s0);");
    const auto c3 = compile(mip1.c_str(), L"cs_6_5", true, L"main"),
               c4 = compile(withSampler.c_str(), L"cs_6_5", true, L"main");
    const dxil::MsaaResolveShape n3 = dxil::msaa_resolve_shape(dxil::disassemble(c3.data(), c3.size())),
                                 n4 = dxil::msaa_resolve_shape(dxil::disassemble(c4.data(), c4.size()));
    const bool mipOk = !n3.found && n3.why.find("mip 0") != std::string::npos;
    std::printf("dxil gate msaa resolve mip 0: depth at mip 1 found=%d (%s); a sample at level 0 found=%d -> %s\n",
                n3.found ? 1 : 0, n3.why.c_str(), n4.found ? 1 : 0, mipOk ? "PASS" : "CHECK");
    const dxil::MsaaResolveShape before = dxil::msaa_resolve_shape(dxil::disassemble(c3.data(), c3.size()), false);
    std::printf(
        "dxil gate msaa resolve mip 0 control: the rule before (any mip) on the depth read at mip 1, found=%d "
        "-> %s\n",
        before.found ? 1 : 0, before.found ? "FAIL as it must" : "CHECK (refused anyway)");
    if (!n4.found) std::printf("why (level 0): %s\n", n4.why.c_str());
    check(mipOk && n4.found && before.found,
          "msaa: a resolve whose depth read isn't of mip 0 isn't taken (our one-mip copy can't stand in)");
}

// --msaa-corpus <folder>: the MSAA resolve rule over a game's compute shaders that read a Texture2DMS (local only).
int msaa_corpus(const std::filesystem::path& folder) {
    int ms = 0, found = 0;
    std::map<std::string, int> why;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        const std::string ext = entry.path().extension().string();
        if (ext != ".dxil" && ext != ".bin" && ext != ".txt") continue;
        std::ifstream f(entry.path(), std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
        const bool container = ext != ".txt";
        if (container && !dxil::is_dxil_container(bytes.data(), bytes.size())) continue;
        const std::string ir =
            container ? dxil::disassemble(bytes.data(), bytes.size()) : std::string(bytes.begin(), bytes.end());
        if (ir.find("!{!\"cs\"") == std::string::npos || ir.find("class.Texture2DMS<") == std::string::npos) continue;
        ++ms;
        const dxil::MsaaResolveShape r = dxil::msaa_resolve_shape(ir);
        if (r.found) {
            ++found;
            std::printf(
                "msaa corpus: %s: a resolve (samples %u, offset row %d, inverse %d, previous %d, t%u ms, t%u depth, "
                "t%u history, u%u, cb%u %u bytes)\n",
                entry.path().filename().string().c_str(), r.samples, r.offsetRow, r.inverse, r.previous, r.msReg,
                r.depthReg, r.historyReg, r.uavReg, r.cbReg, r.cbSize);
        } else {
            ++why[r.why];
            std::printf("msaa corpus: %s: not one: %s\n", entry.path().filename().string().c_str(), r.why.c_str());
        }
    }
    std::printf("msaa corpus: %d compute shader(s) reading a Texture2DMS, %d resolve(s) by structure\n", ms, found);
    for (const auto& [w, n] : why) std::printf("msaa corpus:   %d not: %s\n", n, w.c_str());
    return 0;
}

// --mask-ir <disassembly text> producer|material: the rules on a game's own disassembly (local only).
int mask_ir(const char* path, const std::string& kind) {
    std::ifstream f(path, std::ios::binary);
    const std::string ir((std::istreambuf_iterator<char>(f)), {});
    dxil::Options o;
    o.transform = dxil::Transform::kPixelFocusToEye;
    o.firstFocusViewport = kind == "producer" ? 1 : 2;
    o.maskProducer = kind == "producer";
    o.screenMasks = kind != "producer";
    o.lowerValidatorVersion = true;  // (a game's newer DXC)
    if (kind == "producer") {
        const dxil::ProducerShape p = dxil::producer_shape(ir);
        std::printf("producer shape: found=%d reads=%d block=%d cb space %u register %u (%s)\n", p.found ? 1 : 0,
                    p.reads, p.block, p.cbSpace, p.cbReg, p.why.c_str());
    }
    const dxil::IrEdit e = dxil::transform_ir(ir, o);
    std::printf("%s\n", e.error.empty() ? e.notes.c_str() : ("refused: " + e.error).c_str());
    for (const dxil::MaskRead& m : e.maskReads)
        std::printf("  mask read: cb space %u register %u, index at %d.%d, bindless t%u space%u, slot %d\n", m.cbSpace,
                    m.cbReg, m.reg, m.comp, m.srvLower, m.srvSpace, m.slot);
    for (const uint32_t b : e.producerMapped) std::printf("  producer mapped: t%u space%u\n", b & 0xffff, b >> 16);
    for (const uint32_t b : e.producerUnmapped)
        std::printf("  producer not mapped: t%u space%u\n", b & 0xffff, b >> 16);
    if (GetEnvironmentVariableA("SQVFR_MASK_IR_DUMP", nullptr, 0)) std::printf("%s\n", e.ir.c_str());
    return e.error.empty() ? 0 : 1;
}

// --divisor-container <container> <row> <srcRow> <components>: live eyes' divisor edit (kDivisorFromRow) on a game's
// own container (local only): a round trip and the edit each validated and signed by dxil.dll, the edit's uitofp
// operands reading srcRow. Control: the edit asked of srcRow itself (no divisor made from it) is refused.
// --declared-rows-corpus <folder of .dxil containers>: what live eyes' bound on a cbuffer whose allocation wasn't seen
// (live_declared_rows: a disassembly, then its reflection's size) costs per shader on a game's real containers: the
// time of the disassembly and of the read, per container, and the share over 1 ms. A measurement for where it runs.
int declared_rows_corpus(const char* folder) {
    std::vector<double> dis, read;
    size_t files = 0, empty = 0, cbuffers = 0;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        if (entry.path().extension() != ".dxil") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        ++files;
        const auto t0 = std::chrono::steady_clock::now();
        const std::string ir = dxil::disassemble(bytes.data(), bytes.size());
        const auto t1 = std::chrono::steady_clock::now();
        if (ir.empty()) {
            ++empty;
            continue;
        }
        for (uint32_t reg = 0; reg < 4; ++reg) cbuffers += mv::cbuffer_declared_rows(ir, 0, reg) ? 1 : 0;
        const auto t2 = std::chrono::steady_clock::now();
        dis.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        read.push_back(std::chrono::duration<double, std::milli>(t2 - t1).count());
    }
    const auto pct = [](std::vector<double> v, double q) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))];
    };
    size_t over = 0;
    double sum = 0;
    for (size_t i = 0; i < dis.size(); ++i) over += dis[i] + read[i] > 1.0 ? 1 : 0, sum += dis[i] + read[i];
    std::printf(
        "declared rows corpus: %zu containers (%zu not disassembled), %zu cbuffers b0-b3 found; disassembly ms median "
        "%.2f p90 %.2f p99 %.2f max %.2f; the read ms median %.3f max %.3f; over 1 ms: %zu (%.0f%%); mean %.2f ms\n",
        files, empty, cbuffers, pct(dis, 0.5), pct(dis, 0.9), pct(dis, 0.99), pct(dis, 1.0), pct(read, 0.5),
        pct(read, 1.0), over, dis.empty() ? 0.0 : 100.0 * static_cast<double>(over) / static_cast<double>(dis.size()),
        dis.empty() ? 0.0 : sum / static_cast<double>(dis.size()));
    return dis.empty() ? 1 : 0;
}

int divisor_container(const char* path, int row, int srcRow, uint32_t comps) {
    std::vector<uint8_t> bytes;
    if (FILE* f = nullptr; fopen_s(&f, path, "rb") == 0 && f) {
        std::fseek(f, 0, SEEK_END);
        bytes.resize(static_cast<size_t>(std::ftell(f)));
        std::fseek(f, 0, SEEK_SET);
        bytes.resize(std::fread(bytes.data(), 1, bytes.size(), f));
        std::fclose(f);
    }
    if (!dxil::is_dxil_container(bytes.data(), bytes.size()))
        return std::printf("dxil gate divisor container: %s is not a DXIL container -> CHECK\n", path), 1;
    dxil::Options o;
    o.lowerValidatorVersion = true;  // (a game's newer DXC)
    const dxil::Result trip = dxil::rewrite(bytes.data(), bytes.size(), o);
    o.transform = dxil::Transform::kDivisorFromRow;
    o.divRow = row;
    o.divSrcRow = srcRow;
    o.divComps = comps;
    const dxil::Result edit = dxil::rewrite(bytes.data(), bytes.size(), o);
    const std::string ir =
        edit.container.empty() ? std::string() : dxil::disassemble(edit.container.data(), edit.container.size());
    int ours = 0, uitofp = 0;
    for (size_t at = ir.find("%sq."); at != std::string::npos; at = ir.find("%sq.", at + 1)) ++ours;
    for (size_t at = ir.find("uitofp"); at != std::string::npos; at = ir.find("uitofp", at + 1)) ++uitofp;
    const bool ok = trip.validated && edit.error.empty() && edit.changed && edit.validated && ours > 0;
    std::printf(
        "dxil gate divisor container: %s: round trip validated=%d; edit row %d -> %d comps 0x%x: changed=%d "
        "validated=%d (%zu bytes), our values %d, uitofp %d -> %s\n",
        std::filesystem::path(path).filename().string().c_str(), trip.validated, row, srcRow, comps, edit.changed,
        edit.validated, edit.container.size(), ours, uitofp,
        ok ? "PASS" : ("CHECK (" + (trip.error.empty() ? edit.error : trip.error) + ")").c_str());
    std::printf("     notes: %s\n", edit.notes.c_str());
    if (GetEnvironmentVariableA("SQVFR_DIVISOR_IR_DUMP", nullptr, 0)) std::printf("%s\n", ir.c_str());
    o.divRow = srcRow;
    const dxil::Result wrong = dxil::rewrite(bytes.data(), bytes.size(), o);
    const bool refused = wrong.container.empty() && !wrong.error.empty();
    std::printf(
        "dxil gate divisor container control: the edit asked of row %d (no divisor from it): refused=%d (%s) -> %s\n",
        srcRow, refused, wrong.error.c_str(), refused ? "FAIL as it must" : "CHECK");
    return ok && refused ? 0 : 1;
}

// --mask-corpus <folder> [...]: both screen-mask rules over a game's shaders (.dxil/.bin containers, or .txt
// disassemblies), local only: the producers found and the reads rewritten, and why each near miss was left.
int mask_corpus(const std::vector<std::filesystem::path>& folders) {
    int ps = 0, producers = 0, producerOk = 0, producerValid = 0, tcOnly = 0, readers = 0, readerOk = 0,
        readerValid = 0, refused = 0, containers = 0, readerContainers = 0, producerContainers = 0;
    std::map<std::string, int> keys, left, errors, mappedSets;
    std::vector<std::string> producerFiles, refusedFiles, computeFiles;
    int cs = 0;
    std::map<std::string, int> computeNear;  // compute shaders sampling at the thread's UV, not producers: why
    for (const auto& folder : folders) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
            const std::string ext = entry.path().extension().string();
            if (ext != ".dxil" && ext != ".bin" && ext != ".txt") continue;
            std::ifstream f(entry.path(), std::ios::binary);
            const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
            const bool container = ext != ".txt";
            if (container && !dxil::is_dxil_container(bytes.data(), bytes.size())) continue;
            const std::string ir =
                container ? dxil::disassemble(bytes.data(), bytes.size()) : std::string(bytes.begin(), bytes.end());
            if (ir.find("!{!\"cs\"") != std::string::npos) {  // (the compute producers: recognised, counted)
                ++cs;
                const dxil::ComputeProducerShape c = dxil::compute_producer_shape(ir);
                if (c.found) {
                    std::string rows;
                    for (const int r : c.uvRows) rows += " " + std::to_string(r);
                    computeFiles.push_back(entry.path().filename().string() + ": block " + std::to_string(c.block) +
                                           ", uv rows" + rows + ", store u" + std::to_string(c.uavReg));
                } else if (c.reads > 0) {
                    ++computeNear[c.why];
                }
                continue;
            }
            if (ir.find("!{!\"ps\"") == std::string::npos) continue;
            ++ps;
            containers += container ? 1 : 0;
            const std::string name = entry.path().filename().string();
            // The producer rule (a per-eye twin's pixel shader)
            const dxil::ProducerShape shape = dxil::producer_shape(ir);
            dxil::Options po;
            po.transform = dxil::Transform::kPixelFocusToEye;
            po.lowerValidatorVersion = true;
            po.hash = dxil::Hash::kBypass;
            if (shape.found) {
                ++producers;
                po.firstFocusViewport = 1;
                po.maskProducer = true;
                const dxil::IrEdit e = dxil::transform_ir(ir, po);
                if (e.error.empty() && e.producer) {
                    ++producerOk;
                    std::string set;
                    for (const uint32_t b : e.producerMapped) set += " t" + std::to_string(b & 0xffff);
                    set += " | left";
                    for (const uint32_t b : e.producerUnmapped) set += " t" + std::to_string(b & 0xffff);
                    ++mappedSets[set];
                    producerFiles.push_back(name + ": mapped" + set);
                    if (container) {
                        ++producerContainers;
                        const dxil::Result rr = dxil::rewrite(bytes.data(), bytes.size(), po);
                        producerValid += rr.error.empty() ? 1 : 0;
                        if (!rr.error.empty()) ++errors["producer: " + rr.error.substr(0, 120)];
                    }
                } else {
                    ++errors["producer: " + (e.error.empty() ? std::string("no read mapped") : e.error.substr(0, 120))];
                    refusedFiles.push_back(name + ": producer refused: " + e.error);
                }
            } else if (shape.reads > 0) {
                ++tcOnly;  // (reads at eye-atlas UV, no position rebuilt from depth: a post pass, not a producer)
            }
            // The mask read rule (a stereo twin's pixel shader)
            po.firstFocusViewport = 2;
            po.maskProducer = false;
            po.screenMasks = true;
            const dxil::IrEdit e = dxil::transform_ir(ir, po);
            if (!e.error.empty()) {
                ++refused;
                ++errors["read rule: " + e.error.substr(0, 120)];
                refusedFiles.push_back(name + ": " + e.error);
                continue;
            }
            const size_t at = e.notes.find("screen masks: left: ");
            if (at != std::string::npos) {
                std::string why = e.notes.substr(at + 20);
                why = why.substr(0, why.find(';'));
                ++left[why];
            }
            if (e.maskReads.empty()) continue;
            ++readers;
            ++readerOk;
            for (const dxil::MaskRead& m : e.maskReads)
                ++keys["cb space" + std::to_string(m.cbSpace) + " b" + std::to_string(m.cbReg) + " register " +
                       std::to_string(m.reg) + "." + "xyzw"[m.comp] + " (slot " + std::to_string(m.slot) + ")"];
            if (container) {
                ++readerContainers;
                const dxil::Result rr = dxil::rewrite(bytes.data(), bytes.size(), po);
                readerValid += rr.error.empty() ? 1 : 0;
                if (!rr.error.empty()) ++errors["read rule assembled: " + rr.error.substr(0, 120)];
            }
        }
    }
    for (const std::string& p : producerFiles) std::printf("  producer %s\n", p.c_str());
    for (const std::string& p : computeFiles) std::printf("  compute producer %s\n", p.c_str());
    for (const auto& [w, n] : computeNear) std::printf("  compute near %4d: %s\n", n, w.c_str());
    std::printf("dxil gate screen masks compute corpus: compute_shaders=%d producers=%zu near=%d (recognised only)\n",
                cs, computeFiles.size(), [&] {
                    int n = 0;
                    for (const auto& [w, k] : computeNear) n += k;
                    return n;
                }());
    for (const auto& [set, n] : mappedSets) std::printf("  producer bindings %4d:%s\n", n, set.c_str());
    for (const auto& [k, n] : keys) std::printf("  mask index %4d shaders: %s\n", n, k.c_str());
    for (const auto& [w, n] : left) std::printf("  read left %4d shaders: %s\n", n, w.c_str());
    for (const auto& [w, n] : errors) std::printf("  refused %4d: %s\n", n, w.c_str());
    for (size_t i = 0; i < refusedFiles.size() && i < 20; ++i)
        std::printf("  refused file %s\n", refusedFiles[i].c_str());
    std::printf(
        "dxil gate screen masks corpus: pixel_shaders=%d (containers %d) producers=%d mapped=%d validated=%d of %d "
        "containers, eye_uv_only=%d mask_readers=%d rewritten=%d validated=%d of %d containers, refused=%d -> %s\n",
        ps, containers, producers, producerOk, producerValid, producerContainers, tcOnly, readers, readerOk,
        readerValid, readerContainers, refused,
        producers == producerOk && readers == readerOk && errors.empty() ? "PASS" : "CHECK (see the refusals)");
    return errors.empty() ? 0 : 1;
}

// --proj-corpus <folder>: each stereo vertex shader's projection pair, or why none. PASS: at least one found, and every
// pair found names the same rows (one copy a frame reads them, from whichever pipeline draws first).
int proj_corpus(const std::filesystem::path& folder) {
    int stereo = 0, found = 0, disagree = 0;
    std::optional<dxil::ProjectionPair> first;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        if (entry.path().extension() != ".dxil" && entry.path().extension() != ".bin") continue;
        const std::vector<uint8_t> b = read_bytes(entry.path());
        if (!dxil::is_dxil_container(b.data(), b.size())) continue;
        const std::string ir = dxil::disassemble(b.data(), b.size());
        if (ir.find("!\"vs\", i32 6") == std::string::npos || ir.find("SV_InstanceID") == std::string::npos ||
            ir.find("SV_ViewportArrayIndex") == std::string::npos)
            continue;
        ++stereo;
        const dxil::ProjectionPair p = dxil::projection_pair(ir);
        found += p.found ? 1 : 0;
        if (p.found && !first) first = p;
        if (p.found &&
            (p.space != first->space || p.reg != first->reg || std::memcmp(p.rows, first->rows, sizeof(p.rows)) != 0))
            ++disagree;
        if (p.found)
            std::printf("  %s: SV_Position %d,%d,%d / %d,%d,%d, %s %d,%d,%d / %d,%d,%d (space %u reg %u, %d matched)\n",
                        entry.path().stem().string().c_str(), p.rows[0][0][0], p.rows[0][0][1], p.rows[0][0][2],
                        p.rows[1][0][0], p.rows[1][0][1], p.rows[1][0][2], p.otherName.c_str(), p.rows[0][1][0],
                        p.rows[0][1][1], p.rows[0][1][2], p.rows[1][1][0], p.rows[1][1][1], p.rows[1][1][2], p.space,
                        p.reg, p.candidates);
        else
            std::printf("  %s: none (%s)\n", entry.path().stem().string().c_str(), p.why.c_str());
    }
    const bool pass = found > 0 && disagree == 0;
    std::printf(
        "dxil gate focus aa projections corpus: stereo_vs=%d with a pair=%d (the rest draw without one), "
        "pairs naming other rows=%d -> %s\n",
        stereo, found, disagree, pass ? "PASS" : "CHECK");
    return pass ? 0 : 1;
}

int corpus(const std::filesystem::path& folder, bool lowerValver, Gpu* g) {
    std::map<std::string, int> stages, refusals;
    int files = 0, roundTrip = 0, vsTried = 0, vsOk = 0, stereoVs = 0, psTried = 0, psOk = 0, psSame = 0, other = 0;
    int psoOriginal = 0, psoRewritten = 0, psoTried = 0;
    int viTried = 0, viOk = 0, viPsoTried = 0, viPso = 0, viPixelOk = 0, viPixelSame = 0;
    int mipOk = 0, mipNone = 0, mipSamples = 0;  // texture detail per view: pixel twins with the bias, nothing to bias
    std::map<std::string, int> psoFailures, mipRefusals;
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
            o.mipBias = true;  // (texture detail per view: the same twin with the bias, validated)
            const dxil::Result mb = dxil::rewrite(bytes.data(), bytes.size(), o);
            o.mipBias = false;
            if (!mb.error.empty())
                ++mipRefusals[first_line(mb.error)];
            else if (mb.mipBiased)
                ++mipOk, mipSamples += mb.mipBiased;
            else
                ++mipNone;
        } else {
            ++other;
        }
    }
    std::printf("dxil gate mip-bias corpus: pixel shaders %d: biased %d (%d samples), nothing to bias %d, refused %d",
                psTried, mipOk, mipSamples, mipNone, psTried - mipOk - mipNone);
    for (const auto& [why, n] : mipRefusals) std::printf("; %d: %s", n, why.c_str());
    std::printf(" -> %s\n", mipRefusals.empty() ? "PASS" : "CHECK (a refused bias: its twin made without it)");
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
        else if (std::strcmp(argv[i], "--eye-pair") == 0 &&
                 i + 2 < argc) {  // (no teardown: a WARP task still running can't hold the exit)
            const int rc = eye_pair(argv[i + 1], argv[i + 2]);
            std::fflush(stdout);
            TerminateProcess(GetCurrentProcess(), static_cast<UINT>(rc));
            return rc;
        } else if (std::strcmp(argv[i], "--eye-data") == 0 && i + 1 < argc) {
            g_eyeData = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--eye-sample") == 0 && i + 1 < argc) {
            g_eyeSample = std::max(1, std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--proj-corpus") == 0 && i + 1 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("proj corpus: no dxcompiler.dll"), 1;
            return proj_corpus(argv[i + 1]);
        } else if (std::strcmp(argv[i], "--eye-corpus") == 0 && i + 1 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("eye corpus: no dxcompiler.dll"), 1;
            return eye_corpus(argv[i + 1]);
        } else if (std::strcmp(argv[i], "--mask-corpus") == 0 && i + 1 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("mask corpus: no dxcompiler.dll"), 1;
            std::vector<std::filesystem::path> folders;
            for (int k = i + 1; k < argc; ++k) folders.push_back(argv[k]);
            return mask_corpus(folders);
        } else if (std::strcmp(argv[i], "--msaa-corpus") == 0 && i + 1 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("msaa corpus: no dxcompiler.dll"), 1;
            return msaa_corpus(argv[i + 1]);
        } else if (std::strcmp(argv[i], "--declared-rows-corpus") == 0 && i + 1 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("declared rows corpus: no dxcompiler.dll"), 1;
            return declared_rows_corpus(argv[i + 1]);
        } else if (std::strcmp(argv[i], "--divisor-container") == 0 && i + 4 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("divisor container: no dxcompiler.dll"), 1;
            return divisor_container(argv[i + 1], std::atoi(argv[i + 2]), std::atoi(argv[i + 3]),
                                     static_cast<uint32_t>(std::strtoul(argv[i + 4], nullptr, 0)));
        } else if (std::strcmp(argv[i], "--mask-ir") == 0 && i + 2 < argc) {
            if (!dxil::dxc_load().compiler) return std::puts("mask ir: no dxcompiler.dll"), 1;
            return mask_ir(argv[i + 1], argv[i + 2]);
        } else if (std::strcmp(argv[i], "--ir") == 0 && i + 2 < argc) {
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

    projection_checks();
    velocity_checks();
    screen_mask_checks();
    compute_producer_checks();
    msaa_resolve_checks();
    screen_mask_refusal_checks();
    camera_motion_checks();
    mip_bias_offline();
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
    {  // Texture detail per view: the eyes one mip coarser, the focus views the game's, explicit and one-mip reads alone.
        MipOutcome m;
        if (device && gpu.viewportFromVs) m = mip_bias_checks(gpu, L"6_0");
        if (m.ran) {
            std::printf(
                "dxil gate mip-bias: device=%s samples_biased=%d eye_px=%d eye_wrong=%d focus_px=%d focus_wrong=%d "
                "split_eye_px=%d split_eye_wrong=%d errors=%d -> %s\n",
                hardware ? "hardware" : "WARP", m.biased, m.eyePx, m.eyeWrong, m.focusPx, m.focusWrong, m.splitPx,
                m.splitWrong, m.errors, m.pass && m.split && m.biased == 4 ? "PASS" : "CHECK (see the lines above)");
            std::printf(
                "dxil gate mip-bias control: bias_0 eyes_not_coarser=%d/32 pixel_shader_without_bias "
                "eyes_not_coarser=%d/32 -> %s\n",
                m.ctrlEyeWrong, m.plainEyeWrong,
                m.control ? "FAIL as it must" : "CHECK (a control passed: the check can't tell)");
            check(m.pass && m.split && m.biased == 4,
                  "mip bias: eyes read mip 1, focus views mip 0, SampleLevel and the one-mip texture unchanged");
            check(m.control, "mip bias: the controls fail the coarser-mip check");
        } else if (m.made || !m.why.empty()) {
            check(false, "the mip bias draws ran");
        } else {
            std::puts(
                "note no D3D12 device with the viewport index from the vertex shader: the mip bias draws skipped");
        }
    }
    {  // Focus quality's texture detail: focus views drawn at half their size one level sharper (6.z -1), the eyes
        // the game's, by the stereo pair's focus-flag twin and by a per-eye twin.
        FocusMipOutcome f;
        if (device && gpu.viewportFromVs) f = focus_mip_checks(gpu);
        if (f.ran) {
            const bool pass = f.made && f.stereoFocusPx > 0 && f.stereoFocusWrong == 0 && f.eyePx > 0 &&
                              f.eyeWrong == 0 && f.perEyePx > 0 && f.perEyeWrong == 0 && f.biasedStereo == 1 &&
                              f.biasedPerEye == 1 && f.errors == 0;
            std::printf(
                "dxil gate focus-mip: device=%s levels=%.2f stereo focus px=%d wrong=%d (mip 0 for the game's 1); eyes "
                "px=%d wrong=%d (mip 2, the game's); per-eye focus px=%d wrong=%d; biased %d/%d errors=%d -> %s\n",
                hardware ? "hardware" : "WARP", mv::focus_mip_levels(48, 48, 96, 96), f.stereoFocusPx,
                f.stereoFocusWrong, f.eyePx, f.eyeWrong, f.perEyePx, f.perEyeWrong, f.biasedStereo, f.biasedPerEye,
                f.errors, pass ? "PASS" : "CHECK (see the lines above)");
            const bool ctl = f.ctrlStereoWrong > 0 && f.ctrlPerEyeWrong > 0;
            std::printf(
                "dxil gate focus-mip control: the old 0..4 clamp on 6.z, focus not sharper stereo=%d/%d per-eye=%d/%d "
                "-> %s\n",
                f.ctrlStereoWrong, f.stereoFocusPx, f.ctrlPerEyeWrong, f.perEyePx,
                ctl ? "FAIL as it must" : "CHECK (a control passed: the check can't tell)");
            check(pass,
                  "focus mip: focus views at 50% read one mip sharper (stereo and per-eye twins), eyes unchanged");
            check(ctl, "focus mip: the old clamp leaves the focus views at the game's mip");
        } else if (f.made || !f.why.empty()) {
            check(false, "the focus mip draws ran");
        } else {
            std::puts(
                "note no D3D12 device with the viewport index from the vertex shader: the focus mip draws skipped");
        }
    }
    {  // A mask producer's twin while the eyes are live: its read of the eyes' own texture (not remade) at the
        // eye-atlas UV x the region's share, where the cut pass drew it; the launch size's read as before.
        LiveProducerOutcome f;
        if (device && gpu.viewportFromVs) f = live_producer_checks(gpu);
        if (f.ran) {
            const bool pass =
                f.made && f.px == kView * kView && f.launchWrong == 0 && f.liveWrong == 0 && f.errors == 0;
            std::printf(
                "dxil gate live-producer: device=%s focus px=%d; launch size wrong=%d (exact); live at 50%%: wrong=%d, "
                "largest error %.4f (one live texel %.4f); errors=%d -> %s\n",
                hardware ? "hardware" : "WARP", f.px, f.launchWrong, f.liveWrong, f.liveMost, 1.0f / (0.5f * kAtlasW),
                f.errors, pass ? "PASS" : "CHECK (see the lines above)");
            std::printf(
                "dxil gate live-producer control: the packed normals read at the launch layout (15.zw 0), wrong=%d of "
                "%d -> %s\n",
                f.ctrlWrong, f.px,
                f.ctrlWrong > 0 ? "FAIL as it must" : "CHECK (a control passed: the check can't tell)");
            check(pass, "live producer: the eye-size read follows the region while live, unchanged at the launch size");
            check(f.ctrlWrong > 0, "live producer: the packed texture read at the launch layout is wrong");
        } else if (f.made || !f.why.empty()) {
            check(false, "the live producer draws ran");
        } else {
            std::puts(
                "note no D3D12 device with the viewport index from the vertex shader: the live producer draws skipped");
        }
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
