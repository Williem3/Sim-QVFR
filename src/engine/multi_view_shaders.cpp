// LMU's MVR probe (mvr_probe.h).
#include "multi_view_shaders.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "code_patch.h"
#include "dlss_settings.h"
#include "dxbc_patch.h"
#include "framegen_wanted.h"
#include "nvapi_stereo.h"
#include "object_vtable.h"
#include "../log.h"
#include "../quad/car_lighting.h"
#include "../games/lmu/dlss_flow_key.h"
#include "MinHook.h"
#include "../games/lmu/yebis_shaders.h"

namespace simqvfr::mvs {
namespace {
using namespace ::lmu;  // LMU's shader roles (games/lmu/yebis_shaders.h)

namespace dxbc = simqvfr::dxbc;
// The SDK's promise (mod_multi_view.hpp): the twins read their remap from the slot it names, view 0 in viewport 0 and
// view 1 in viewport 1.
static_assert(dxbc::SecondViewOptions{}.cbSlot == sqvfr::kMultiViewRemapSlot &&
                  dxbc::InstancedViewOptions{}.cbSlot == sqvfr::kMultiViewRemapSlot &&
                  dxbc::SecondViewOptions{}.mask == 0x00020001,
              "the multi-view twins' defaults are the SDK's contract (src/mod_api/mod_multi_view.hpp)");
namespace nvapi = simqvfr::nvapi;

using CreateDeviceFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT,
                                        UINT, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);
using CreateDeviceAndSwapChainFn = HRESULT(WINAPI*)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT,
                                                    const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*,
                                                    IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*,
                                                    ID3D11DeviceContext**);
using CreateVertexShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*,
                                                         ID3D11VertexShader**);
using CreatePixelShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*,
                                                        ID3D11PixelShader**);
using CreateInputLayoutFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*,
                                                        SIZE_T, ID3D11InputLayout**);
// ID3D11Device's vtable: IUnknown (3), the resources and views (3-10), CreateInputLayout, CreateVertexShader, the
// geometry shaders (13-14), CreatePixelShader.
constexpr int kCreateInputLayoutSlot = 11, kCreateVertexShaderSlot = 12, kCreatePixelShaderSlot = 15;

CreateDeviceFn originalCreateDevice = nullptr;
CreateDeviceAndSwapChainFn originalCreateDeviceAndSwapChain = nullptr;
// Each hooked device's own entries (hook_shaders): another tool's device may be made first, or wrap d3d11's.
struct HookedDevice {
    simqvfr::ObjectVtable vtable;
    ID3D11Device* device = nullptr;  // not referenced: compared only
    CreateInputLayoutFn layout = nullptr;
    CreateVertexShaderFn vertex = nullptr;
    CreatePixelShaderFn pixel = nullptr;
};
constexpr int kMaxHookedDevices = 8;
HookedDevice hookedDevices[kMaxHookedDevices];
// The device whose copy the call on this thread came through (set by its entry trampoline, hook_shaders).
thread_local const HookedDevice* currentHook = nullptr;
std::atomic<bool> supportLogged{false};
bool dump = false;
bool attach = false;  // lmu_mvr=1: each game shader gets its converted twin as private data (kMvrTwinGuid)
bool makeBiasTwins = false;  // texture sharpening on at launch ([dlss] texture_sharpening): pixel shaders' mip bias twins
bool markWorldMatrix = false;  // [experiment] lmu_car_track=1: each vertex shader's worldMatrix slot (kVsWorldMatrixGuid)
bool makeSlotTwins = false;    // [experiment] lmu_car_vectors >= 1 (with lmu_car_track): pixel shaders' slot twins
bool makeSlotNormals = false;  // night car lighting on at launch: the slot twins write the game's normal too (RT2)
bool markChecksums = false;  // with the focus post: every shader's checksum as private data (the traces' names)
bool underRenderDoc = false;
bool forceInstanced = false;  // [experiment] multi_view_software=1: instancing even where NVIDIA's is there
// [experiment] lmu_mvr_no_checksums=1: no pixel shader is given a YEBIS role by its checksum, as after a game update
// that compiled them anew: the copy, composite and final blit are then found by what they bind (mvr_pass.cpp).
bool noRoles = false;
std::atomic<bool> nvapiUsable{false};
std::atomic<bool> instancedUsable{false};  // the device lets a vertex shader pick the viewport (D3D11_OPTIONS3)
std::atomic<uint64_t> perInstanceLayouts{0};
std::atomic<uint64_t> yebisCopiesMarked{0}, finalBlitsMarked{0};  // as stats.yebisCopies and stats.finalBlits
// Any per-instance layout seen (twinned or not), or the device hooked late (layouts made before it not known): doubled
// draws look at the bound layout's kind. The layouts made (each marked before it counts).
std::atomic<bool> layoutsToCheck{false};
std::atomic<uint64_t> layoutGeneration{0};

std::mutex statsMutex;
MvrProbeStats stats;
uint64_t loggedCreated = ~0ull;
int64_t lastLogQpc = 0;
int failuresLogged = 0;
thread_local bool inProbe = false;  // NVAPI's own shader creation must not be examined again
std::atomic<bool> positionTwins{false};  // the SCS games' focus replays: full-screen shaders' position twins
std::atomic<bool> ownLoadsTwins{false};  // the SCS games' scene draws: pixel shaders' own-pixel-loads twins
std::atomic<bool> tintRows{false};       // the SCS games: shaders' colour rows (kCb0TintRowsGuid)
std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D11PixelShader>> ownLoadsByCode;  // (or null), under twinMutex
std::atomic<bool> cbRows{false};  // the SCS mirror diagnostic: shader ids and slots 0-3's fixed rows

// The SCS mirror diagnostic's tags (mvr_probe_cb_rows).
// A shader that reads a row of constant buffer 0 as a colour: its rows read by a fixed index and those colour rows.
void tag_tint_rows(ID3D11DeviceChild* shader, const void* code, SIZE_T size) {
    if (!tintRows.load(std::memory_order_relaxed) || !shader || !code || size < 20)
        return;
    uint64_t rows[2][64];
    const auto* bytes = static_cast<const uint8_t*>(code);
    if (!dxbc::constant_buffer_colour_rows(bytes, size, 0, rows[1]) ||
        std::all_of(std::begin(rows[1]), std::end(rows[1]), [](uint64_t w) { return w == 0; }) ||
        !dxbc::constant_buffer_static_rows(bytes, size, 0, rows[0]))
        return;
    shader->SetPrivateData(kCb0TintRowsGuid, sizeof(rows), rows);
}

void tag_cb_rows(ID3D11DeviceChild* shader, const void* code, SIZE_T size) {
    if (!cbRows.load(std::memory_order_relaxed) || !shader || !code || size < 20)
        return;
    uint32_t id[2];
    std::memcpy(id, static_cast<const uint8_t*>(code) + 4, sizeof(id));
    const uint64_t value = static_cast<uint64_t>(id[0]) << 32 | id[1];
    shader->SetPrivateData(kShaderIdGuid, sizeof(value), &value);
    static thread_local uint64_t rows[4][64];
    for (uint32_t slot = 0; slot < 4; ++slot)
        if (!dxbc::constant_buffer_static_rows(static_cast<const uint8_t*>(code), size, slot, rows[slot]))
            return;
    shader->SetPrivateData(kCbRows4Guid, sizeof(rows), rows);
}

// The game creates each of its ~135 vertex shaders many times (3,810 creations in a race, 2026-11-08): one conversion
// and one NVAPI shader per distinct bytecode, by its checksum (null: refused or not created).
std::mutex twinMutex;
std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D11VertexShader>> twins, instancedTwins;
std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D11PixelShader>> biasTwins;  // the pixel shaders' (or null)
// Their slot twins (lmu_car_vectors): of the game's shader, of its mip bias twin (either null).
std::unordered_map<uint64_t, std::pair<Microsoft::WRL::ComPtr<ID3D11PixelShader>, Microsoft::WRL::ComPtr<ID3D11PixelShader>>>
    slotTwins;
std::atomic<uint64_t> pixelGeneration{0};
// Where each distinct vertex shader reads its worldMatrix (slot, byte offset; slot ~0u: it reads none), by bytecode.
// With it, where it reads viewMatrix and viewProjMatrix in that buffer (~0u: not there).
struct WorldPlace {
    UINT slot = ~0u, offset = 0;
    UINT view = ~0u, viewProj = ~0u;
    UINT omni[4] = {~0u, 0, 0, 0};  // night car lighting: the floodlights' slot, offsets and length (kVsOmniLightsGuid)
    bool normalRows = false;        // night car lighting: the normal in TEXCOORD2-4's z (kVsGameNormalGuid)
};
std::unordered_map<uint64_t, WorldPlace> worldSlots;
std::unordered_map<uint64_t, bool> paintShaders;  // night car lighting: a car body's lacquer shader, by bytecode
std::unordered_map<uint64_t, bool> slotNormals;   // night car lighting: the slot twin writes the game's normal
std::unordered_map<uint64_t, bool> slotAos;       // and its baked ambient occlusion
std::unordered_map<uint64_t, bool> slotDetails;   // and the normal its normal maps bent

// Night car lighting: the texture register of the shader's ambient cube map (irradDiffuse), which it looks up with the
// normal its normal maps bent (the paint's orange peel, the carbon's weave). ~0u: none.
UINT texture_register(const void* code, size_t size, const char* name, D3D_SRV_DIMENSION dimension);  // below
// Night car lighting's headlights: the spotlights' place (kPsSpotsGuid): their buffer's slot, their count, the draw's
// count's and indices' offsets, and the worldMatrix's offset in the buffer holding those (the per-draw buffer the
// layer reads beside the matrix: the record takes them only where it's at the vertex shader's; ~0u: not in it).
// False: the shader reads none.
bool spots_place(const void* code, size_t size, UINT (&out)[5]) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&r))))
        return false;
    ID3D11ShaderReflectionVariable* spots = r->GetVariableByName("spotLightGlobals");
    ID3D11ShaderReflectionVariable* count = r->GetVariableByName("f_spotCount");
    ID3D11ShaderReflectionVariable* index = r->GetVariableByName("f_packedSpotLightIndex_0");
    D3D11_SHADER_VARIABLE_DESC sd{}, cd{}, id{};
    if (!spots || !count || !index || FAILED(spots->GetDesc(&sd)) || FAILED(count->GetDesc(&cd)) || FAILED(index->GetDesc(&id)))
        return false;
    ID3D11ShaderReflectionConstantBuffer* cb = spots->GetBuffer();
    D3D11_SHADER_BUFFER_DESC bd{};
    if (!cb || FAILED(cb->GetDesc(&bd)))
        return false;
    // The array at its buffer's start (the readers index it from 0, 64 bytes each): anything before it, none taken.
    if (sd.StartOffset != 0)
        return false;
    // The count's and the indices' buffer: its slot (the record checks the buffer bound there is the per-draw one the
    // matrix is read from; a pixel shader's reflection lists only the members it declares, worldMatrix not among them:
    // a check by name refused every headlight, 2026-11-19).
    out[4] = ~0u;
    D3D11_SHADER_DESC desc{};
    if (FAILED(r->GetDesc(&desc)))
        return false;
    ID3D11ShaderReflectionConstantBuffer* drawCb = count->GetBuffer();
    D3D11_SHADER_BUFFER_DESC dbd{};
    if (drawCb && index->GetBuffer() == drawCb && SUCCEEDED(drawCb->GetDesc(&dbd)) && dbd.Name) {
        for (UINT i = 0; i < desc.BoundResources; ++i) {
            D3D11_SHADER_INPUT_BIND_DESC bind{};
            if (SUCCEEDED(r->GetResourceBindingDesc(i, &bind)) && bind.Type == D3D_SIT_CBUFFER && bind.Name &&
                std::strcmp(bind.Name, dbd.Name) == 0)
                out[4] = bind.BindPoint;
        }
    }
    // The buffer's slot: every binding looked at (a sampler may share a name; constant buffers here don't, but alike).
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D11_SHADER_INPUT_BIND_DESC bind{};
        if (SUCCEEDED(r->GetResourceBindingDesc(i, &bind)) && bind.Type == D3D_SIT_CBUFFER && bind.Name &&
            std::strcmp(bind.Name, bd.Name) == 0) {
            out[0] = bind.BindPoint;
            out[1] = sd.Size / 64;
            out[2] = cd.StartOffset;
            out[3] = id.StartOffset;
            return out[1] > 0;
        }
    }
    return false;
}

UINT detail_texture_register(const void* code, size_t size) {
    return texture_register(code, size, "irradDiffuse", D3D_SRV_DIMENSION_TEXTURECUBE);
}

// Night car lighting: the texture register of the shader's baked ambient occlusion (LMU's car shaders name it
// aoSpecularMap, the body's aoSpecMask; its .y multiplies the ambient light in 54 of 55 captured shaders). ~0u: none.
// The texture register of the shader's texture named `name` of dimension `dimension` (~0u: none). Every binding looked
// at: LMU's samplers carry their textures' names (irradDiffuse is s13 and t8), and a lookup by name finds one of them.
UINT texture_register(const void* code, size_t size, const char* name, D3D_SRV_DIMENSION dimension) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
    D3D11_SHADER_DESC desc{};
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&r))) || FAILED(r->GetDesc(&desc)))
        return ~0u;
    for (UINT i = 0; i < desc.BoundResources; ++i) {
        D3D11_SHADER_INPUT_BIND_DESC bind{};
        if (SUCCEEDED(r->GetResourceBindingDesc(i, &bind)) && bind.Type == D3D_SIT_TEXTURE && bind.Dimension == dimension &&
            bind.Name && std::strcmp(bind.Name, name) == 0)
            return bind.BindPoint;
    }
    return ~0u;
}

UINT ao_texture_register(const void* code, size_t size) {
    for (const char* name : {"aoSpecularMap", "aoSpecMask"})
        if (const UINT reg = texture_register(code, size, name, D3D_SRV_DIMENSION_TEXTURE2D); reg != ~0u)
            return reg;
    return ~0u;
}

// Night car lighting (car_light.h): where the shader reads its floodlights, GlobalCBFloats_OmniLights' omniPosRad and
// omniRGBDelta (float4 arrays of the same length in one buffer). False: it reads none.
bool omni_lights_place(const void* code, size_t size, UINT (&out)[4]) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&r))))
        return false;
    UINT slot[2] = {}, offset[2] = {}, count[2] = {};
    const char* names[2] = {"omniPosRad", "omniRGBDelta"};
    for (int i = 0; i < 2; ++i) {
        ID3D11ShaderReflectionVariable* v = r->GetVariableByName(names[i]);
        D3D11_SHADER_VARIABLE_DESC vd{};
        if (!v || FAILED(v->GetDesc(&vd)) || vd.Size < 16)
            return false;
        ID3D11ShaderReflectionConstantBuffer* cb = v->GetBuffer();
        D3D11_SHADER_BUFFER_DESC bd{};
        D3D11_SHADER_INPUT_BIND_DESC bind{};
        if (!cb || FAILED(cb->GetDesc(&bd)) || FAILED(r->GetResourceBindingDescByName(bd.Name, &bind)))
            return false;
        slot[i] = bind.BindPoint;
        offset[i] = vd.StartOffset;
        count[i] = vd.Size / 16;
    }
    if (slot[0] != slot[1] || count[0] != count[1] || slot[0] >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)
        return false;
    out[0] = slot[0];
    out[1] = offset[0];
    out[2] = offset[1];
    out[3] = count[0];
    return true;
}

// A car body's lacquer: its reflection names the lacquer's thickness or the clear coat's strength (LMU's car body
// shaders, cbMaterialExt and their own constants).
bool paint_shader(const void* code, size_t size) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&r))))
        return false;
    for (const char* name : {"lacquerThickness", "clearCoatStrength"}) {
        ID3D11ShaderReflectionVariable* v = r->GetVariableByName(name);
        D3D11_SHADER_VARIABLE_DESC vd{};
        if (v && SUCCEEDED(v->GetDesc(&vd)))
            return true;
    }
    return false;
}

// The constant buffer slot and byte offset of the shader's `worldMatrix` (its reflection: LMU's shaders keep their
// names, GlobalCBFloats_Draw_0 at offset 0). False: it has none.
bool world_matrix_slot(const void* code, size_t size, UINT& slot, UINT& offset) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&r))))
        return false;
    ID3D11ShaderReflectionVariable* v = r->GetVariableByName("worldMatrix");
    D3D11_SHADER_VARIABLE_DESC vd{};
    if (!v || FAILED(v->GetDesc(&vd)))
        return false;
    ID3D11ShaderReflectionConstantBuffer* cb = v->GetBuffer();
    D3D11_SHADER_BUFFER_DESC bd{};
    D3D11_SHADER_INPUT_BIND_DESC bind{};
    if (!cb || FAILED(cb->GetDesc(&bd)) || FAILED(r->GetResourceBindingDescByName(bd.Name, &bind)))
        return false;
    slot = bind.BindPoint;
    offset = vd.StartOffset;
    return true;
}

// The byte offsets of the shader's `viewMatrix` and `viewProjMatrix` in the buffer it reads its worldMatrix from (slot
// `slot`): the pass's camera for DLSS on any build (view_pair.h). False: it reads either from elsewhere, or neither.
bool view_matrices_place(const void* code, size_t size, UINT slot, UINT& viewOffset, UINT& viewProjOffset) {
    Microsoft::WRL::ComPtr<ID3D11ShaderReflection> r;
    if (FAILED(D3DReflect(code, size, IID_PPV_ARGS(&r))))
        return false;
    const auto place = [&](const char* name, UINT& offset) {
        ID3D11ShaderReflectionVariable* v = r->GetVariableByName(name);
        D3D11_SHADER_VARIABLE_DESC vd{};
        if (!v || FAILED(v->GetDesc(&vd)) || vd.Size < 64)
            return false;
        ID3D11ShaderReflectionConstantBuffer* cb = v->GetBuffer();
        D3D11_SHADER_BUFFER_DESC bd{};
        D3D11_SHADER_INPUT_BIND_DESC bind{};
        if (!cb || FAILED(cb->GetDesc(&bd)) || FAILED(r->GetResourceBindingDescByName(bd.Name, &bind)) ||
            bind.BindPoint != slot)
            return false;
        offset = vd.StartOffset;
        return true;
    };
    return place("viewMatrix", viewOffset) && place("viewProjMatrix", viewProjOffset);
}

uint64_t id_of(const uint8_t* code, size_t size) {
    uint64_t id = 0;
    if (size >= 12)
        std::memcpy(&id, code + 4, 8);
    return id;
}

double ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

void log_support(ID3D11Device* device, const char* when) {
    if (supportLogged.exchange(true))
        return;
    // Instancing: a vertex shader may pick the viewport (D3D11.3; RenderDoc passes the device's answer on).
    D3D11_FEATURE_DATA_D3D11_OPTIONS3 o3{};
    instancedUsable = device &&
                      SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o3, sizeof(o3))) &&
                      o3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
    const char* instanced = instancedUsable ? "a vertex shader may pick the viewport (instancing possible)"
                                            : "a vertex shader may NOT pick the viewport (no instancing)";
    if (underRenderDoc) {
        simqvfr::logf("lmu mvr probe: RenderDoc wraps the device (%s): NVAPI skipped; %s", when, instanced);
        return;
    }
    const nvapi::Support s = nvapi::query(device);
    nvapiUsable = s.loaded && s.xyzw && !forceInstanced;
    simqvfr::logf("lmu mvr probe: the game's device (%s): NVAPI loaded %d, single pass stereo %d, XYZW %d, multi-view %d "
                  "(%d %s)%s; %s",
                  when, s.loaded, s.singlePassStereo, s.xyzw, s.multiView, s.status, nvapi::status_name(s.status),
                  nvapiUsable          ? ""
                  : s.loaded && s.xyzw ? "; NVAPI not used (multi_view_software=1)"
                                       : "; NVAPI creation skipped",
                  instanced);
}

void save(const uint8_t* code, size_t size, const char* stage = "VS") {
    if (size < 20)
        return;
    uint32_t id[4] = {};
    std::memcpy(id, code + 4, 16);  // the container's checksum names it
    char name[64];
    std::snprintf(name, sizeof(name), "%s_%08x%08x.dxbc", stage, id[0], id[1]);
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"shaders";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / name;
    if (std::filesystem::exists(path, ec))
        return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") == 0 && f) {
        std::fwrite(code, 1, size, f);
        std::fclose(f);
        std::lock_guard guard(statsMutex);
        ++stats.dumped;
    }
}

// The instanced twin (dxbc::add_instanced_view) made by D3D11 itself, or null with the reason counted.
Microsoft::WRL::ComPtr<ID3D11VertexShader> make_instanced(ID3D11Device* device, const uint8_t* code, size_t size,
                                                          uint64_t id) {
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const dxbc::InstancedView iv = dxbc::add_instanced_view(code, size);
    Microsoft::WRL::ComPtr<ID3D11VertexShader> twin;
    HRESULT hr = E_FAIL;
    if (!iv.bytecode.empty())
        hr = currentHook->vertex(device, iv.bytecode.data(), iv.bytecode.size(), nullptr, &twin);
    const double ms = ms_since(start);
    std::lock_guard guard(statsMutex);
    stats.instancedMs += ms;
    if (iv.bytecode.empty()) {
        ++stats.instancedRefused[iv.error];
    } else {
        ++stats.instancedConverted;
        ++(SUCCEEDED(hr) && twin ? stats.instancedCreated : stats.instancedFailed);
    }
    if ((iv.bytecode.empty() || FAILED(hr)) && failuresLogged < 8) {
        ++failuresLogged;
        uint32_t name[2] = {};
        std::memcpy(name, &id, 8);
        simqvfr::logf("lmu mvr probe: vertex shader %08x%08x (%zu bytes): no instanced twin: %s", name[0], name[1], size,
                      iv.bytecode.empty() ? iv.error.c_str() : "D3D11 didn't create it");
    }
    if (FAILED(hr))
        twin.Reset();
    return twin;
}

void examine(ID3D11Device* device, const uint8_t* code, size_t size, ID3D11VertexShader* original) {
    inProbe = true;
    log_support(device, "first vertex shader");
    const uint64_t id = id_of(code, size);
    Microsoft::WRL::ComPtr<ID3D11VertexShader> twin, instancedTwin;
    bool known = false;
    {
        std::lock_guard guard(twinMutex);
        if (const auto it = twins.find(id); it != twins.end()) {
            twin = it->second;
            known = true;
        }
        if (const auto it = instancedTwins.find(id); it != instancedTwins.end())
            instancedTwin = it->second;
    }
    if (known) {  // seen before: its twins (or their refusal) again
        if (attach && twin && original)
            original->SetPrivateDataInterface(kMvrTwinGuid, twin.Get());
        if (attach && instancedTwin && original)
            original->SetPrivateDataInterface(kMvrInstancedTwinGuid, instancedTwin.Get());
        std::lock_guard guard(statsMutex);
        ++stats.created;
        ++stats.repeats;
        stats.attached += attach && (twin || instancedTwin) && original ? 1 : 0;
        inProbe = false;
        return;
    }
    // Instancing's twin wherever the device can: the way itself on other GPUs, the fallback on NVIDIA's.
    if (attach && instancedUsable)
        instancedTwin = make_instanced(device, code, size, id);
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const dxbc::SecondView sv = dxbc::add_second_view(code, size);
    const double convertMs = ms_since(start);
    int status = 0;
    double nvapiMs = 0;
    bool tried = false, created = false;
    if (!sv.bytecode.empty() && nvapiUsable) {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        status = nvapi::create_second_view_shader(device, sv, &twin);
        nvapiMs = ms_since(t);
        tried = true;
        created = status == 0 && twin;
        if (!created)
            twin.Reset();
    }
    {
        std::lock_guard guard(twinMutex);
        twins[id] = twin;
        instancedTwins[id] = instancedTwin;
    }
    if (attach && twin && original)
        original->SetPrivateDataInterface(kMvrTwinGuid, twin.Get());
    if (attach && instancedTwin && original)
        original->SetPrivateDataInterface(kMvrInstancedTwinGuid, instancedTwin.Get());
    if (dump)
        save(code, size);
    {
        std::lock_guard guard(statsMutex);
        ++stats.created;
        stats.attached += attach && (twin || instancedTwin) && original ? 1 : 0;
        stats.convertMs += convertMs;
        stats.maxConvertMs = std::max(stats.maxConvertMs, convertMs);
        stats.nvapiMs += nvapiMs;
        if (sv.bytecode.empty())
            ++stats.refused[sv.error];
        else
            ++stats.converted;
        if (tried)
            ++(created ? stats.nvapiCreated : stats.nvapiFailed);
        if ((sv.bytecode.empty() || (tried && !created)) && failuresLogged < 8) {
            ++failuresLogged;
            uint32_t name[2] = {};
            std::memcpy(name, &id, 8);
            simqvfr::logf("lmu mvr probe: vertex shader %08x%08x (%zu bytes): %s", name[0], name[1], size,
                          sv.bytecode.empty() ? sv.error.c_str() : nvapi::status_name(status));
        }
    }
    inProbe = false;
}

std::atomic<uint64_t> shaderGeneration{0};

// The game's device points at a vtable copy with our shader creation (engine/object_vtable.h): d3d11.dll's code stays
// as it is. D3D11's device creation is hooked only from xrCreateInstance to xrCreateSession (the game creates its first
// shaders before its session), then removed.
// Every device made while creation is hooked gets a copy of its own: another tool in the process may make one first
// (an overlay's throwaway device and swapchain, to find Present: issue 29, OpenKneeboard), and the game's is known only
// at xrCreateSession.
int hookedCount = 0;                  // under hookMutex
std::mutex hookMutex;
HookedDevice* sessionHook = nullptr;  // the session's device's, once known (xrCreateSession)
void* deviceCreation[2] = {};          // D3D11CreateDevice, D3D11CreateDeviceAndSwapChain while hooked

HRESULT STDMETHODCALLTYPE create_vertex_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                               ID3D11ClassLinkage* linkage, ID3D11VertexShader** shader) {
    const HRESULT hr = currentHook->vertex(device, code, size, linkage, shader);
    if (SUCCEEDED(hr) && code && size && shader && *shader && dxbc::checksum_ok(static_cast<const uint8_t*>(code), size)) {
        const UINT vectors = dxbc::constant_buffer_vectors(static_cast<const uint8_t*>(code), size, 0);  // 0: none
        (*shader)->SetPrivateData(kCb0VectorsGuid, sizeof(vectors), &vectors);
        tag_tint_rows(*shader, code, size);
    }
    if (SUCCEEDED(hr) && code && size && !inProbe)
        examine(device, static_cast<const uint8_t*>(code), size, shader ? *shader : nullptr);
    uint32_t checksum[4];
    if (SUCCEEDED(hr) && markChecksums && !inProbe && shader && *shader && dxbc_checksum(code, size, checksum))
        (*shader)->SetPrivateData(kShaderChecksumGuid, sizeof(checksum), checksum);  // the overlay trace's names
    // The lens mask's and the VR UI panel's: their draws handled at the d3d11 level (mvr_pass.cpp, R6).
    if (const VsRole role = SUCCEEDED(hr) && !inProbe && shader && *shader ? vs_role(code, size) : VsRole::none;
        role != VsRole::none) {
        const UINT value = static_cast<UINT>(role);
        (*shader)->SetPrivateData(kVsRoleGuid, sizeof(value), &value);
        std::lock_guard guard(statsMutex);
        ++(role == VsRole::lensMask ? stats.lensMasks : stats.vruiPanels);
    }
    // Other cars' motion vectors: where it reads its worldMatrix (once per distinct bytecode).
    if (SUCCEEDED(hr) && markWorldMatrix && !inProbe && shader && *shader && code && size) {
        const uint64_t id = id_of(static_cast<const uint8_t*>(code), size);
        WorldPlace at;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = worldSlots.find(id); it != worldSlots.end()) {
                at = it->second;
                seen = true;
            }
        }
        if (!seen) {
            UINT slot = 0, offset = 0;
            if (world_matrix_slot(code, size, slot, offset)) {
                at.slot = slot;
                at.offset = offset;
                UINT view = 0, viewProj = 0;
                if (view_matrices_place(code, size, slot, view, viewProj)) {
                    at.view = view;
                    at.viewProj = viewProj;
                }
                UINT omni[4];
                if (omni_lights_place(code, size, omni))
                    std::memcpy(at.omni, omni, sizeof(omni));
            }
            at.normalRows = dxbc::vertex_normal_rows(static_cast<const uint8_t*>(code), size);
            std::lock_guard guard(twinMutex);
            worldSlots[id] = at;
        }
        if (at.slot != ~0u) {
            const UINT value[2] = {at.slot, at.offset};
            (*shader)->SetPrivateData(kVsWorldMatrixGuid, sizeof(value), value);
            if (at.view != ~0u) {
                const UINT views[2] = {at.view, at.viewProj};
                (*shader)->SetPrivateData(kVsViewMatricesGuid, sizeof(views), views);
            }
            if (at.omni[0] != ~0u)
                (*shader)->SetPrivateData(kVsOmniLightsGuid, sizeof(at.omni), at.omni);
        }
        if (at.normalRows) {
            const UINT one = 1;
            (*shader)->SetPrivateData(kVsGameNormalGuid, sizeof(one), &one);
        }
    }
    // The SCS games' focus replays: a full-screen pass's shader that turns its vertex into screen pixels gets its twin
    // reading the vertex at the focus box's place on the eye's screen (dxbc::add_position_remap, scs corner_focus.cpp).
    if (SUCCEEDED(hr) && positionTwins.load(std::memory_order_relaxed) && !inProbe && shader && *shader && code && size) {
        const dxbc::PositionRemap pr = dxbc::add_position_remap(static_cast<const uint8_t*>(code), size);
        if (!pr.bytecode.empty() && pr.rectRow == 0 && pr.sizeRow >= 0) {
            Microsoft::WRL::ComPtr<ID3D11VertexShader> twin;
            inProbe = true;
            const HRESULT th = currentHook->vertex(device, pr.bytecode.data(), pr.bytecode.size(), nullptr, &twin);
            inProbe = false;
            if (SUCCEEDED(th) && twin) {
                (*shader)->SetPrivateDataInterface(kFocusPositionTwinGuid, twin.Get());
                const int rows[2] = {pr.rectRow, pr.sizeRow};
                (*shader)->SetPrivateData(kFocusPositionRowsGuid, sizeof(rows), rows);
                std::lock_guard guard(statsMutex);
                ++stats.positionTwins;
            }
        }
    }
    if (SUCCEEDED(hr) && !inProbe && shader)
        tag_cb_rows(*shader, code, size);
    if (SUCCEEDED(hr))  // after its twin is attached: a lookup that sees the new count sees the twin too
        shaderGeneration.fetch_add(1, std::memory_order_release);
    return hr;
}

// An input layout with per-instance data (instancing draws every instance twice, the instanced twin reading the game's
// as instance >> 1): its twin with every per-instance step rate doubled, so a pair reads its instance's data, made from
// the same shader bytecode and attached for mvr_pass's doubled draws.
HRESULT STDMETHODCALLTYPE create_input_layout(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                                              const void* code, SIZE_T size, ID3D11InputLayout** layout) {
    const HRESULT hr = currentHook->layout(device, elements, count, code, size, layout);
    if (FAILED(hr) || !layout || !*layout || !attach || inProbe)
        return hr;
    bool perInstance = false;
    for (UINT i = 0; elements && i < count; ++i)
        perInstance = perInstance || (elements[i].InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA &&
                                      elements[i].InstanceDataStepRate > 0);
    // Every layout marked with its kind, twinned or not (a doubled draw draws the eye alone with one it can't double).
    const UINT kind = perInstance ? kMvrLayoutPerInstance : kMvrLayoutPerVertex;
    (*layout)->SetPrivateData(kMvrLayoutKindGuid, sizeof(kind), &kind);
    if (perInstance)
        layoutsToCheck.store(true, std::memory_order_release);
    layoutGeneration.fetch_add(1, std::memory_order_release);
    if (!elements)
        return hr;
    log_support(device, "first input layout");  // a layout may come before the first vertex shader
    if (!instancedUsable)
        return hr;
    {
        std::lock_guard guard(statsMutex);
        ++stats.layouts;
    }
    if (!perInstance)
        return hr;
    std::vector<D3D11_INPUT_ELEMENT_DESC> doubled(elements, elements + count);
    for (D3D11_INPUT_ELEMENT_DESC& e : doubled)
        if (e.InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA)
            e.InstanceDataStepRate *= 2;  // 0 (never steps) stays 0
    Microsoft::WRL::ComPtr<ID3D11InputLayout> twin;
    if (SUCCEEDED(currentHook->layout(device, doubled.data(), count, code, size, &twin)) && twin) {
        (*layout)->SetPrivateDataInterface(kMvrInstancedLayoutGuid, twin.Get());
        perInstanceLayouts.fetch_add(1, std::memory_order_release);
        std::lock_guard guard(statsMutex);
        ++stats.instancedLayouts;
    }
    return hr;
}

// YEBIS's copy and composite marked with their role (yebis_shaders.h), for the focus post (mvr_pass.cpp, focus_post.h).
HRESULT STDMETHODCALLTYPE create_pixel_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                              ID3D11ClassLinkage* linkage, ID3D11PixelShader** shader) {
    const HRESULT hr = currentHook->pixel(device, code, size, linkage, shader);
    if (FAILED(hr) || !shader || !*shader)
        return hr;
    if (code && size && dxbc::checksum_ok(static_cast<const uint8_t*>(code), size)) {
        const UINT vectors = dxbc::constant_buffer_vectors(static_cast<const uint8_t*>(code), size, 0);  // 0: none
        (*shader)->SetPrivateData(kCb0VectorsGuid, sizeof(vectors), &vectors);
        tag_tint_rows(*shader, code, size);
    }
    const YebisRole role = noRoles ? YebisRole::none : yebis_role(code, size);
    if (role != YebisRole::none) {
        const UINT value = static_cast<UINT>(role);
        (*shader)->SetPrivateData(kYebisRoleGuid, sizeof(value), &value);
        std::lock_guard guard(statsMutex);
        ++(role == YebisRole::copy ? stats.yebisCopies : role == YebisRole::composite ? stats.yebisComposites : stats.finalBlits);
        if (role == YebisRole::copy)
            yebisCopiesMarked.fetch_add(1, std::memory_order_relaxed);
        else if (role != YebisRole::composite)
            finalBlitsMarked.fetch_add(1, std::memory_order_relaxed);
    }
    if (markChecksums) {  // the focus post's diagnostics (lmu_focus_replay): which shaders the post-processing runs
        uint32_t checksum[4];
        if (dxbc_checksum(code, size, checksum))
            (*shader)->SetPrivateData(kShaderChecksumGuid, sizeof(checksum), checksum);
    }
    tag_cb_rows(*shader, code, size);
    if (code && size >= 20) {  // its id, for the logs and the SCS replay switches (scs_replay_skip_ps)
        uint32_t id[2];
        std::memcpy(id, static_cast<const uint8_t*>(code) + 4, sizeof(id));
        const uint64_t value = static_cast<uint64_t>(id[0]) << 32 | id[1];
        (*shader)->SetPrivateData(kPixelIdGuid, sizeof(value), &value);
        uint64_t rows[64];  // the rows of cb0 it reads by a fixed index (the SCS focus rules write only those as matrices)
        if (dxbc::constant_buffer_static_rows(static_cast<const uint8_t*>(code), size, 0, rows))
            (*shader)->SetPrivateData(kCb0StaticRowsGuid, sizeof(rows), rows);
    }
    // Night car lighting (car_light.h): a car body's lacquer shader marked (once per distinct bytecode).
    if (attach && makeSlotTwins && !inProbe && role == YebisRole::none && code && size) {
        const uint64_t id = id_of(static_cast<const uint8_t*>(code), size);
        bool paint = false, seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = paintShaders.find(id); it != paintShaders.end()) {
                paint = it->second;
                seen = true;
            }
        }
        if (!seen) {
            paint = paint_shader(code, size);
            std::lock_guard guard(twinMutex);
            paintShaders[id] = paint;
        }
        if (paint) {
            const UINT one = 1;
            (*shader)->SetPrivateData(kPsPaintGuid, sizeof(one), &one);
        }
    }
    // Every pixel shader too (the SCS games' GPU hang: an Aftermath dump names the hung shader by its bytecode's hash).
    if (dump && code)
        save(static_cast<const uint8_t*>(code), size, "PS");
    // Texture sharpening (mvr_pass.cpp): the mip bias twin, one per distinct bytecode, made when it is first seen.
    if (attach && makeBiasTwins && !inProbe && role == YebisRole::none && code && size) {
        const auto* bytes = static_cast<const uint8_t*>(code);
        const uint64_t id = id_of(bytes, size);
        Microsoft::WRL::ComPtr<ID3D11PixelShader> twin;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = biasTwins.find(id); it != biasTwins.end()) {
                twin = it->second;
                seen = true;
            }
        }
        std::string refusedWhy;
        bool failed = false;
        if (!seen) {
            const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(bytes, size);
            if (b.bytecode.empty())
                refusedWhy = b.error;
            else if (FAILED(currentHook->pixel(device, b.bytecode.data(), b.bytecode.size(), nullptr, &twin)))
                failed = true;
            std::lock_guard guard(twinMutex);
            biasTwins[id] = twin;
        }
        if (twin)
            (*shader)->SetPrivateDataInterface(kMvrMipBiasTwinGuid, twin.Get());
        std::lock_guard guard(statsMutex);
        ++stats.pixelCreated;
        stats.pixelRepeats += seen ? 1 : 0;
        stats.pixelTwinned += twin ? 1 : 0;
        stats.pixelFailed += failed ? 1 : 0;
        if (!refusedWhy.empty())
            ++stats.pixelRefused[refusedWhy];
    }
    // The SCS games' scene draws: a pixel shader that loads the targets at its own pixel through a projected screen
    // position gets the twin reading SV_Position there (dxbc::add_own_pixel_loads), one per distinct bytecode.
    if (ownLoadsTwins.load(std::memory_order_relaxed) && !inProbe && code && size) {
        const auto* bytes = static_cast<const uint8_t*>(code);
        const uint64_t id = id_of(bytes, size);
        Microsoft::WRL::ComPtr<ID3D11PixelShader> twin;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = ownLoadsByCode.find(id); it != ownLoadsByCode.end()) {
                twin = it->second;
                seen = true;
            }
        }
        if (!seen) {
            const dxbc::OwnPixelLoads o = dxbc::add_own_pixel_loads(bytes, size);
            if (!o.bytecode.empty() && FAILED(currentHook->pixel(device, o.bytecode.data(), o.bytecode.size(), nullptr, &twin)))
                twin.Reset();
            std::lock_guard guard(twinMutex);
            ownLoadsByCode[id] = twin;
        }
        if (twin) {
            (*shader)->SetPrivateDataInterface(kOwnPixelLoadsTwinGuid, twin.Get());
            std::lock_guard guard(statsMutex);
            ++stats.ownLoadsTwins;
        }
    }
    // Other cars' motion vectors (lmu_car_vectors): the slot twin, and the slot twin of the mip bias twin, one each per
    // distinct bytecode, made when first seen.
    if (attach && makeSlotTwins && !inProbe && role == YebisRole::none && code && size) {
        const auto* bytes = static_cast<const uint8_t*>(code);
        const uint64_t id = id_of(bytes, size);
        std::pair<Microsoft::WRL::ComPtr<ID3D11PixelShader>, Microsoft::WRL::ComPtr<ID3D11PixelShader>> pair;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = slotTwins.find(id); it != slotTwins.end()) {
                pair = it->second;
                seen = true;
            }
        }
        std::string refusedWhy;
        int failed = 0;
        bool normal = false, ao = false, detail = false;
        if (!seen) {
            dxbc::SlotOutputOptions options;
            if (makeSlotNormals) {
                options.normalReg = 2;  // night car lighting: the game's normal beside the slot
                options.aoResource = ao_texture_register(code, size);  // and its baked occlusion in the w
                options.aoComponent = 1;
                options.detailReg = 3;  // and the normal its normal maps bent
                options.detailResource = detail_texture_register(code, size);
            }
            const dxbc::SlotOutput s = dxbc::add_slot_output(bytes, size, options);
            if (s.bytecode.empty())
                refusedWhy = s.error;
            else if (FAILED(currentHook->pixel(device, s.bytecode.data(), s.bytecode.size(), nullptr, &pair.first)))
                ++failed;
            normal = s.normal && pair.first;
            ao = normal && s.ao;
            detail = normal && s.detail;
            if (makeBiasTwins) {
                const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(bytes, size);
                const dxbc::SlotOutput sb = b.bytecode.empty()
                                                ? dxbc::SlotOutput{}
                                                : dxbc::add_slot_output(b.bytecode.data(), b.bytecode.size(), options);
                if (!sb.bytecode.empty() &&
                    FAILED(currentHook->pixel(device, sb.bytecode.data(), sb.bytecode.size(), nullptr, &pair.second)))
                    ++failed;
                normal = normal && (sb.bytecode.empty() || sb.normal);
                ao = ao && normal && (sb.bytecode.empty() || sb.ao);
                detail = detail && normal && (sb.bytecode.empty() || sb.detail);
            }
            std::lock_guard guard(twinMutex);
            slotTwins[id] = pair;
            slotNormals[id] = normal;
            slotAos[id] = ao;
            slotDetails[id] = detail;
        } else {
            std::lock_guard guard(twinMutex);
            normal = slotNormals[id];
            ao = slotAos[id];
            detail = slotDetails[id];
        }
        const UINT one = 1;
        if (normal)
            (*shader)->SetPrivateData(kPsSlotNormalGuid, sizeof(one), &one);
        if (ao)
            (*shader)->SetPrivateData(kPsSlotAoGuid, sizeof(one), &one);
        if (detail)
            (*shader)->SetPrivateData(kPsSlotDetailGuid, sizeof(one), &one);
        if (makeSlotNormals) {  // night car lighting's headlights: where it reads its spotlights
            UINT spots[5];
            if (spots_place(code, size, spots))
                (*shader)->SetPrivateData(kPsSpotsGuid, sizeof(spots), spots);
        }
        if (pair.first)
            (*shader)->SetPrivateDataInterface(kMvrSlotTwinGuid, pair.first.Get());
        if (pair.second)
            (*shader)->SetPrivateDataInterface(kMvrSlotBiasTwinGuid, pair.second.Get());
        std::lock_guard guard(statsMutex);
        stats.slotTwinned += pair.first ? 1 : 0;
        stats.slotBiasTwinned += pair.second ? 1 : 0;
        stats.slotFailed += static_cast<uint64_t>(failed);
        stats.slotNormals += normal ? 1 : 0;
        stats.slotAos += ao ? 1 : 0;
        stats.slotDetails += detail ? 1 : 0;
        if (!refusedWhy.empty())
            ++stats.slotRefused[refusedWhy];
    }
    pixelGeneration.fetch_add(1, std::memory_order_release);  // after its twin is attached (as for vertex shaders)
    return hr;
}

// Each hooked device's entries: the call goes on with that device's own originals (currentHook).
struct HookScope {
    const HookedDevice* was;
    explicit HookScope(int i) : was(currentHook) { currentHook = &hookedDevices[i]; }
    ~HookScope() { currentHook = was; }
};
template <int I>
HRESULT STDMETHODCALLTYPE input_layout_entry(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                                             const void* code, SIZE_T size, ID3D11InputLayout** layout) {
    HookScope scope(I);
    return create_input_layout(device, elements, count, code, size, layout);
}
std::atomic<MvrShaderObserver> shaderObserver{nullptr};  // mvr_probe_shader_observer
template <int I>
HRESULT STDMETHODCALLTYPE vertex_shader_entry(ID3D11Device* device, const void* code, SIZE_T size,
                                              ID3D11ClassLinkage* linkage, ID3D11VertexShader** shader) {
    HookScope scope(I);
    const HRESULT hr = create_vertex_shader(device, code, size, linkage, shader);
    if (const MvrShaderObserver o = shaderObserver.load(std::memory_order_acquire); o && SUCCEEDED(hr) && shader && *shader)
        o(false, code, size, *shader);
    return hr;
}
template <int I>
HRESULT STDMETHODCALLTYPE pixel_shader_entry(ID3D11Device* device, const void* code, SIZE_T size,
                                             ID3D11ClassLinkage* linkage, ID3D11PixelShader** shader) {
    HookScope scope(I);
    const HRESULT hr = create_pixel_shader(device, code, size, linkage, shader);
    if (const MvrShaderObserver o = shaderObserver.load(std::memory_order_acquire); o && SUCCEEDED(hr) && shader && *shader)
        o(true, code, size, *shader);
    return hr;
}
#define SIM_QVFR_ENTRIES(fn)                                                                                                {reinterpret_cast<void*>(&fn<0>), reinterpret_cast<void*>(&fn<1>), reinterpret_cast<void*>(&fn<2>),                     reinterpret_cast<void*>(&fn<3>), reinterpret_cast<void*>(&fn<4>), reinterpret_cast<void*>(&fn<5>),                     reinterpret_cast<void*>(&fn<6>), reinterpret_cast<void*>(&fn<7>)}
void* const kLayoutEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(input_layout_entry);
void* const kVertexEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(vertex_shader_entry);
void* const kPixelEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(pixel_shader_entry);
#undef SIM_QVFR_ENTRIES

// `late`: at xrCreateSession, the session's device if none hooked at its creation (its earlier shaders not seen).
HookedDevice* hook_shaders(ID3D11Device* device, const char* when, bool late = false) {
    if (!device)
        return nullptr;
    std::lock_guard guard(hookMutex);
    // By address and copy: a released device's address may come back as another's (which doesn't point at the copy).
    for (int i = 0; i < hookedCount; ++i)
        if (hookedDevices[i].device == device && hookedDevices[i].vtable.installed())
            return &hookedDevices[i];
    if (hookedCount >= kMaxHookedDevices)
        return nullptr;
    HookedDevice& h = hookedDevices[hookedCount];
    const bool first = hookedCount == 0;
    // The entries land in h before the copy is published (ObjectVtable::install), so a call through it finds them.
    const bool ok = h.vtable.install(device, simqvfr::kD3D11DeviceSlots,
                                     {{kCreateInputLayoutSlot, kLayoutEntries[hookedCount], reinterpret_cast<void**>(&h.layout)},
                                      {kCreateVertexShaderSlot, kVertexEntries[hookedCount], reinterpret_cast<void**>(&h.vertex)},
                                      {kCreatePixelShaderSlot, kPixelEntries[hookedCount], reinterpret_cast<void**>(&h.pixel)}});
    if (ok) {
        h.device = device;
        ++hookedCount;
    }
    if (ok && late)  // its layouts made before now aren't marked: doubled draws look at the bound one
        layoutsToCheck.store(true, std::memory_order_release);
    simqvfr::logf("lmu mvr probe: input layout, vertex and pixel shader creation %s (%s, thread %lu; the device on a "
                  "vtable copy, %zu entries)",
                  ok ? (first ? "hooked" : "hooked on another device too") : "NOT hooked", when,
                  static_cast<unsigned long>(GetCurrentThreadId()), h.vtable.slots());
    return ok ? &h : nullptr;
}

void unhook_device_creation() {
    int removed = 0, hooked = 0;
    for (void*& target : deviceCreation)
        if (target) {
            ++hooked;
            removed += MH_RemoveHook(target) == MH_OK ? 1 : 0;
            target = nullptr;
        }
    if (hooked)
        simqvfr::logf("lmu mvr probe: device creation unhooked (%d of %d)", removed, hooked);
}

HRESULT WINAPI create_device(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
                             const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk, ID3D11Device** device,
                             D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    const HRESULT hr = originalCreateDevice(adapter, type, software, flags, levels, count, sdk, device, level, context);
    if (SUCCEEDED(hr) && device && *device)
        hook_shaders(*device, "at D3D11CreateDevice");
    return hr;
}

HRESULT WINAPI create_device_and_swap_chain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
                                            const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk,
                                            const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain,
                                            ID3D11Device** device, D3D_FEATURE_LEVEL* level,
                                            ID3D11DeviceContext** context) {
    const HRESULT hr = originalCreateDeviceAndSwapChain(adapter, type, software, flags, levels, count, sdk, desc,
                                                        swapChain, device, level, context);
    if (SUCCEEDED(hr) && device && *device)
        hook_shaders(*device, "at D3D11CreateDeviceAndSwapChain");
    return hr;
}

}  // namespace

void mvr_probe_position_twins(bool on) { positionTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_own_pixel_loads(bool on) { ownLoadsTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_tint_rows(bool on) { tintRows.store(on, std::memory_order_relaxed); }
void mvr_probe_cb_rows(bool on) { cbRows.store(on, std::memory_order_relaxed); }
void mvr_probe_shader_observer(MvrShaderObserver observer) { shaderObserver.store(observer, std::memory_order_release); }

bool mvr_probe_install(const wchar_t* ini, bool attachTwins, bool nameShaders) {
    dump = ini && GetPrivateProfileIntW(L"experiment", L"lmu_mvr_dump", 0, ini) != 0;
    attach = attachTwins;
    // Texture sharpening's twins only when it's on at launch (as its hook, qvfr_frame.cpp install_mvr).
    makeBiasTwins = attach && ini && simqvfr::read_dlss_settings(ini).textureSharpening != 0;
    {  // other cars' motion: as the adapter decides it (games/lmu/adapter.cpp): the player's [dlss] car_vectors with
       // DLSS on, or the diagnostics' lmu_car_track / lmu_car_vectors above 0
        const simqvfr::DlssSettings player = ini ? simqvfr::read_dlss_settings(ini) : simqvfr::DlssSettings{};
        // (DLSS on, or frame generation's vectors with it off: dlss_flow_key.h)
        const bool playerCars =
            (player.on || simqvfr::framegen_wanted(ini)) && player.carVectors && !dlss_flow_replaces_cars(ini);
        const int track = ini ? static_cast<int>(GetPrivateProfileIntW(L"experiment", L"lmu_car_track", 0, ini)) : 0;
        const int slots = ini ? static_cast<int>(GetPrivateProfileIntW(L"experiment", L"lmu_car_vectors", 0, ini)) : 0;
        // Every vertex shader's worldMatrix, viewMatrix and viewProjMatrix places, whatever the cars: DLSS's camera on any
        // game build comes from the same buffer (view_pair.h), and DLSS can be turned on live (one reflection per distinct
        // bytecode, ~70 in a session).
        markWorldMatrix = attach;
        // Night car lighting on at launch needs the slots too (car_light.h): they say which pixels are cars'. Off for
        // the run while the optical flow takes the cars' motion (engine/flow_cars.h).
        const bool carLight = ini && simqvfr::read_car_lighting_for_run(ini).on;
        makeSlotTwins = attach && ini && (slots > 0 || playerCars || carLight);
        makeSlotNormals = makeSlotTwins && carLight;
        (void)track;
    }
    forceInstanced = ini && GetPrivateProfileIntW(L"experiment", L"multi_view_software", 0, ini) != 0;
    noRoles = ini && GetPrivateProfileIntW(L"experiment", L"lmu_mvr_no_checksums", 0, ini) != 0;
    if (noRoles)
        simqvfr::log_line("lmu mvr probe: lmu_mvr_no_checksums=1: no YEBIS shader known by its checksum; the copy, "
                          "composite and final blit by their bindings");
    markChecksums =
        attach && (nameShaders || (ini && GetPrivateProfileIntW(L"experiment", L"lmu_focus_replay", 0, ini) != 0));
    underRenderDoc = GetModuleHandleW(L"renderdoc.dll") != nullptr;
    if (!simqvfr::minhook_ready("lmu mvr probe", "; probe off"))
        return false;
    const bool device = MH_CreateHookApiEx(L"d3d11.dll", "D3D11CreateDevice", reinterpret_cast<void*>(&create_device),
                                           reinterpret_cast<void**>(&originalCreateDevice), &deviceCreation[0]) == MH_OK &&
                        MH_EnableHook(deviceCreation[0]) == MH_OK;
    const bool chain = MH_CreateHookApiEx(L"d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                                          reinterpret_cast<void*>(&create_device_and_swap_chain),
                                          reinterpret_cast<void**>(&originalCreateDeviceAndSwapChain),
                                          &deviceCreation[1]) == MH_OK &&
                       MH_EnableHook(deviceCreation[1]) == MH_OK;
    simqvfr::logf("lmu mvr probe: on (%s)%s%s%s; device creation %s%s",
                  attach ? "each shader's twin attached for lmu_mvr" : "log only",
                  forceInstanced ? "; instancing, not NVIDIA's multi-view rendering (multi_view_software=1)" : "",
                  dump ? (markChecksums ? ", vertex and pixel shaders dumped to logs\\shaders" : ", shaders dumped to logs\\shaders")
                       : "",
                  markChecksums ? "; shaders named by checksum for the log's traces" : "",
                  device && chain ? "hooked" : "not hooked (the session's device instead)",
                  underRenderDoc ? "; under RenderDoc" : "");
    return true;
}

void mvr_probe_device(ID3D11Device* device) {
    unhook_device_creation();
    log_support(device, "xrCreateSession");
    int before = 0, index = -1;
    {
        std::lock_guard guard(hookMutex);
        before = hookedCount;
        for (int i = 0; i < hookedCount; ++i)
            if (hookedDevices[i].device == device && hookedDevices[i].vtable.installed())
                index = i;
    }
    if (index >= 0) {
        sessionHook = &hookedDevices[index];
        if (before > 1)
            simqvfr::logf("lmu mvr probe: the session's device is number %d of the %d created (another tool's made "
                          "before or beside it): its shaders seen from its creation",
                          index + 1, before);
        return;
    }
    if (before)
        simqvfr::log_line("lmu mvr probe: the session's device isn't one of those created while hooked: its shaders "
                          "aren't seen");
    sessionHook = hook_shaders(device, "at xrCreateSession: shaders created before it aren't seen", true);
}

void mvr_probe_frame_end() {
    // The device's vtable is d3d11's and never changes (unlike the context's): its pointer replaced means another tool.
    static bool copyLostLogged = false;
    if (sessionHook && !copyLostLogged && !sessionHook->vtable.installed()) {
        copyLostLogged = true;
        simqvfr::log_line("lmu mvr probe: the device's vtable pointer was replaced since (another tool?): vertex shaders "
                          "created from now on get no twin");
    }
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    std::lock_guard guard(statsMutex);
    if (stats.created == loggedCreated || now.QuadPart - lastLogQpc < 5 * freq.QuadPart)
        return;
    loggedCreated = stats.created;
    lastLogQpc = now.QuadPart;
    std::string refused, instancedRefused;
    for (const auto& [why, n] : stats.refused)
        refused += (refused.empty() ? "" : ", ") + why + " x" + std::to_string(n);
    for (const auto& [why, n] : stats.instancedRefused)
        instancedRefused += (instancedRefused.empty() ? "" : ", ") + why + " x" + std::to_string(n);
    const double n = stats.created ? static_cast<double>(stats.created) : 1.0;
    const double tried = static_cast<double>(stats.nvapiCreated + stats.nvapiFailed);
    double instancedTried = static_cast<double>(stats.instancedConverted);
    for (const auto& [why, count] : stats.instancedRefused)
        instancedTried += static_cast<double>(count);
    simqvfr::logf("lmu mvr probe: %llu vertex shaders created (%llu distinct), %llu converted%s%s%s; NVAPI created %llu, "
                  "failed %llu; instanced twins %llu converted%s%s%s, %llu created, %llu failed (%.3f ms avg); %llu game "
                  "shaders given twins; input layouts %llu (%llu with per-instance data, twinned); conversion %.3f ms avg "
                  "(max %.3f), NVAPI creation %.3f ms avg%s; YEBIS's copy and composite pixel shaders marked %llu and %llu "
                  "times",
                  static_cast<unsigned long long>(stats.created),
                  static_cast<unsigned long long>(stats.created - stats.repeats),
                  static_cast<unsigned long long>(stats.converted),
                  refused.empty() ? "" : " (refused: ", refused.c_str(), refused.empty() ? "" : ")",
                  static_cast<unsigned long long>(stats.nvapiCreated), static_cast<unsigned long long>(stats.nvapiFailed),
                  static_cast<unsigned long long>(stats.instancedConverted),
                  instancedRefused.empty() ? "" : " (refused: ", instancedRefused.c_str(), instancedRefused.empty() ? "" : ")",
                  static_cast<unsigned long long>(stats.instancedCreated),
                  static_cast<unsigned long long>(stats.instancedFailed),
                  instancedTried > 0 ? stats.instancedMs / instancedTried : 0.0,
                  static_cast<unsigned long long>(stats.attached), static_cast<unsigned long long>(stats.layouts),
                  static_cast<unsigned long long>(stats.instancedLayouts), stats.convertMs / n, stats.maxConvertMs,
                  tried > 0 ? stats.nvapiMs / tried : 0.0,
                  dump ? (", " + std::to_string(stats.dumped) + " dumped").c_str() : "",
                  static_cast<unsigned long long>(stats.yebisCopies), static_cast<unsigned long long>(stats.yebisComposites));
    if (stats.pixelCreated) {
        std::string pixelRefused;
        for (const auto& [why, count] : stats.pixelRefused)
            pixelRefused += (pixelRefused.empty() ? "" : ", ") + why + " x" + std::to_string(count);
        simqvfr::logf("lmu mvr probe: %llu pixel shaders created (%llu distinct), %llu given a mip bias twin (texture "
                      "sharpening)%s%s%s, %llu twins not created",
                      static_cast<unsigned long long>(stats.pixelCreated),
                      static_cast<unsigned long long>(stats.pixelCreated - stats.pixelRepeats),
                      static_cast<unsigned long long>(stats.pixelTwinned), pixelRefused.empty() ? "" : " (refused: ",
                      pixelRefused.c_str(), pixelRefused.empty() ? "" : ")",
                      static_cast<unsigned long long>(stats.pixelFailed));
    }
    if (makeSlotTwins) {
        std::string slotWhy;
        for (const auto& [why, count] : stats.slotRefused)
            slotWhy += (slotWhy.empty() ? "" : ", ") + why + " x" + std::to_string(count);
        simqvfr::logf("lmu mvr probe: car slots: %llu pixel shaders given a slot twin, %llu a slot twin of their mip bias "
                      "twin%s%s%s, %llu not created; %llu of the twins write the game's normal, %llu its baked occlusion "
                      "too, %llu its bent normal (night car lighting)",
                      static_cast<unsigned long long>(stats.slotTwinned),
                      static_cast<unsigned long long>(stats.slotBiasTwinned), slotWhy.empty() ? "" : " (refused: ",
                      slotWhy.c_str(), slotWhy.empty() ? "" : ")", static_cast<unsigned long long>(stats.slotFailed),
                      static_cast<unsigned long long>(stats.slotNormals), static_cast<unsigned long long>(stats.slotAos),
                      static_cast<unsigned long long>(stats.slotDetails));
    }
}

bool mvr_probe_usable() { return attach && (nvapiUsable || instancedUsable); }

MvrBackend mvr_probe_backend() {
    return !attach ? MvrBackend::none
           : nvapiUsable ? MvrBackend::nvapi
           : instancedUsable ? MvrBackend::instanced
                             : MvrBackend::none;
}

bool mvr_probe_instanced() { return attach && instancedUsable; }

uint64_t mvr_probe_instanced_layouts() { return perInstanceLayouts.load(std::memory_order_acquire); }
bool mvr_probe_layouts_to_check() { return layoutsToCheck.load(std::memory_order_acquire); }
uint64_t mvr_probe_layout_generation() { return layoutGeneration.load(std::memory_order_acquire); }

const char* mvr_backend_name(MvrBackend backend) {
    return backend == MvrBackend::nvapi       ? "NVIDIA's multi-view rendering"
           : backend == MvrBackend::instanced ? "instancing (each draw twice, the vertex shader picking the viewport)"
                                              : "none";
}

MvrProbeStats mvr_probe_stats() {
    std::lock_guard guard(statsMutex);
    return stats;
}

uint64_t mvr_probe_yebis_copies() { return yebisCopiesMarked.load(std::memory_order_relaxed); }
uint64_t mvr_probe_final_blits() { return finalBlitsMarked.load(std::memory_order_relaxed); }

uint64_t mvr_shader_generation() { return shaderGeneration.load(std::memory_order_acquire); }
uint64_t mvr_pixel_shader_generation() { return pixelGeneration.load(std::memory_order_acquire); }

bool mvr_world_matrix_place(const void* code, size_t size, unsigned& slot, unsigned& offset) {
    UINT s = 0, o = 0;
    if (!code || !size || !world_matrix_slot(code, size, s, o))
        return false;
    slot = s;
    offset = o;
    return true;
}

}  // namespace simqvfr::mvs
