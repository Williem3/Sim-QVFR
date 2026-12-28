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
#include <intrin.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "code_patch.h"
#include "dlss_settings.h"
#include "dxbc_patch.h"
#include "framegen_wanted.h"
#include "nvapi_gpus.h"
#include "nvapi_stereo.h"
#include "object_vtable.h"
#include "texture_widen.h"
#include "../dev_build.h"
#include "../log.h"
#include "../quad/car_lighting.h"
#include "../games/lmu/dlss_flow_key.h"
#include "MinHook.h"
#include "../mod_api/mod_multi_view.hpp"

namespace simqvfr::mvs {
namespace {
// A DXBC container's checksum words (the 16 bytes from offset 4: RenderDoc's shader hash), none if it isn't one. What
// the service names each game shader with (sqvfr::kShaderChecksum); which shader is which is the mod's own list.
bool dxbc_checksum(const void* code, size_t size, uint32_t (&out)[4]) {
    const auto* b = static_cast<const unsigned char*>(code);
    if (!b || size < 20 || std::memcmp(b, "DXBC", 4) != 0)
        return false;
    std::memcpy(out, b + 4, 16);
    return true;
}
constexpr GUID kShaderChecksumGuid = sqvfr::kShaderChecksum;

namespace dxbc = simqvfr::dxbc;
// The SDK's promise (mod_multi_view.hpp): the twins read their remap from the slot it names, view 0 in viewport 0 and
// view 1 in viewport 1.
static_assert(dxbc::SecondViewOptions{}.cbSlot == sqvfr::kMultiViewRemapSlot &&
                  dxbc::InstancedViewOptions{}.cbSlot == sqvfr::kMultiViewRemapSlot &&
                  dxbc::SecondViewOptions{}.mask == 0x00020001 &&
                  dxbc::PixelPositionRemapOptions{}.cbSlot == sqvfr::kMultiViewPixelRemapSlot &&
                  dxbc::MsDimsOptions{}.cbSlot == sqvfr::kMultiViewPixelRemapSlot &&
                  dxbc::MsDimsOptions{}.firstRow == sqvfr::kMultiViewMsDimsFirstRow &&
                  dxbc::SampleScaleOptions{}.cbSlot == sqvfr::kMultiViewPixelRemapSlot &&
                  dxbc::SampleScaleOptions{}.firstRow == sqvfr::kMultiViewSampleScaleFirstRow &&
                  sqvfr::kMultiViewSampleScaleFirstRow * 16 == sizeof(sqvfr::MultiViewPixelConstants),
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
// Texture widening (texture_widen.h): ID3D11Device::CreateTexture2D, and ID3D11Device3::CreateTexture2D1 (ID3D11Device
// 43 entries, Device1 7 more, Device2 4, then Device3's first). Replaced only once a rule is first set.
constexpr int kCreateTexture2DSlot = 5, kCreateTexture2D1Slot = 54;

CreateDeviceFn originalCreateDevice = nullptr;
CreateDeviceAndSwapChainFn originalCreateDeviceAndSwapChain = nullptr;
// Each hooked device's own entries (hook_shaders): another tool's device may be made first, or wrap d3d11's.
struct HookedDevice {
    simqvfr::ObjectVtable vtable;
    ID3D11Device* device = nullptr;  // not referenced: compared only
    CreateInputLayoutFn layout = nullptr;
    CreateVertexShaderFn vertex = nullptr;
    CreatePixelShaderFn pixel = nullptr;
    bool late = false;  // hooked at xrCreateSession, not at its creation: the shaders made before not seen
    // Texture widening's entries (added to the copy when a rule is first set; null until then).
    std::atomic<simqvfr::widen::Create2DFn> texture2d{nullptr};
    std::atomic<simqvfr::widen::Create2D1Fn> texture2d1{nullptr};
    bool textureEntries = false;  // under hookMutex
    // Set before the device is published (hook_shaders, under hookMutex), read after.
    bool adopted = false;          // SQVFR_MVS_ADOPT_EXISTING_DEVICE: hooked at the game's first call on it
    int64_t hookedQpc = 0;         // when it was hooked (or adopted)
    char hookedClock[16] = {};     // the same as the log's local time (hh:mm:ss.mmm)
    // What was made on it since (its own creations through the service; the service's twins not counted).
    mutable std::atomic<uint64_t> vertexSeen{0}, pixelSeen{0}, layoutsSeen{0}, texturesSeen{0};
};
constexpr int kMaxHookedDevices = 8;
HookedDevice hookedDevices[kMaxHookedDevices];
// The device whose copy the call on this thread came through (set by its entry trampoline, hook_shaders).
thread_local const HookedDevice* currentHook = nullptr;
// Inside a hooked device's service on this thread (a copy's entry, or SQVFR_MVS_ADOPT_EXISTING_DEVICE's function hooks
// serving a call): every D3D11 creation it makes underneath (the original it calls, the twins, NVAPI's) reaches the
// function hooks with this set, and they pass it straight on. One call is served once, by one path.
thread_local int serving = 0;
// SQVFR_MVS_ADOPT_EXISTING_DEVICE's function hooks are in: a service reached inside another service on this thread (a
// wrapper device on a copy whose method calls its inner device, on a copy too) passes straight on, so the outer one is
// the call's only service. Off (the default): every copy's entry serves, as before.
std::atomic<bool> nestedPassOn{false};
bool nested_service() { return serving > 0 && nestedPassOn.load(std::memory_order_relaxed); }
// SQVFR_MVS_ADOPT_EXISTING_DEVICE's function hooks' originals (MinHook's trampolines: d3d11's own code; null with the
// option off). A call the function hooks serve goes on through them, not through the device's vtable entry: an entry
// another hooker overwrote leads to its code, which already ran before the call reached d3d11's function.
CreateInputLayoutFn realLayout = nullptr;
CreateVertexShaderFn realVertex = nullptr;
CreatePixelShaderFn realPixel = nullptr;
thread_local bool viaFunction = false;  // the service on this thread came from a function hook (FunctionScope)
struct FunctionScope {
    const bool was;
    FunctionScope() : was(viaFunction) { viaFunction = true; }
    ~FunctionScope() { viaFunction = was; }
};
struct Serving {
    Serving() { ++serving; }
    ~Serving() { --serving; }
};
// The original a service calls: the device's own vtable entry (through its copy), or d3d11's code (a function hook's).
CreateInputLayoutFn layout_original() { return viaFunction && realLayout ? realLayout : currentHook->layout; }
CreateVertexShaderFn vertex_original() { return viaFunction && realVertex ? realVertex : currentHook->vertex; }
CreatePixelShaderFn pixel_original() { return viaFunction && realPixel ? realPixel : currentHook->pixel; }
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
// [experiment] multi_view_force_nvidia=1 (development builds only): NVIDIA's where the driver has the two views on a card
// without RTX (a GTX 16), for testing there (mvr_backend_rule.h).
bool forceNvidia = false;
std::atomic<bool> nvapiUsable{false};
std::atomic<bool> instancedUsable{false};  // the device lets a vertex shader pick the viewport (D3D11_OPTIONS3)
std::atomic<uint64_t> perInstanceLayouts{0};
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
// The twins' remap slots (mvr_probe_remap_slots): set before the install, before any twin; the defaults otherwise.
std::atomic<uint32_t> vertexRemapSlot{sqvfr::kMultiViewRemapSlot};
std::atomic<uint32_t> pixelRemapSlot{sqvfr::kMultiViewPixelRemapSlot};
std::atomic<bool> installed{false};  // mvr_probe_install ran
std::atomic<bool> twinsMade{false};  // a game shader was examined for its twins (the slots are fixed from then on)
// A mod's pixel-position twins (SQVFR_MVS_PIXEL_POSITION_TWINS): pixel shaders that read SV_Position get the twin
// reading it remapped to the eye's screen (dxbc::add_pixel_position_remap), one per distinct bytecode, under twinMutex.
std::atomic<bool> pixelPositionTwins{false};
std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID3D11PixelShader>> pixelPositionByCode;
// A mod's MS-dims twins (SQVFR_MVS_MS_DIMS_TWINS): pixel shaders that ask a multisampled texture its size get the twin
// answering it from the pixel slot's buffer (dxbc::add_ms_dims), one per distinct bytecode, under twinMutex; the
// shader's texture registers so asked (none: not the pattern) and why a shader with it got no twin.
std::atomic<bool> msDimsTwins{false};
int msDimsLogged = 0;  // under statsMutex
struct MsDimsEntry {
    Microsoft::WRL::ComPtr<ID3D11PixelShader> twin;
    uint32_t registers[4] = {};
    int reads = 0;
};
std::unordered_map<uint64_t, MsDimsEntry> msDimsByCode;
// A mod's sample-scale twins (SQVFR_MVS_SAMPLE_SCALE_TWINS): pixel shaders that sample a Texture2D get the twin scaling
// those addresses by the pixel slot's rows (dxbc::add_sample_scale), one per distinct bytecode, under twinMutex.
std::atomic<bool> sampleScaleTwins{false};
int sampleScaleLogged = 0;  // under statsMutex
struct SampleScaleEntry {
    Microsoft::WRL::ComPtr<ID3D11PixelShader> twin;
    uint32_t registers[4] = {};
    int samples = 0;
};
std::unordered_map<uint64_t, SampleScaleEntry> sampleScaleByCode;
// A mod's resource records (SQVFR_MVS_SHADER_RESOURCES): every shader examined carries the registers it declares.
std::atomic<bool> shaderResources{false};
std::atomic<uint64_t> resourcesGiven{0};
// A mod's input echoes (SQVFR_MVS_INPUT_ECHO): every vertex shader examined carries what an input-echo probe needs.
std::atomic<bool> inputEcho{false};
std::atomic<bool> screenMarkTwins{false};  // mvr_probe_screen_mark_twins: LMU's dash digits asked for them
std::atomic<uint64_t> inputEchoes{0};
// A mod's seen marks (SQVFR_MVS_MARK_SEEN): every vertex and pixel shader whose creation the service examined carries
// sqvfr::kMultiViewShaderSeen (a UINT 1), so the mod tells them from shaders made before it hooked or adopted the device.
// Off (the default): nothing but this flag's load, no private data written.
std::atomic<bool> markSeen{false};
std::atomic<uint64_t> seenMarked{0};
// A mod's shader dumps (SQVFR_MVS_DUMP_SHADERS, a developer's diagnostic): every shader examined written once to the
// captures folder's shaders\ as vs-<hash>.dxbc / ps-<hash>.dxbc. Off (the default): nothing but this flag's load.
std::atomic<bool> dumpShaders{false};
std::atomic<uint64_t> shadersDumped{0};
std::atomic<uint32_t> dumpAttempts{0};
constexpr uint32_t kMaxShaderDumps = 4096;
void dump_shader(const void* code, size_t size, bool pixel, uint64_t hash) {
    if (!dumpShaders.load(std::memory_order_relaxed) || !code || size < 20)
        return;
    if (dumpAttempts.fetch_add(1, std::memory_order_relaxed) >= kMaxShaderDumps)
        return;
    try {
        char name[17];
        sqvfr::multi_view_shader_name(hash, name);
        const std::filesystem::path dir = std::filesystem::path(simqvfr::captures_directory()) / L"shaders";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path path = dir / (std::string(pixel ? "ps-" : "vs-") + name + ".dxbc");
        if (std::filesystem::exists(path, ec))
            return;
        // Written to a temporary name first, then renamed: a reader never sees half a file, and two threads writing
        // the same shader leave one whole copy.
        std::filesystem::path temp = path;
        temp += L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
        FILE* f = nullptr;
        if (_wfopen_s(&f, temp.c_str(), L"wb") != 0 || !f)
            return;
        const bool ok = std::fwrite(code, 1, size, f) == size;
        std::fclose(f);
        if (ok && MoveFileExW(temp.c_str(), path.c_str(), 0))
            shadersDumped.fetch_add(1, std::memory_order_relaxed);
        else
            DeleteFileW(temp.c_str());
    } catch (...) {
    }
}
// The seen mark and, with it, the shader's identity (sqvfr::kMultiViewShaderIdentity: its hash and its bytecode's facts);
// the dump. `code` / `size` its creation's bytecode.
void mark_seen(ID3D11DeviceChild* shader, const void* code, size_t size, bool pixel) {
    const bool mark = markSeen.load(std::memory_order_relaxed), dumping = dumpShaders.load(std::memory_order_relaxed);
    if (!shader || (!mark && !dumping))
        return;
    uint64_t hash = 0;
    if (code && size >= 12)
        std::memcpy(&hash, static_cast<const uint8_t*>(code) + 4, 8);  // as id_of: the log's name
    if (mark) {
        const UINT one = 1;
        if (SUCCEEDED(shader->SetPrivateData(sqvfr::kMultiViewShaderSeen, sizeof(one), &one)))
            seenMarked.fetch_add(1, std::memory_order_relaxed);
        sqvfr::MultiViewShaderIdentity identity;
        identity.hash = hash;
        identity.facts = code && size ? dxbc::shader_facts(static_cast<const uint8_t*>(code), size) : 0;
        if (!pixel)
            identity.facts |= sqvfr::kMultiViewFactVertex;
        shader->SetPrivateData(sqvfr::kMultiViewShaderIdentity, sizeof(identity), &identity);
    }
    dump_shader(code, size, pixel, hash);
}
// The resource record (SQVFR_MVS_SHADER_RESOURCES): the texture registers the bytecode declares. Off (the default):
// nothing but this flag's load.
void record_resources(ID3D11DeviceChild* shader, const void* code, size_t size) {
    if (!shader || !code || !shaderResources.load(std::memory_order_relaxed))
        return;
    const dxbc::ShaderResources r = dxbc::shader_resources(static_cast<const uint8_t*>(code), size);
    if (!r.ok)
        return;
    sqvfr::MultiViewShaderResources record;
    std::memcpy(record.declared, r.declared, sizeof(record.declared));
    std::memcpy(record.multisampled, r.multisampled, sizeof(record.multisampled));
    if (SUCCEEDED(shader->SetPrivateData(sqvfr::kMultiViewShaderResources, sizeof(record), &record)))
        resourcesGiven.fetch_add(1, std::memory_order_relaxed);
}

// The input echo (SQVFR_MVS_INPUT_ECHO): sqvfr::kMultiViewInputEchoStride on every vertex shader examined; with a stride
// the echo and its stream-output shader, made with the device's originals inside the service (inProbe: never examined
// themselves) and held by the game's shader alone (nothing of the device kept past it). Off (the default): nothing but
// this flag's load.
std::atomic<int> echoRefusalsSaid{0};
void attach_input_echo(ID3D11Device* device, ID3D11VertexShader* shader, const void* code, size_t size) {
    if (!device || !shader || !code || !inputEcho.load(std::memory_order_relaxed))
        return;
    const dxbc::InputEcho e = dxbc::make_input_echo(static_cast<const uint8_t*>(code), size);
    if (e.bytecode.empty() && !e.readsNothing) {
        if (echoRefusalsSaid.fetch_add(1) < 8)
            simqvfr::logf("lmu mvr probe: a vertex shader's input echo not made (%s): a layout made before the device was "
                          "seen stays of unknown kind for it",
                          e.error.c_str());
        return;
    }
    UINT stride = e.readsNothing ? 0 : e.stride;
    if (!e.readsNothing) {
        std::vector<D3D11_SO_DECLARATION_ENTRY> decl;
        for (const dxbc::InputEchoField& f : e.fields)
            decl.push_back({0, "ECHO", f.semanticIndex, f.startComponent, f.componentCount, 0});
        Microsoft::WRL::ComPtr<ID3D11VertexShader> vs;
        Microsoft::WRL::ComPtr<ID3D11GeometryShader> so;
        const bool was = inProbe;
        inProbe = true;
        HRESULT h = vertex_original()(device, e.bytecode.data(), e.bytecode.size(), nullptr, &vs);
        if (SUCCEEDED(h))
            h = device->CreateGeometryShaderWithStreamOutput(e.bytecode.data(), e.bytecode.size(), decl.data(),
                                                             static_cast<UINT>(decl.size()), &stride, 1,
                                                             D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so);
        inProbe = was;
        if (FAILED(h) || !vs || !so) {
            if (echoRefusalsSaid.fetch_add(1) < 8)
                simqvfr::logf("lmu mvr probe: a vertex shader's input echo refused by D3D11 (0x%08lx, %zu inputs, %u bytes "
                              "a vertex): a layout made before the device was seen stays of unknown kind for it",
                              static_cast<unsigned long>(h), e.fields.size(), e.stride);
            return;
        }
        shader->SetPrivateDataInterface(sqvfr::kMultiViewInputEcho, vs.Get());
        shader->SetPrivateDataInterface(sqvfr::kMultiViewInputEchoStreamOut, so.Get());
    }
    if (SUCCEEDED(shader->SetPrivateData(sqvfr::kMultiViewInputEchoStride, sizeof(stride), &stride)))
        inputEchoes.fetch_add(1, std::memory_order_relaxed);
}

dxbc::SecondViewOptions second_view_options() {
    dxbc::SecondViewOptions o;
    o.cbSlot = vertexRemapSlot.load(std::memory_order_relaxed);
    return o;
}
dxbc::InstancedViewOptions instanced_view_options() {
    dxbc::InstancedViewOptions o;
    o.cbSlot = vertexRemapSlot.load(std::memory_order_relaxed);
    return o;
}
dxbc::PixelPositionRemapOptions pixel_position_options() {
    dxbc::PixelPositionRemapOptions o;
    o.cbSlot = pixelRemapSlot.load(std::memory_order_relaxed);
    return o;
}
dxbc::MsDimsOptions ms_dims_options() {
    dxbc::MsDimsOptions o;
    o.cbSlot = pixelRemapSlot.load(std::memory_order_relaxed);
    return o;
}
dxbc::SampleScaleOptions sample_scale_options() {
    dxbc::SampleScaleOptions o;
    o.cbSlot = pixelRemapSlot.load(std::memory_order_relaxed);
    o.firstRow = sqvfr::kMultiViewSampleScaleFirstRow;
    return o;
}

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

// The game creates each of its ~135 vertex shaders many times (3,810 creations in a race): one conversion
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
// The slot twins' screen mark twins (dxbc::add_screen_mark; LMU's dash screens, engine/screen_changes.h): of the slot
// twin, of the slot twin of the mip bias twin (either null), and where they look the change mask up (kPsScreenMarkGuid).
struct MarkTwins {
    Microsoft::WRL::ComPtr<ID3D11PixelShader> plain, biased;
    ScreenMarkInfo info;
};
std::unordered_map<uint64_t, MarkTwins> markTwins;
uint64_t markTwinned = 0, markBiasTwinned = 0, markFailed = 0;
std::map<std::string, uint64_t> markRefused;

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
    // a check by name refused every headlight).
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
    // NVIDIA's needs an RTX 20 or newer (mvr_backend_rule.h): a GTX 16 whose driver answers XYZW takes instancing.
    MvrBackendFacts facts;
    facts.attach = attach;
    facts.nvapiTwoViews = s.loaded && s.xyzw;
    facts.rtx20 = nvapi::two_views_gpu() != nullptr;
    facts.instancing = instancedUsable;
    facts.forceSoftware = forceInstanced;
    facts.forceNvidia = forceNvidia;
    const MvrBackendPick pick = mvr_backend_pick(facts);
    nvapiUsable = pick.nvapi;
    simqvfr::logf("lmu mvr probe: the game's device (%s): NVAPI loaded %d, single pass stereo %d, XYZW %d, multi-view %d "
                  "(%d %s)%s; %s",
                  when, s.loaded, s.singlePassStereo, s.xyzw, s.multiView, s.status, nvapi::status_name(s.status),
                  pick.why == MvrBackendWhy::nvidia           ? ""
                  : pick.why == MvrBackendWhy::nvidiaForced   ? "; NVAPI used on a card without RTX (multi_view_force_nvidia=1)"
                  : pick.why == MvrBackendWhy::softwareForced ? "; NVAPI not used (multi_view_software=1)"
                  : pick.why == MvrBackendWhy::notRtx         ? "; NVAPI not used (no RTX 20 or newer)"
                                                              : "; NVAPI creation skipped",
                  instanced);
    if (pick.why == MvrBackendWhy::notRtx || pick.why == MvrBackendWhy::nvidiaForced) {
        std::string names;
        for (const nvapi::Gpu& gpu : nvapi::gpus())
            names += (names.empty() ? "" : ", ") + (gpu.name.empty() ? std::string("unnamed") : gpu.name);
        if (names.empty())
            names = "no NVIDIA GPU named by the driver";
        if (pick.why == MvrBackendWhy::notRtx)
            simqvfr::logf("multi-view: %s: NVIDIA's multi-view rendering needs RTX 20 or newer; %s", names.c_str(),
                          instancedUsable ? "instancing used" : "instancing not on this device either: none");
        else
            simqvfr::logf("multi-view: %s: NVIDIA's multi-view rendering forced on a card without RTX "
                          "([experiment] multi_view_force_nvidia=1, a development build's test)",
                          names.c_str());
    }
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
    const dxbc::InstancedView iv = dxbc::add_instanced_view(code, size, instanced_view_options());
    Microsoft::WRL::ComPtr<ID3D11VertexShader> twin;
    HRESULT hr = E_FAIL;
    if (!iv.bytecode.empty())
        hr = vertex_original()(device, iv.bytecode.data(), iv.bytecode.size(), nullptr, &twin);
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
    twinsMade.store(true, std::memory_order_relaxed);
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
    const dxbc::SecondView sv = dxbc::add_second_view(code, size, second_view_options());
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
// SQVFR_MVS_KEEP_DEVICE_HOOKS (a mod's opt-in, off by default): device creation stays hooked past xrCreateSession, and
// after the first session a device is hooked only when the game's own code made it (creator_is_game).
std::atomic<bool> keepDeviceHooks{false};
std::atomic<bool> pastFirstSession{false};
std::atomic<bool> callerOverride{false};    // the tests: the creating module given (mvr_probe_test_creator)
std::atomic<HMODULE> callerModule{nullptr};
std::mutex skippedMutex;
std::vector<HMODULE> skippedSaid;  // the modules whose devices were left alone, logged once each
std::vector<HMODULE> hookedSaid;   // and those whose devices were hooked after the first session

std::wstring module_path(HMODULE m) {
    wchar_t path[MAX_PATH];
    const DWORD n = m ? GetModuleFileNameW(m, path, MAX_PATH) : 0;
    return n && n < MAX_PATH ? std::wstring(path, n) : std::wstring();
}

std::wstring lower(std::wstring s) {
    for (wchar_t& c : s)
        c = static_cast<wchar_t>(towlower(c));
    return s;
}

// The module that made a device after the first session is the game's own: the exe, or a module in the game's folder
// (the exe's, or under it) that isn't this one and exporting none of an OpenXR runtime's, an API layer's or an OpenVR shim's (OpenComposite's
// openvr_api.dll sits in the game's folder) entry points. Anything else (the runtime's compositor, a layer, an overlay,
// d3d11.dll itself) is left as it is: its device isn't hooked.
bool creator_is_game(HMODULE m, std::string* why) {
    const auto say = [&](const char* w) {
        if (why)
            *why = w;
        return false;
    };
    if (!m)
        return say("made from code outside any module");
    if (m == GetModuleHandleW(nullptr))
        return true;  // the game's exe itself
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&creator_is_game), &self);
    if (m == self)
        return say("Sim-QVFR's own");
    for (const char* name : {"xrNegotiateLoaderRuntimeInterface", "xrNegotiateLoaderApiLayerInterface", "VR_InitInternal",
                             "VR_InitInternal2"})
        if (GetProcAddress(m, name))
            return say("an OpenXR runtime, API layer or OpenVR shim");
    const std::wstring exe = lower(module_path(GetModuleHandleW(nullptr)));
    const std::wstring path = lower(module_path(m));
    const size_t slash = exe.find_last_of(L"\\/");
    if (slash == std::wstring::npos || path.size() <= slash + 1 || path.compare(0, slash + 1, exe, 0, slash + 1) != 0)
        return say("a module outside the game's folder");
    return true;
}

// At a device's creation (`returnAddress` its creator's call): hooked before the first session (as always), after it
// only with the option and when the game's own code made it.
bool hook_at_creation(void* returnAddress) {
    if (!pastFirstSession.load(std::memory_order_acquire))
        return true;
    if (!keepDeviceHooks.load(std::memory_order_acquire))
        return false;  // (not reached: the hooks went at the session)
    HMODULE m = nullptr;
    if (callerOverride.load(std::memory_order_acquire))
        m = callerModule.load(std::memory_order_acquire);
    else
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(returnAddress), &m);
    std::string why;
    if (creator_is_game(m, &why)) {
        // Each module whose device was hooked after the first session, said once (the game's own: the exe, CSP's).
        std::lock_guard guard(skippedMutex);
        if (std::find(hookedSaid.begin(), hookedSaid.end(), m) == hookedSaid.end() && hookedSaid.size() < 16) {
            hookedSaid.push_back(m);
            const std::wstring path = module_path(m);
            simqvfr::logf("lmu mvr probe: a D3D11 device made after the first session by %ls (the game's own): hooked "
                          "from its creation (SQVFR_MVS_KEEP_DEVICE_HOOKS)",
                          path.empty() ? L"?" : path.c_str());
        }
        return true;
    }
    std::lock_guard guard(skippedMutex);
    if (std::find(skippedSaid.begin(), skippedSaid.end(), m) == skippedSaid.end() && skippedSaid.size() < 16) {
        skippedSaid.push_back(m);
        const std::wstring path = module_path(m);
        simqvfr::logf("lmu mvr probe: a D3D11 device made after the first session by %ls (%s): not hooked (only the "
                      "game's own devices are, SQVFR_MVS_KEEP_DEVICE_HOOKS)",
                      path.empty() ? L"?" : path.c_str(), why.c_str());
    }
    return false;
}

HRESULT STDMETHODCALLTYPE create_vertex_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                               ID3D11ClassLinkage* linkage, ID3D11VertexShader** shader) {
    const HRESULT hr = vertex_original()(device, code, size, linkage, shader);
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
    // (Since 2.0.2 no shader is given a game's role here: the lens mask's and VR UI panel's vertex shaders are known by
    // the LMU mod's own list, from the checksum above; games/lmu/yebis_shaders.h.)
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
            const HRESULT th = vertex_original()(device, pr.bytecode.data(), pr.bytecode.size(), nullptr, &twin);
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
    if (SUCCEEDED(hr) && !inProbe)
        currentHook->vertexSeen.fetch_add(1, std::memory_order_relaxed);
    if (SUCCEEDED(hr) && !inProbe && shader) {
        mark_seen(*shader, code, size, false);
        record_resources(*shader, code, size);
        attach_input_echo(device, *shader, code, size);
    }
    if (SUCCEEDED(hr))  // after its twin is attached: a lookup that sees the new count sees the twin too
        shaderGeneration.fetch_add(1, std::memory_order_release);
    return hr;
}

// An input layout with per-instance data (instancing draws every instance twice, the instanced twin reading the game's
// as instance >> 1): its twin with every per-instance step rate doubled, so a pair reads its instance's data, made from
// the same shader bytecode and attached for mvr_pass's doubled draws.
HRESULT STDMETHODCALLTYPE create_input_layout(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                                              const void* code, SIZE_T size, ID3D11InputLayout** layout) {
    const HRESULT hr = layout_original()(device, elements, count, code, size, layout);
    if (SUCCEEDED(hr) && !inProbe)
        currentHook->layoutsSeen.fetch_add(1, std::memory_order_relaxed);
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
    if (SUCCEEDED(layout_original()(device, doubled.data(), count, code, size, &twin)) && twin) {
        (*layout)->SetPrivateDataInterface(kMvrInstancedLayoutGuid, twin.Get());
        perInstanceLayouts.fetch_add(1, std::memory_order_release);
        std::lock_guard guard(statsMutex);
        ++stats.instancedLayouts;
    }
    return hr;
}

// Each pixel shader named by its checksum for a mod that asks (nameShaders); the LMU mod finds YEBIS's copy, composite
// and final blit in its own list (games/lmu/yebis_shaders.h; the core marked them itself up to 2.0.1).
HRESULT STDMETHODCALLTYPE create_pixel_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                              ID3D11ClassLinkage* linkage, ID3D11PixelShader** shader) {
    const HRESULT hr = pixel_original()(device, code, size, linkage, shader);
    if (FAILED(hr) || !shader || !*shader)
        return hr;
    if (!inProbe) {
        currentHook->pixelSeen.fetch_add(1, std::memory_order_relaxed);
        mark_seen(*shader, code, size, true);
        record_resources(*shader, code, size);
    }
    if (code && size && dxbc::checksum_ok(static_cast<const uint8_t*>(code), size)) {
        const UINT vectors = dxbc::constant_buffer_vectors(static_cast<const uint8_t*>(code), size, 0);  // 0: none
        (*shader)->SetPrivateData(kCb0VectorsGuid, sizeof(vectors), &vectors);
        tag_tint_rows(*shader, code, size);
    }
    if (markChecksums) {  // the mod's own shader list (LMU: YEBIS's roles) and the traces' names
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
    if (attach && makeSlotTwins && !inProbe && code && size) {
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
    if (attach && makeBiasTwins && !inProbe && code && size) {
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
            else if (FAILED(pixel_original()(device, b.bytecode.data(), b.bytecode.size(), nullptr, &twin)))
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
            if (!o.bytecode.empty() && FAILED(pixel_original()(device, o.bytecode.data(), o.bytecode.size(), nullptr, &twin)))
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
    // A mod's pixel-position twins (mod_multi_view.hpp kMultiViewPixelPositionTwin): a pixel shader that reads
    // SV_Position gets the twin reading it at the eye's screen inside the focus view's rectangle, one per distinct
    // bytecode. Off (the default): nothing but this flag's load.
    if (pixelPositionTwins.load(std::memory_order_relaxed) && !inProbe && code && size) {
        twinsMade.store(true, std::memory_order_relaxed);
        const auto* bytes = static_cast<const uint8_t*>(code);
        const uint64_t id = id_of(bytes, size);
        Microsoft::WRL::ComPtr<ID3D11PixelShader> twin;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = pixelPositionByCode.find(id); it != pixelPositionByCode.end()) {
                twin = it->second;
                seen = true;
            }
        }
        std::string refusedWhy;
        bool failed = false;
        if (!seen) {
            const dxbc::PixelPositionRemap p = dxbc::add_pixel_position_remap(bytes, size, pixel_position_options());
            if (p.bytecode.empty())
                refusedWhy = p.error;
            else if (FAILED(pixel_original()(device, p.bytecode.data(), p.bytecode.size(), nullptr, &twin)))
                failed = true;
            if (failed)
                twin.Reset();
            std::lock_guard guard(twinMutex);
            pixelPositionByCode[id] = twin;
        }
        if (twin)
            (*shader)->SetPrivateDataInterface(sqvfr::kMultiViewPixelPositionTwin, twin.Get());
        std::lock_guard guard(statsMutex);
        stats.pixelPositionTwins += twin ? 1 : 0;
        stats.pixelPositionFailed += failed ? 1 : 0;
        if (!refusedWhy.empty())
            ++stats.pixelPositionRefused[refusedWhy];
    }
    // A mod's MS-dims twins (mod_multi_view.hpp kMultiViewMsDimsTwin): a pixel shader that asks a multisampled texture
    // its size is marked with the registers it asks and gets the twin answering them from the pixel slot's buffer, one
    // per distinct bytecode. Off (the default): nothing but this flag's load.
    if (msDimsTwins.load(std::memory_order_relaxed) && !inProbe && code && size) {
        twinsMade.store(true, std::memory_order_relaxed);
        const auto* bytes = static_cast<const uint8_t*>(code);
        const uint64_t id = id_of(bytes, size);
        MsDimsEntry e;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = msDimsByCode.find(id); it != msDimsByCode.end()) {
                e = it->second;
                seen = true;
            }
        }
        std::string refusedWhy;
        bool failed = false;
        if (!seen) {
            const dxbc::MsDims m = dxbc::add_ms_dims(bytes, size, ms_dims_options());
            e.reads = m.reads;
            std::memcpy(e.registers, m.registers, sizeof(e.registers));
            if (m.reads && m.bytecode.empty())
                refusedWhy = m.error;
            else if (!m.bytecode.empty() &&
                     FAILED(pixel_original()(device, m.bytecode.data(), m.bytecode.size(), nullptr, &e.twin)))
                failed = true;
            if (failed)
                e.twin.Reset();
            std::lock_guard guard(twinMutex);
            msDimsByCode[id] = e;
        }
        if (e.reads)
            (*shader)->SetPrivateData(sqvfr::kMultiViewMsDimsRegisters, sizeof(e.registers), e.registers);
        if (e.twin)
            (*shader)->SetPrivateDataInterface(sqvfr::kMultiViewMsDimsTwin, e.twin.Get());
        if (e.reads) {
            std::lock_guard guard(statsMutex);
            ++stats.msDimsShaders;
            stats.msDimsTwins += e.twin ? 1 : 0;
            stats.msDimsFailed += failed ? 1 : 0;
            if (!refusedWhy.empty())
                ++stats.msDimsRefused[refusedWhy];
            if (!seen && msDimsLogged < 16) {
                ++msDimsLogged;
                uint32_t name[2] = {};
                std::memcpy(name, &id, 8);
                simqvfr::logf("lmu mvr probe: pixel shader %08x%08x asks a multisampled texture its size (%d resinfo, "
                              "registers 0x%x): %s",
                              name[0], name[1], e.reads, e.registers[0],
                              e.twin ? "its MS-dims twin made" : failed ? "D3D11 refused its MS-dims twin"
                                                                         : ("no twin: " + refusedWhy).c_str());
            }
        }
    }
    // A mod's sample-scale twins (mod_multi_view.hpp kMultiViewSampleScaleTwin): a pixel shader that samples a texture it
    // declares as a Texture2D is marked with those registers and gets the twin scaling those addresses by the pixel
    // slot's rows, one per distinct bytecode. Off (the default): nothing but this flag's load.
    if (sampleScaleTwins.load(std::memory_order_relaxed) && !inProbe && code && size) {
        twinsMade.store(true, std::memory_order_relaxed);
        const auto* bytes = static_cast<const uint8_t*>(code);
        const uint64_t id = id_of(bytes, size);
        SampleScaleEntry e;
        bool seen = false;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = sampleScaleByCode.find(id); it != sampleScaleByCode.end()) {
                e = it->second;
                seen = true;
            }
        }
        std::string refusedWhy;
        bool failed = false;
        if (!seen) {
            const dxbc::SampleScale s = dxbc::add_sample_scale(bytes, size, sample_scale_options());
            e.samples = s.samples;
            std::memcpy(e.registers, s.registers, sizeof(e.registers));
            if (s.samples && s.bytecode.empty())
                refusedWhy = s.error;
            else if (!s.bytecode.empty() &&
                     FAILED(pixel_original()(device, s.bytecode.data(), s.bytecode.size(), nullptr, &e.twin)))
                failed = true;
            if (failed)
                e.twin.Reset();
            std::lock_guard guard(twinMutex);
            sampleScaleByCode[id] = e;
        }
        if (e.samples)
            (*shader)->SetPrivateData(sqvfr::kMultiViewSampleScaleRegisters, sizeof(e.registers), e.registers);
        if (e.twin)
            (*shader)->SetPrivateDataInterface(sqvfr::kMultiViewSampleScaleTwin, e.twin.Get());
        if (e.samples) {
            std::lock_guard guard(statsMutex);
            ++stats.sampleScaleShaders;
            stats.sampleScaleTwins += e.twin ? 1 : 0;
            stats.sampleScaleFailed += failed ? 1 : 0;
            if (!refusedWhy.empty())
                ++stats.sampleScaleRefused[refusedWhy];
            if (!seen && !e.twin && sampleScaleLogged < 16) {  // the ones without a twin: why (the twinned are many)
                ++sampleScaleLogged;
                uint32_t name[2] = {};
                std::memcpy(name, &id, 8);
                simqvfr::logf("lmu mvr probe: pixel shader %08x%08x samples a Texture2D (%d samples, registers 0x%x): %s",
                              name[0], name[1], e.samples, e.registers[0],
                              failed ? "D3D11 refused its sample-scale twin" : ("no twin: " + refusedWhy).c_str());
            }
        }
    }
    // Other cars' motion vectors (lmu_car_vectors): the slot twin, and the slot twin of the mip bias twin, one each per
    // distinct bytecode, made when first seen.
    if (attach && makeSlotTwins && !inProbe && code && size) {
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
            else if (FAILED(pixel_original()(device, s.bytecode.data(), s.bytecode.size(), nullptr, &pair.first)))
                ++failed;
            MarkTwins mark;
            const auto mark_twin = [&](const std::vector<uint8_t>& slotTwin,
                                       Microsoft::WRL::ComPtr<ID3D11PixelShader>& out) {
                if (slotTwin.empty()) return;
                const dxbc::ScreenMark m = dxbc::add_screen_mark(slotTwin.data(), slotTwin.size());
                if (m.bytecode.empty()) {
                    std::lock_guard guard(statsMutex);
                    ++markRefused[m.error];
                    return;
                }
                if (FAILED(pixel_original()(device, m.bytecode.data(), m.bytecode.size(), nullptr, &out))) {
                    std::lock_guard guard(statsMutex);
                    ++markFailed;
                    return;
                }
                mark.info.registers = m.registers;
                std::memcpy(mark.info.samplers, m.samplers, sizeof(mark.info.samplers));
            };
            const bool marks = screenMarkTwins.load(std::memory_order_relaxed);
            if (pair.first && marks) mark_twin(s.bytecode, mark.plain);
            normal = s.normal && pair.first;
            ao = normal && s.ao;
            detail = normal && s.detail;
            if (makeBiasTwins) {
                const dxbc::FocusMipBias b = dxbc::add_focus_mip_bias(bytes, size);
                const dxbc::SlotOutput sb = b.bytecode.empty()
                                                ? dxbc::SlotOutput{}
                                                : dxbc::add_slot_output(b.bytecode.data(), b.bytecode.size(), options);
                if (!sb.bytecode.empty() &&
                    FAILED(pixel_original()(device, sb.bytecode.data(), sb.bytecode.size(), nullptr, &pair.second)))
                    ++failed;
                if (pair.second && marks) mark_twin(sb.bytecode, mark.biased);
                normal = normal && (sb.bytecode.empty() || sb.normal);
                ao = ao && normal && (sb.bytecode.empty() || sb.ao);
                detail = detail && normal && (sb.bytecode.empty() || sb.detail);
            }
            std::lock_guard guard(twinMutex);
            markTwins[id] = mark;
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
        MarkTwins mark;
        {
            std::lock_guard guard(twinMutex);
            if (const auto it = markTwins.find(id); it != markTwins.end()) mark = it->second;
        }
        if (mark.plain) (*shader)->SetPrivateDataInterface(kMvrScreenMarkTwinGuid, mark.plain.Get());
        if (mark.biased) (*shader)->SetPrivateDataInterface(kMvrScreenMarkBiasTwinGuid, mark.biased.Get());
        if (mark.plain || mark.biased) (*shader)->SetPrivateData(kPsScreenMarkGuid, sizeof(mark.info), &mark.info);
        std::lock_guard guard(statsMutex);
        markTwinned += mark.plain ? 1 : 0;
        markBiasTwinned += mark.biased ? 1 : 0;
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
// The service of hooked device `i`'s creations: through its copy's entries below, or (SQVFR_MVS_ADOPT_EXISTING_DEVICE) a
// call that reached d3d11's function itself (the function hooks further down). Either way once per call (`serving`).
HRESULT serve_input_layout(int i, ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                           const void* code, SIZE_T size, ID3D11InputLayout** layout) {
    if (nested_service())
        return hookedDevices[i].layout(device, elements, count, code, size, layout);
    const Serving s;
    HookScope scope(i);
    return create_input_layout(device, elements, count, code, size, layout);
}
std::atomic<MvrShaderObserver> shaderObserver{nullptr};  // mvr_probe_shader_observer
HRESULT serve_vertex_shader(int i, ID3D11Device* device, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage,
                            ID3D11VertexShader** shader) {
    if (nested_service())
        return hookedDevices[i].vertex(device, code, size, linkage, shader);
    const Serving s;
    HookScope scope(i);
    const HRESULT hr = create_vertex_shader(device, code, size, linkage, shader);
    if (const MvrShaderObserver o = shaderObserver.load(std::memory_order_acquire); o && SUCCEEDED(hr) && shader && *shader)
        o(false, code, size, *shader);
    return hr;
}
HRESULT serve_pixel_shader(int i, ID3D11Device* device, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage,
                           ID3D11PixelShader** shader) {
    if (nested_service())
        return hookedDevices[i].pixel(device, code, size, linkage, shader);
    const Serving s;
    HookScope scope(i);
    const HRESULT hr = create_pixel_shader(device, code, size, linkage, shader);
    if (const MvrShaderObserver o = shaderObserver.load(std::memory_order_acquire); o && SUCCEEDED(hr) && shader && *shader)
        o(true, code, size, *shader);
    return hr;
}
// SQVFR_MVS_ADOPT_EXISTING_DEVICE's function hooks' originals (MinHook's trampolines; null with the option off).
simqvfr::widen::Create2DFn realTexture2D = nullptr;
simqvfr::widen::Create2D1Fn realTexture2D1 = nullptr;
// Texture widening: the device's own entry, or the rule's (texture_widen.cpp) while one is set. The service's own
// creations (its twins never make textures; kept symmetrical with the shaders') pass as asked. `caller`: the game's
// call (the rule leaves the core's and the mods' own creations as asked).
HRESULT serve_texture2d(int i, ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init,
                        ID3D11Texture2D** out, const void* caller) {
    simqvfr::widen::Create2DFn original = hookedDevices[i].texture2d.load(std::memory_order_acquire);
    if (!original || (viaFunction && realTexture2D))
        original = realTexture2D;  // an adopted device's call before its copy has the texture entries (no rule yet)
    if (nested_service())
        return original(device, desc, init, out);
    const Serving s;
    if (!inProbe)
        hookedDevices[i].texturesSeen.fetch_add(1, std::memory_order_relaxed);
    if (!simqvfr::widen::active() || inProbe)
        return original(device, desc, init, out);
    return simqvfr::widen::create_2d(device, desc, init, out, original, caller);
}
HRESULT serve_texture2d1(int i, ID3D11Device3* device, const D3D11_TEXTURE2D_DESC1* desc,
                         const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D1** out, const void* caller) {
    simqvfr::widen::Create2D1Fn original = hookedDevices[i].texture2d1.load(std::memory_order_acquire);
    if (!original || (viaFunction && realTexture2D1))
        original = realTexture2D1;
    if (nested_service())
        return original(device, desc, init, out);
    const Serving s;
    if (!inProbe)
        hookedDevices[i].texturesSeen.fetch_add(1, std::memory_order_relaxed);
    if (!simqvfr::widen::active() || inProbe)
        return original(device, desc, init, out);
    return simqvfr::widen::create_2d1(device, desc, init, out, original, caller);
}
template <int I>
HRESULT STDMETHODCALLTYPE input_layout_entry(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                                             const void* code, SIZE_T size, ID3D11InputLayout** layout) {
    return serve_input_layout(I, device, elements, count, code, size, layout);
}
template <int I>
HRESULT STDMETHODCALLTYPE vertex_shader_entry(ID3D11Device* device, const void* code, SIZE_T size,
                                              ID3D11ClassLinkage* linkage, ID3D11VertexShader** shader) {
    return serve_vertex_shader(I, device, code, size, linkage, shader);
}
template <int I>
HRESULT STDMETHODCALLTYPE pixel_shader_entry(ID3D11Device* device, const void* code, SIZE_T size,
                                             ID3D11ClassLinkage* linkage, ID3D11PixelShader** shader) {
    return serve_pixel_shader(I, device, code, size, linkage, shader);
}
template <int I>
HRESULT STDMETHODCALLTYPE texture2d_entry(ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc,
                                          const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    return serve_texture2d(I, device, desc, init, out, _ReturnAddress());
}
template <int I>
HRESULT STDMETHODCALLTYPE texture2d1_entry(ID3D11Device3* device, const D3D11_TEXTURE2D_DESC1* desc,
                                           const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D1** out) {
    return serve_texture2d1(I, device, desc, init, out, _ReturnAddress());
}
#define SIM_QVFR_ENTRIES(fn)                                                                                                {reinterpret_cast<void*>(&fn<0>), reinterpret_cast<void*>(&fn<1>), reinterpret_cast<void*>(&fn<2>),                     reinterpret_cast<void*>(&fn<3>), reinterpret_cast<void*>(&fn<4>), reinterpret_cast<void*>(&fn<5>),                     reinterpret_cast<void*>(&fn<6>), reinterpret_cast<void*>(&fn<7>)}
void* const kLayoutEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(input_layout_entry);
void* const kVertexEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(vertex_shader_entry);
void* const kPixelEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(pixel_shader_entry);
void* const kTexture2DEntries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(texture2d_entry);
void* const kTexture2D1Entries[kMaxHookedDevices] = SIM_QVFR_ENTRIES(texture2d1_entry);
#undef SIM_QVFR_ENTRIES

std::atomic<bool> textureEntriesWanted{false};  // a widening rule was set: every hooked device gets the entries

// Texture widening's entries added to hooked device `i`'s copy (under hookMutex). The originals land in the device's
// slots before the new copy is published (ObjectVtable::add), so a call through it finds them.
bool add_texture_entries(int i) {
    HookedDevice& h = hookedDevices[i];
    if (h.textureEntries || !h.vtable.installed())
        return h.textureEntries;
    void* original2d = nullptr;
    void* original2d1 = nullptr;
    // (the originals are written by add(); read through plain pointers, then published to the atomics before the copy
    // can be reached: add() publishes the copy last, so the entries are stored first from the module's own vtable)
    void* const* own = h.vtable.own();
    h.texture2d.store(reinterpret_cast<simqvfr::widen::Create2DFn>(own[kCreateTexture2DSlot]), std::memory_order_release);
    const bool has1 = h.vtable.slots() > kCreateTexture2D1Slot;
    if (has1)
        h.texture2d1.store(reinterpret_cast<simqvfr::widen::Create2D1Fn>(own[kCreateTexture2D1Slot]),
                           std::memory_order_release);
    const bool ok = has1 ? h.vtable.add({{kCreateTexture2DSlot, kTexture2DEntries[i], &original2d},
                                         {kCreateTexture2D1Slot, kTexture2D1Entries[i], &original2d1}})
                         : h.vtable.add({{kCreateTexture2DSlot, kTexture2DEntries[i], &original2d}});
    h.textureEntries = ok;
    simqvfr::logf("lmu mvr probe: texture creation %s on hooked device %d (texture widening; CreateTexture2D%s)",
                  ok ? "hooked" : "NOT hooked (its vtable pointer was replaced since?)", i + 1,
                  has1 ? " and CreateTexture2D1" : " only: no ID3D11Device3 entries");
    return ok;
}

// SQVFR_MVS_ADOPT_EXISTING_DEVICE's diagnostics (below): a device's vtable and five entries, said once for `what`.
void describe_device(const char* what, ID3D11Device* device);
std::atomic<bool> adoptExisting{false};  // SQVFR_MVS_ADOPT_EXISTING_DEVICE (mvr_probe_adopt_existing)
std::atomic<bool> firstCreatedSaid{false};

// `late`: at xrCreateSession, the session's device if none hooked at its creation (its earlier shaders not seen).
// `adoptedAt` (SQVFR_MVS_ADOPT_EXISTING_DEVICE): the game's existing device, hooked at its first call `adoptedAt` by
// module `by`, a call the function hooks saw (also late: what was made on it before isn't seen).
HookedDevice* hook_shaders(ID3D11Device* device, const char* when, bool late = false, const char* adoptedAt = nullptr,
                           HMODULE by = nullptr) {
    if (!device)
        return nullptr;
    std::lock_guard guard(hookMutex);
    // By address and copy: a released device's address may come back as another's (which doesn't point at the copy).
    for (int i = 0; i < hookedCount; ++i)
        if (hookedDevices[i].device == device && hookedDevices[i].vtable.installed())
            return &hookedDevices[i];
    if (hookedCount >= kMaxHookedDevices) {
        static bool fullSaid = false;
        if (adoptedAt && !fullSaid) {
            fullSaid = true;
            simqvfr::logf("lmu mvr probe: the game's existing D3D11 device NOT adopted at its first %s: %d devices "
                          "hooked already (the most)",
                          adoptedAt, kMaxHookedDevices);
        }
        return nullptr;
    }
    HookedDevice& h = hookedDevices[hookedCount];
    const bool first = hookedCount == 0;
    // The entries land in h before the copy is published (ObjectVtable::install), so a call through it finds them.
    const bool ok = h.vtable.install(device, simqvfr::kD3D11DeviceSlots,
                                     {{kCreateInputLayoutSlot, kLayoutEntries[hookedCount], reinterpret_cast<void**>(&h.layout)},
                                      {kCreateVertexShaderSlot, kVertexEntries[hookedCount], reinterpret_cast<void**>(&h.vertex)},
                                      {kCreatePixelShaderSlot, kPixelEntries[hookedCount], reinterpret_cast<void**>(&h.pixel)}});
    if (ok) {
        h.device = device;
        h.late = late;
        h.adopted = adoptedAt != nullptr;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        h.hookedQpc = now.QuadPart;
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::snprintf(h.hookedClock, sizeof(h.hookedClock), "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond,
                      t.wMilliseconds);
        ++hookedCount;
    }
    if (ok && !adoptedAt && !late && adoptExisting.load(std::memory_order_acquire) && !firstCreatedSaid.exchange(true))
        describe_device("the first device made while creation is hooked", device);
    if (ok && adoptedAt) {
        const std::wstring path = module_path(by);
        simqvfr::logf("lmu mvr probe: adopted the game's existing D3D11 device at its first %s by %ls (made before the "
                      "layer loaded: shaders and textures made before this aren't seen; hooked device %d)",
                      adoptedAt, path.empty() ? L"?" : path.c_str(), hookedCount);
    }
    if (ok && late)  // its layouts made before now aren't marked: doubled draws look at the bound one
        layoutsToCheck.store(true, std::memory_order_release);
    if (ok && textureEntriesWanted.load(std::memory_order_acquire))
        add_texture_entries(hookedCount - 1);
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

// With SQVFR_MVS_KEEP_DEVICE_HOOKS: the creation calls this thread is inside of (D3D11CreateDeviceAndSwapChain makes its
// device through d3d11.dll's own D3D11CreateDevice, whose detour sees d3d11.dll as its caller: session-20261206-193441
// refused the game's device for that). The outermost detour decides from its caller; a creation nested inside it
// leaves the device to it. Off (the default): not counted, each detour decides from its own caller as before.
thread_local int creationDepth = 0;
std::atomic<uint64_t> nestedCreations{0}, stackJudged{0};
std::atomic<bool> nestedSaid{false};

struct CreationNesting {
    bool on;
    bool nested;
    CreationNesting() : on(keepDeviceHooks.load(std::memory_order_acquire)), nested(on && creationDepth > 0) {
        if (on)
            ++creationDepth;
    }
    ~CreationNesting() {
        if (on)
            --creationDepth;
    }
};

// The module holding `address` (null: none).
HMODULE module_at(const void* address) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       static_cast<LPCWSTR>(address), &m);
    return m;
}

// With the option, after the first session, a device whose creating call came from inside D3D11 itself (d3d11.dll or
// dxgi.dll calling its own export, no outer detour of ours on the way: another entry point that makes a device, e.g.
// D3D11On12CreateDevice): the first return address on this thread's stack outside D3D11's and this module's code is the
// caller judged. Null: none found (judged as it is).
// Called straight from the detour (never inlined: the walk skips exactly this frame and the detour's).
__declspec(noinline) void* outer_caller(void* caller) {
    if (!keepDeviceHooks.load(std::memory_order_acquire) || !pastFirstSession.load(std::memory_order_acquire) ||
        callerOverride.load(std::memory_order_acquire))
        return caller;
    const HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll"), dxgi = GetModuleHandleW(L"dxgi.dll");
    const HMODULE first = module_at(caller);
    if (!first || (first != d3d11 && first != dxgi))
        return caller;
    void* frames[48] = {};
    const USHORT n = RtlCaptureStackBackTrace(2, 48, frames, nullptr);  // past this frame and the detour's
    for (USHORT i = 0; i < n; ++i) {
        const HMODULE m = module_at(frames[i]);
        if (m && m != d3d11 && m != dxgi) {
            if (stackJudged.fetch_add(1, std::memory_order_relaxed) < 4) {
                const std::wstring by = module_path(first), judged = module_path(m);
                simqvfr::logf("lmu mvr probe: a D3D11 device made after the first session from inside %ls: judged by its "
                              "caller on the stack, %ls (SQVFR_MVS_KEEP_DEVICE_HOOKS)",
                              by.empty() ? L"?" : by.c_str(), judged.empty() ? L"?" : judged.c_str());
            }
            return frames[i];
        }
    }
    return caller;
}

HRESULT WINAPI create_device(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
                             const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk, ID3D11Device** device,
                             D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    void* const caller = _ReturnAddress();
    const CreationNesting nesting;
    const HRESULT hr = originalCreateDevice(adapter, type, software, flags, levels, count, sdk, device, level, context);
    if (nesting.nested) {  // inside D3D11CreateDeviceAndSwapChain's detour: that one decides, from its own caller
        nestedCreations.fetch_add(1, std::memory_order_relaxed);
        if (!nestedSaid.exchange(true))
            simqvfr::log_line("lmu mvr probe: a device made inside D3D11CreateDeviceAndSwapChain (its own "
                              "D3D11CreateDevice): judged by the outer call's caller (SQVFR_MVS_KEEP_DEVICE_HOOKS)");
        return hr;
    }
    if (SUCCEEDED(hr) && device && *device && hook_at_creation(nesting.on ? outer_caller(caller) : caller))
        hook_shaders(*device, pastFirstSession.load() ? "at D3D11CreateDevice, after the first session" : "at D3D11CreateDevice");
    return hr;
}

HRESULT WINAPI create_device_and_swap_chain(IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
                                            const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk,
                                            const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain,
                                            ID3D11Device** device, D3D_FEATURE_LEVEL* level,
                                            ID3D11DeviceContext** context) {
    void* const caller = _ReturnAddress();
    const CreationNesting nesting;
    const HRESULT hr = originalCreateDeviceAndSwapChain(adapter, type, software, flags, levels, count, sdk, desc,
                                                        swapChain, device, level, context);
    if (nesting.nested)
        return hr;  // (no export of d3d11's calls this one inside another: kept symmetrical)
    if (SUCCEEDED(hr) && device && *device && hook_at_creation(nesting.on ? outer_caller(caller) : caller))
        hook_shaders(*device, pastFirstSession.load() ? "at D3D11CreateDeviceAndSwapChain, after the first session"
                                                      : "at D3D11CreateDeviceAndSwapChain");
    return hr;
}

// ---- SQVFR_MVS_ADOPT_EXISTING_DEVICE (a mod's opt-in, off by default) ----
// A game that made its D3D11 device before the layer was loaded (Assetto Corsa: its device and swap chain first, then
// OpenVR -> OpenComposite -> OpenXR) is never seen at its creation. With the option, the service hooks D3D11's own
// device functions it needs (CreateInputLayout, CreateVertexShader, CreatePixelShader, CreateTexture2D, CreateTexture2D1;
// their addresses from a throwaway device's vtable at the install: every d3d11.dll device shares one implementation,
// hardware or WARP, any feature level or creation flag, measured 2026-12-07; the debug layer's device is another
// module's and isn't adopted). A device on no copy of ours whose call comes from the game's own code (creator_is_game:
// the exe or a non-shim module in its folder; never the runtime's, a layer's, an OpenVR shim's or ours) is adopted
// there: put on a vtable copy exactly like a device hooked at its creation, that call and every later one served as on
// it. A call on any other device goes straight on. A call through a copy sets `serving` before it reaches d3d11's
// function, and the hooks pass every call made inside a service straight on: one call, one service.
std::atomic<bool> functionHooks{false};  // the function hooks are in (for the process's life)
void* const* plainVtable = nullptr;      // d3d11's device vtable (the throwaway's): a device on no copy points at it
void* functionTargets[5] = {};
std::atomic<uint64_t> adoptionRefusals{0};  // calling modules refused
std::mutex verdictMutex;
std::vector<std::pair<HMODULE, bool>> verdicts;  // each calling module's verdict, said once (under verdictMutex)
HMODULE d3d11Module = nullptr;                   // the d3d11.dll whose functions are hooked (the system's)
// Modules whose code sits between a device's vtable and d3d11's functions: another hooker that overwrote d3d11's own
// vtable entries in place (found at the install, before the hooks go on; read-only after). A call coming through one is
// judged by the first module outside them, d3d11.dll and dxgi.dll on the stack.
std::vector<HMODULE> passThrough;
std::atomic<int> adoptionState{0};    // 0 not asked, 1 the hooks in, 2 refused (mvr_probe_adoption_state)
std::atomic<int> patchedEntries{0};   // of the five entries, those another hooker had overwritten in place

// The module a call on an unknown device is judged by: its caller's, or (a call from inside d3d11.dll or dxgi.dll, e.g.
// the swap chain's buffers; from another hooker's thunk in a patched vtable entry; from code in no module) the first
// module outside those on this thread's stack past the caller's frame.
// `patcher`: a module the device's own vtable entries lead into (another hooker that patched them after the install).
bool passed_through(HMODULE m, HMODULE patcher = nullptr) {
    return !m || m == patcher || m == d3d11Module || m == GetModuleHandleW(L"d3d11.dll") ||
           m == GetModuleHandleW(L"dxgi.dll") || std::find(passThrough.begin(), passThrough.end(), m) != passThrough.end();
}
// Whether a module is the game's own (creator_is_game), cached (no log: adopts() says refusals).
bool game_module(HMODULE m) {
    static std::mutex mutex;
    static std::vector<std::pair<HMODULE, bool>> known;
    std::lock_guard guard(mutex);
    for (const auto& [module, yes] : known)
        if (module == m)
            return yes;
    const bool yes = creator_is_game(m, nullptr);
    if (known.size() < 64)
        known.emplace_back(m, yes);
    return yes;
}
// The module outside d3d11.dll and the game's own one of the device's five entries leads into, if the caller is in it
// (null: none): another hooker that patched the entries after the install.
HMODULE entry_patcher(ID3D11Device* device, HMODULE by) {
    if (!device || !by || by == d3d11Module || game_module(by))
        return nullptr;
    void* const* vt = *reinterpret_cast<void* const* const*>(device);
    for (int slot : {kCreateInputLayoutSlot, kCreateVertexShaderSlot, kCreatePixelShaderSlot, kCreateTexture2DSlot})
        if (simqvfr::readable(vt + slot, sizeof(void*)) && module_at(vt[slot]) == by)
            return by;
    return nullptr;
}
__declspec(noinline) HMODULE judged_module(void* caller, ID3D11Device* device) {
    if (callerOverride.load(std::memory_order_acquire))
        return callerModule.load(std::memory_order_acquire);
    const HMODULE m = module_at(caller);
    const HMODULE patcher = entry_patcher(device, m);
    if (patcher) {
        static std::atomic<int> said{0};
        if (said.fetch_add(1) < 4) {
            const std::wstring path = module_path(patcher);
            simqvfr::logf("lmu mvr probe: adoption: a call came through %ls's code in the device's own vtable (patched "
                          "there by it): judged by its caller on the stack",
                          path.c_str());
        }
    }
    if (!passed_through(m, patcher))
        return m;
    void* frames[62] = {};
    const USHORT n = RtlCaptureStackBackTrace(0, 62, frames, nullptr);
    bool past = false;
    for (USHORT i = 0; i < n; ++i) {
        past = past || frames[i] == caller;
        if (!past)
            continue;
        const HMODULE f = module_at(frames[i]);
        if (!passed_through(f, patcher))
            return f;
    }
    return m;
}

// Whether a call by module `m` adopts the device it's on (each module's verdict cached and its refusal said once).
bool adopts(HMODULE m) {
    {
        std::lock_guard guard(verdictMutex);
        for (const auto& [module, yes] : verdicts)
            if (module == m)
                return yes;
    }
    std::string why;
    const bool yes = creator_is_game(m, &why);
    std::lock_guard guard(verdictMutex);
    for (const auto& [module, said] : verdicts)
        if (module == m)
            return said;
    if (verdicts.size() < 64)
        verdicts.emplace_back(m, yes);
    if (!yes) {
        adoptionRefusals.fetch_add(1, std::memory_order_relaxed);
        if (verdicts.size() <= 16) {
            const std::wstring path = module_path(m);
            simqvfr::logf("lmu mvr probe: D3D11 calls by %ls on a device not hooked: not adopted (%s; only the game's own "
                          "code adopts its device, SQVFR_MVS_ADOPT_EXISTING_DEVICE)",
                          path.empty() ? L"?" : path.c_str(), why.c_str());
        }
    }
    return yes;
}

// The hooked device a call that reached d3d11's function (not through a copy's entry) is served as, adopting it if
// the game's own code made the call; -1: none (the call goes straight on). `texture`: a texture call, which a known
// device needs served only while a widening rule is set.
int served_index(ID3D11Device* device, const char* call, void* caller, bool texture) {
    if (!device)
        return -1;
    void* const* vt = *reinterpret_cast<void* const* const*>(device);
    if (vt != plainVtable) {
        // On a copy (ours: a call made past it, e.g. by a thread that read the vtable before the copy went in), or on
        // another tool's vtable (judged below like any device).
        if (texture && !simqvfr::widen::active())
            return -1;
        std::lock_guard guard(hookMutex);
        for (int i = 0; i < hookedCount; ++i)
            if (hookedDevices[i].device == device && hookedDevices[i].vtable.installed())
                return i;
    }
    const HMODULE by = judged_module(caller, device);
    if (!adopts(by))
        return -1;
    // (a device another thread adopted meanwhile: its record, nothing hooked twice)
    HookedDevice* h = hook_shaders(device, (std::string("adopted at its first ") + call).c_str(), true, call, by);
    return h ? static_cast<int>(h - hookedDevices) : -1;
}

// The process's life (the DLL is pinned in the game's process): after its state is torn down at the process's exit,
// every call goes straight on. Declared after the state above: constructed after it, destroyed before it.
std::atomic<bool> serviceAlive{true};
struct AliveGuard {
    ~AliveGuard() { serviceAlive.store(false, std::memory_order_release); }
} aliveGuard;

bool pass_on() { return serving != 0 || !serviceAlive.load(std::memory_order_acquire); }

HRESULT STDMETHODCALLTYPE fn_input_layout(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count,
                                          const void* code, SIZE_T size, ID3D11InputLayout** layout) {
    const int i = pass_on() ? -1 : served_index(device, "CreateInputLayout", _ReturnAddress(), false);
    if (i < 0)
        return realLayout(device, elements, count, code, size, layout);
    const FunctionScope scope;
    return serve_input_layout(i, device, elements, count, code, size, layout);
}
HRESULT STDMETHODCALLTYPE fn_vertex_shader(ID3D11Device* device, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage,
                                           ID3D11VertexShader** shader) {
    const int i = pass_on() ? -1 : served_index(device, "CreateVertexShader", _ReturnAddress(), false);
    if (i < 0)
        return realVertex(device, code, size, linkage, shader);
    const FunctionScope scope;
    return serve_vertex_shader(i, device, code, size, linkage, shader);
}
HRESULT STDMETHODCALLTYPE fn_pixel_shader(ID3D11Device* device, const void* code, SIZE_T size, ID3D11ClassLinkage* linkage,
                                          ID3D11PixelShader** shader) {
    const int i = pass_on() ? -1 : served_index(device, "CreatePixelShader", _ReturnAddress(), false);
    if (i < 0)
        return realPixel(device, code, size, linkage, shader);
    const FunctionScope scope;
    return serve_pixel_shader(i, device, code, size, linkage, shader);
}
HRESULT STDMETHODCALLTYPE fn_texture2d(ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc,
                                       const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    void* const caller = _ReturnAddress();
    const int i = pass_on() ? -1 : served_index(device, "CreateTexture2D", caller, true);
    if (i < 0)
        return realTexture2D(device, desc, init, out);
    const FunctionScope scope;
    return serve_texture2d(i, device, desc, init, out, caller);
}
HRESULT STDMETHODCALLTYPE fn_texture2d1(ID3D11Device3* device, const D3D11_TEXTURE2D_DESC1* desc,
                                        const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D1** out) {
    void* const caller = _ReturnAddress();
    const int i = pass_on() ? -1 : served_index(device, "CreateTexture2D1", caller, true);
    if (i < 0)
        return realTexture2D1(device, desc, init, out);
    const FunctionScope scope;
    return serve_texture2d1(i, device, desc, init, out, caller);
}

// ---- What the install finds (logged once with the option on): where a device's methods lead ----

const char* const kFunctionNames[5] = {"CreateInputLayout", "CreateVertexShader", "CreatePixelShader", "CreateTexture2D",
                                       "CreateTexture2D1"};
constexpr int kFunctionSlots[5] = {kCreateInputLayoutSlot, kCreateVertexShaderSlot, kCreatePixelShaderSlot,
                                   kCreateTexture2DSlot, kCreateTexture2D1Slot};

// "C:\full\path\module.dll+0x1234", or null when `p` lies in no module.
std::string module_and_offset(const void* p) {
    const HMODULE m = p ? module_at(p) : nullptr;
    if (!m)
        return std::string();
    const std::wstring path = module_path(m);
    char out[MAX_PATH * 3 + 32];
    std::snprintf(out, sizeof(out), "%ls+0x%llx", path.empty() ? L"?" : path.c_str(),
                  static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(m)));
    return out;
}

// One jump thunk followed: `jmp rel32`, `jmp [rip+disp32]`, `mov rax, imm64; jmp rax`. Null: none of those (or unreadable).
const void* thunk_target(const void* p) {
    if (!p || !simqvfr::readable(p, 16))
        return nullptr;
    const auto* b = static_cast<const uint8_t*>(p);
    if (b[0] == 0xE9) {
        int32_t rel;
        std::memcpy(&rel, b + 1, 4);
        return b + 5 + rel;
    }
    if (b[0] == 0xFF && b[1] == 0x25) {
        int32_t disp;
        std::memcpy(&disp, b + 2, 4);
        const void* slot = b + 6 + disp;
        void* to = nullptr;
        if (simqvfr::readable(slot, sizeof(to)))
            std::memcpy(&to, slot, sizeof(to));
        return to;
    }
    if (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0) {
        void* to = nullptr;
        std::memcpy(&to, b + 2, sizeof(to));
        return to;
    }
    return nullptr;
}

// Where a code address lies: its module and offset, or "in no module" with its first 16 bytes and the module a jump
// thunk there leads to.
std::string where(const void* p) {
    if (!p)
        return "null";
    std::string at = module_and_offset(p);
    if (!at.empty())
        return at;
    char text[256];
    int n = std::snprintf(text, sizeof(text), "%p in no module", p);
    if (simqvfr::readable(p, 16)) {
        n += std::snprintf(text + n, sizeof(text) - n, " (bytes");
        for (int i = 0; i < 16; ++i)
            n += std::snprintf(text + n, sizeof(text) - n, " %02x", static_cast<const uint8_t*>(p)[i]);
        const void* to = thunk_target(p);
        const std::string dest = to ? module_and_offset(to) : std::string();
        std::snprintf(text + n, sizeof(text) - n, "%s%s)", to ? "; a jump to " : "",
                      to ? (dest.empty() ? "code in no module" : dest.c_str()) : "");
    } else {
        std::snprintf(text + n, sizeof(text) - n, " (unreadable)");
    }
    return text;
}

// d3d11.dll's file as loaded (the same build: its header's time stamp and image size), for the entries and exports as
// the file holds them (relocated to where the module lies). Read once.
struct ModuleFile {
    std::vector<uint8_t> bytes;
    const IMAGE_NT_HEADERS64* nt = nullptr;
    std::string why;  // when unusable
};
ModuleFile& module_file(HMODULE m) {
    static ModuleFile file;
    static bool read = false;
    if (read)
        return file;
    read = true;
    const std::wstring path = module_path(m);
    HANDLE h = path.empty() ? INVALID_HANDLE_VALUE
                            : CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                          OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER size{};
    if (h == INVALID_HANDLE_VALUE || !GetFileSizeEx(h, &size) || size.QuadPart < 4096 || size.QuadPart > (64 << 20)) {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
        file.why = "its file couldn't be read";
        return file;
    }
    file.bytes.resize(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    const bool ok = ReadFile(h, file.bytes.data(), static_cast<DWORD>(file.bytes.size()), &got, nullptr) &&
                    got == file.bytes.size();
    CloseHandle(h);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.bytes.data());
    if (!ok || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > file.bytes.size()) {
        file.why = "its file isn't a readable image";
        file.bytes.clear();
        return file;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file.bytes.data() + dos->e_lfanew);
    const auto* memDos = reinterpret_cast<const IMAGE_DOS_HEADER*>(m);
    const auto* memNt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const uint8_t*>(m) + memDos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
        nt->FileHeader.TimeDateStamp != memNt->FileHeader.TimeDateStamp ||
        nt->OptionalHeader.SizeOfImage != memNt->OptionalHeader.SizeOfImage) {
        file.why = "its file on disk isn't the build loaded (replaced since?)";
        file.bytes.clear();
        return file;
    }
    file.nt = nt;
    return file;
}

// The file offset of `rva` (false: in no section's raw data).
bool file_offset(const ModuleFile& f, uint32_t rva, size_t bytes, size_t& out) {
    const auto* section = IMAGE_FIRST_SECTION(f.nt);
    for (WORD i = 0; i < f.nt->FileHeader.NumberOfSections; ++i, ++section)
        if (rva >= section->VirtualAddress && rva + bytes <= section->VirtualAddress + section->SizeOfRawData) {
            out = rva - section->VirtualAddress + section->PointerToRawData;
            return out + bytes <= f.bytes.size();
        }
    return false;
}

// Whether `rva` lies in an executable section of the module.
bool executable_rva(const IMAGE_NT_HEADERS64* nt, uintptr_t rva) {
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
        if (rva >= section->VirtualAddress && rva < section->VirtualAddress + section->Misc.VirtualSize)
            return (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    return false;
}

// The pointer the file holds at the module's address `slot` (a vtable entry in its read-only data), relocated to where
// the module lies: d3d11's own entry whatever was written over it since. Null with `why`.
void* pristine_pointer(HMODULE m, const void* slot, std::string& why) {
    ModuleFile& f = module_file(m);
    if (!f.nt) {
        why = f.why;
        return nullptr;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(m);
    const uintptr_t rva = reinterpret_cast<uintptr_t>(slot) - base;
    size_t at = 0;
    if (reinterpret_cast<uintptr_t>(slot) < base || rva >= f.nt->OptionalHeader.SizeOfImage ||
        !file_offset(f, static_cast<uint32_t>(rva), sizeof(uint64_t), at)) {
        why = "the vtable entry isn't in its file's sections";
        return nullptr;
    }
    uint64_t value = 0;
    std::memcpy(&value, f.bytes.data() + at, sizeof(value));
    const uint64_t preferred = f.nt->OptionalHeader.ImageBase;
    if (value < preferred || value - preferred >= f.nt->OptionalHeader.SizeOfImage ||
        !executable_rva(f.nt, static_cast<uintptr_t>(value - preferred))) {
        why = "its file's entry isn't code of its own";
        return nullptr;
    }
    return reinterpret_cast<void*>(base + static_cast<uintptr_t>(value - preferred));
}

// The export as the module's file names it (its export table on disk), relocated: the real function even where the
// loaded export table was patched. Null when not found.
void* pristine_export(HMODULE m, const char* name) {
    ModuleFile& f = module_file(m);
    if (!f.nt)
        return nullptr;
    const IMAGE_DATA_DIRECTORY dir = f.nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    size_t at = 0;
    if (!dir.VirtualAddress || !file_offset(f, dir.VirtualAddress, sizeof(IMAGE_EXPORT_DIRECTORY), at))
        return nullptr;
    IMAGE_EXPORT_DIRECTORY e;
    std::memcpy(&e, f.bytes.data() + at, sizeof(e));
    for (DWORD i = 0; i < e.NumberOfNames; ++i) {
        size_t nameAt = 0, ordinalAt = 0, functionAt = 0, textAt = 0;
        uint32_t nameRva = 0;
        uint16_t ordinal = 0;
        uint32_t functionRva = 0;
        if (!file_offset(f, e.AddressOfNames + i * 4, 4, nameAt))
            return nullptr;
        std::memcpy(&nameRva, f.bytes.data() + nameAt, 4);
        const size_t length = std::strlen(name) + 1;
        if (!file_offset(f, nameRva, length, textAt) || std::memcmp(f.bytes.data() + textAt, name, length) != 0)
            continue;
        if (!file_offset(f, e.AddressOfNameOrdinals + i * 2, 2, ordinalAt))
            return nullptr;
        std::memcpy(&ordinal, f.bytes.data() + ordinalAt, 2);
        if (!file_offset(f, e.AddressOfFunctions + ordinal * 4u, 4, functionAt))
            return nullptr;
        std::memcpy(&functionRva, f.bytes.data() + functionAt, 4);
        if (functionRva >= dir.VirtualAddress && functionRva < dir.VirtualAddress + dir.Size)
            return nullptr;  // forwarded
        return executable_rva(f.nt, functionRva) ? reinterpret_cast<uint8_t*>(m) + functionRva : nullptr;
    }
    return nullptr;
}

// A device's vtable and its five entries, said once for `what` (the throwaway, the first device creation made, the
// session's device): where each leads, against the functions hooked.
void describe_device(const char* what, ID3D11Device* device) {
    if (!device)
        return;
    void* const* vt = *reinterpret_cast<void* const* const*>(device);
    std::string line = std::string("lmu mvr probe: adoption diagnostics: ") + what + ": vtable " + where(vt) +
                       (vt == plainVtable ? " (d3d11's, the throwaway's)" : "");
    for (int i = 0; i < 5; ++i) {
        void* entry = simqvfr::readable(vt + kFunctionSlots[i], sizeof(void*)) ? vt[kFunctionSlots[i]] : nullptr;
        if (i == 4 && vt != plainVtable && plainVtable)
            entry = nullptr;  // (a vtable of another class may be shorter: not read past CreateTexture2D)
        line += std::string("; ") + kFunctionNames[i] + " " + (entry ? where(entry) : std::string("not read"));
        if (entry && functionHooks.load() && entry == functionTargets[i])
            line += " (hooked)";
    }
    simqvfr::log_line(line.c_str());
}

// The install's half (before device creation is hooked, so the throwaway device passes no hook of ours): d3d11's own
// five functions found from a throwaway device's vtable and d3d11.dll's file, checked, hooked; every step logged. False
// (logged, naming the function and the module): the option refused, nothing hooked.
bool hook_device_functions() {
    const auto refuse = [](const std::string& why) {
        adoptionState.store(2, std::memory_order_release);
        simqvfr::logf("lmu mvr probe: SQVFR_MVS_ADOPT_EXISTING_DEVICE refused (%s): a device made before the layer "
                      "loaded is seen only from its session (hooked late)",
                      why.c_str());
        return false;
    };
    // The system's d3d11.dll (a proxy of the same name in the game's folder would be a wrapper of it).
    wchar_t system[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(system, MAX_PATH);
    HMODULE d3d11 = n && n < MAX_PATH - 12 ? GetModuleHandleW((std::wstring(system) + L"\\d3d11.dll").c_str()) : nullptr;
    const HMODULE named = GetModuleHandleW(L"d3d11.dll");
    if (!d3d11)
        d3d11 = named;
    if (!d3d11)
        return refuse("d3d11.dll isn't loaded: no device can exist yet");
    d3d11Module = d3d11;
    const std::wstring d3d11Path = module_path(d3d11);
    void* exported = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice"));
    void* fromFile = pristine_export(d3d11, "D3D11CreateDevice");
    std::string exportNote = "D3D11CreateDevice " + where(exported);
    if (exported && module_at(exported) != d3d11) {
        exportNote += fromFile ? " (its export table points elsewhere: the file's export used, " + where(fromFile) + ")"
                               : " (its export table points elsewhere, and the file's couldn't be read)";
    }
    const auto create = reinterpret_cast<CreateDeviceFn>(exported && module_at(exported) != d3d11 && fromFile ? fromFile
                                                                                                             : exported);
    simqvfr::logf("lmu mvr probe: adoption diagnostics: d3d11.dll %ls%s; %s", d3d11Path.c_str(),
                  named && named != d3d11 ? (std::string(" (another module named d3d11.dll is loaded: ") +
                                             module_and_offset(named) + ")").c_str()
                                          : "",
                  exportNote.c_str());
    if (!create)
        return refuse("d3d11.dll exports no D3D11CreateDevice");
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    const char* kind = "hardware";
    if (FAILED(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                      nullptr)) ||
        !device) {
        kind = "WARP";
        device.Reset();
        if (FAILED(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                          nullptr)) ||
            !device)
            return refuse("no throwaway D3D11 device could be made to read the functions from");
    }
    Microsoft::WRL::ComPtr<ID3D11Device3> device3;
    void* const* vt = *reinterpret_cast<void* const* const*>(device.Get());
    const bool has3 = SUCCEEDED(device.As(&device3)) && device3 &&
                      *reinterpret_cast<void* const* const*>(device3.Get()) == vt;
    void* entries[5] = {};
    for (int i = 0; i < 5; ++i)
        entries[i] = i < 4 || has3 ? vt[kFunctionSlots[i]] : nullptr;
    {
        std::string line = std::string("lmu mvr probe: adoption diagnostics: the throwaway ") + kind + " device: vtable " +
                           where(vt);
        for (int i = 0; i < 5; ++i)
            line += std::string("; ") + kFunctionNames[i] + " " + (entries[i] ? where(entries[i]) : std::string("none"));
        simqvfr::log_line(line.c_str());
    }
    device3.Reset();
    device.Reset();  // released before anything is hooked
    if (module_at(vt) != d3d11)
        return refuse("the throwaway device is a wrapper: its vtable lies in " + where(vt) +
                      ", not in d3d11.dll: d3d11's own functions can't be read from it");
    // Each entry against the file's: an entry overwritten in place by another hooker leads to its code first; d3d11's
    // own function (the file's entry) is the one hooked, and calls coming through the hooker are judged by its caller.
    void* fns[5] = {};
    std::vector<HMODULE> patchers;
    int patched = 0;
    std::string path = "the file's entries";
    for (int i = 0; i < 5; ++i) {
        if (!entries[i])
            continue;
        std::string why;
        void* pristine = pristine_pointer(d3d11, vt + kFunctionSlots[i], why);
        if (pristine) {
            fns[i] = pristine;
            if (entries[i] != pristine) {
                ++patched;
                // Calls coming through the hooker's code: judged by its caller, unless that code is the game's own
                // (Custom Shaders Patch's, in the game's folder), whose calls adopt as they are.
                const HMODULE by = module_at(entries[i]);
                std::string notGame;
                const bool game = by && creator_is_game(by, &notGame);
                if (by && by != d3d11 && !game && std::find(patchers.begin(), patchers.end(), by) == patchers.end())
                    patchers.push_back(by);
                simqvfr::logf("lmu mvr probe: adoption: d3d11's %s entry was overwritten in place (it leads to %s): "
                              "d3d11's own %s hooked instead; calls coming through that code %s",
                              kFunctionNames[i], where(entries[i]).c_str(), where(pristine).c_str(),
                              game ? "are the game's own (it lies in the game's folder)"
                                   : ("are judged by their caller on the stack (" + notGame + ")").c_str());
            }
        } else if (module_at(entries[i]) == d3d11) {
            fns[i] = entries[i];  // the file unusable: the entry as it is (it is d3d11's own code)
            path = "the entries in memory (" + why + ")";
        } else {
            return refuse(std::string(kFunctionNames[i]) + "'s entry leads to " + where(entries[i]) +
                          ", outside d3d11.dll, and d3d11's own couldn't be read from its file: " + why);
        }
    }
    for (int i = 0; i < 5; ++i)
        for (int j = 0; j < i; ++j)
            if (fns[i] && fns[i] == fns[j])
                return refuse(std::string(kFunctionNames[j]) + " and " + kFunctionNames[i] + " are one function, " +
                              where(fns[i]));
    void* detours[5] = {reinterpret_cast<void*>(&fn_input_layout), reinterpret_cast<void*>(&fn_vertex_shader),
                        reinterpret_cast<void*>(&fn_pixel_shader), reinterpret_cast<void*>(&fn_texture2d),
                        reinterpret_cast<void*>(&fn_texture2d1)};
    void** originals[5] = {reinterpret_cast<void**>(&realLayout), reinterpret_cast<void**>(&realVertex),
                           reinterpret_cast<void**>(&realPixel), reinterpret_cast<void**>(&realTexture2D),
                           reinterpret_cast<void**>(&realTexture2D1)};
    // Made first, all, then turned on together: none on unless every one could be made.
    for (int made = 0; made < 5; ++made) {
        if (!fns[made])
            continue;
        const MH_STATUS s = MH_CreateHook(fns[made], detours[made], originals[made]);
        if (s != MH_OK) {
            for (int j = 0; j < made; ++j)
                if (fns[j])
                    MH_RemoveHook(fns[j]);
            return refuse(std::string(kFunctionNames[made]) + " at " + where(fns[made]) + " couldn't be hooked: " +
                          (s == MH_ERROR_ALREADY_CREATED ? "another hook of ours is on it" : MH_StatusToString(s)));
        }
    }
    plainVtable = vt;
    passThrough = patchers;
    for (int i = 0; i < 5; ++i)
        functionTargets[i] = fns[i];
    for (void* f : fns)
        if (f)
            MH_QueueEnableHook(f);
    if (MH_ApplyQueued() != MH_OK) {
        for (void* f : fns)
            if (f)
                MH_RemoveHook(f);
        passThrough.clear();
        return refuse("the hooks couldn't be turned on");
    }
    patchedEntries.store(patched, std::memory_order_release);
    nestedPassOn.store(true, std::memory_order_release);
    functionHooks.store(true, std::memory_order_release);
    adoptionState.store(1, std::memory_order_release);
    std::string through;
    for (HMODULE m : patchers)
        through += (through.empty() ? "" : ", ") + module_and_offset(m);
    simqvfr::logf("lmu mvr probe: SQVFR_MVS_ADOPT_EXISTING_DEVICE: %ls's CreateInputLayout, CreateVertexShader, "
                  "CreatePixelShader, CreateTexture2D%s hooked (d3d11's own functions, from %s and a throwaway %s device, "
                  "released, %.1f ms; %d of its entries overwritten in place by another hooker%s%s): the game's existing "
                  "device is adopted at its first such call by its own code",
                  d3d11Path.c_str(), fns[4] ? " and CreateTexture2D1" : "", path.c_str(), kind, ms_since(start), patched,
                  through.empty() ? "" : ", calls through ", through.c_str());
    return true;
}

}  // namespace

void mvr_probe_position_twins(bool on) { positionTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_own_pixel_loads(bool on) { ownLoadsTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_pixel_position_twins(bool on) { pixelPositionTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_ms_dims_twins(bool on) { msDimsTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_mark_seen(bool on) { markSeen.store(on, std::memory_order_relaxed); }
uint64_t mvr_probe_seen_marked() { return seenMarked.load(std::memory_order_relaxed); }
void mvr_probe_sample_scale_twins(bool on) { sampleScaleTwins.store(on, std::memory_order_relaxed); }
void mvr_probe_shader_resources(bool on) { shaderResources.store(on, std::memory_order_relaxed); }
void mvr_probe_input_echo(bool on) { inputEcho.store(on, std::memory_order_relaxed); }
void mvr_probe_screen_mark_twins(bool on) { screenMarkTwins.store(on, std::memory_order_relaxed); }
bool mvr_probe_screen_mark_twins_available() { return true; }
bool mvr_probe_screen_mark_twins_asked() { return screenMarkTwins.load(std::memory_order_relaxed); }
uint64_t mvr_probe_input_echoes() { return inputEchoes.load(std::memory_order_relaxed); }
uint64_t mvr_probe_shader_resources_given() { return resourcesGiven.load(std::memory_order_relaxed); }
void mvr_probe_dump_shaders(bool on) { dumpShaders.store(on, std::memory_order_relaxed); }
uint64_t mvr_probe_shaders_dumped() { return shadersDumped.load(std::memory_order_relaxed); }
void mvr_probe_keep_device_hooks(bool on) { keepDeviceHooks.store(on, std::memory_order_release); }
bool mvr_probe_keeps_device_hooks() { return keepDeviceHooks.load(std::memory_order_acquire); }
void mvr_probe_adopt_existing(bool on) {
    if (installed.load(std::memory_order_relaxed) && on != adoptExisting.load()) {
        simqvfr::logf("lmu mvr probe: SQVFR_MVS_ADOPT_EXISTING_DEVICE %s after multi_view_shaders_install: ignored (set it "
                      "before the install)",
                      on ? "on" : "off");
        return;
    }
    adoptExisting.store(on, std::memory_order_release);
}
bool mvr_probe_adopts_existing() { return adoptExisting.load(std::memory_order_acquire); }
bool mvr_probe_device_functions_hooked() { return functionHooks.load(std::memory_order_acquire); }
int mvr_probe_adoption_state() { return adoptionState.load(std::memory_order_acquire); }
int mvr_probe_adoption_patched_entries() { return patchedEntries.load(std::memory_order_acquire); }
void* mvr_probe_device_function(int which) {
    return which >= 0 && which < 5 && functionHooks.load(std::memory_order_acquire) ? functionTargets[which] : nullptr;
}
std::string mvr_probe_where(const void* address) { return where(address); }
void* mvr_probe_file_entry(void* module, const void* slot, std::string& why) {
    if (!module || !slot) {
        why = "no module or entry";
        return nullptr;
    }
    return pristine_pointer(static_cast<HMODULE>(module), slot, why);
}
int mvr_probe_adopted_devices() {
    std::lock_guard guard(hookMutex);
    int n = 0;
    for (int i = 0; i < hookedCount; ++i)
        n += hookedDevices[i].adopted ? 1 : 0;
    return n;
}
int mvr_probe_hooked_devices() {
    std::lock_guard guard(hookMutex);
    return hookedCount;
}
SessionDevice mvr_probe_session_device() {
    SessionDevice s;
    std::lock_guard guard(hookMutex);
    const HookedDevice* h = sessionHook;
    if (!h)
        return s;
    s.kind = h->adopted ? SessionDeviceKind::adopted : h->late ? SessionDeviceKind::hookedLate : SessionDeviceKind::hookedAtCreation;
    s.hookedQpc = h->hookedQpc;
    s.vertexShaders = h->vertexSeen.load(std::memory_order_relaxed);
    s.pixelShaders = h->pixelSeen.load(std::memory_order_relaxed);
    s.inputLayouts = h->layoutsSeen.load(std::memory_order_relaxed);
    s.textures = h->texturesSeen.load(std::memory_order_relaxed);
    return s;
}
bool mvr_probe_device_creation_hooked() {
    for (void* target : deviceCreation)
        if (target)
            return true;
    return false;
}
void mvr_probe_test_creator(bool given, void* module) {
    callerModule.store(static_cast<HMODULE>(module), std::memory_order_release);
    callerOverride.store(given, std::memory_order_release);
}
bool mvr_probe_creator_is_game(void* module, std::string* why) { return creator_is_game(static_cast<HMODULE>(module), why); }
bool mvr_probe_installed() { return installed.load(std::memory_order_relaxed); }
int mvr_probe_texture_entries() {
    textureEntriesWanted.store(true, std::memory_order_release);
    std::lock_guard guard(hookMutex);
    int n = 0;
    for (int i = 0; i < hookedCount; ++i)
        n += add_texture_entries(i) ? 1 : 0;
    return n;
}
uint64_t mvr_probe_nested_creations() { return nestedCreations.load(std::memory_order_relaxed); }
__declspec(noinline) void* mvr_probe_test_judge(const void* caller) {
    return module_at(outer_caller(const_cast<void*>(caller)));  // (as a detour calls it: its caller's frame next)
}
uint64_t mvr_probe_stack_judged_creations() { return stackJudged.load(std::memory_order_relaxed); }
void mvr_probe_tint_rows(bool on) { tintRows.store(on, std::memory_order_relaxed); }
void mvr_probe_cb_rows(bool on) { cbRows.store(on, std::memory_order_relaxed); }
void mvr_probe_shader_observer(MvrShaderObserver observer) { shaderObserver.store(observer, std::memory_order_release); }

bool mvr_probe_install(const wchar_t* ini, bool attachTwins, bool nameShaders) {
    installed.store(true, std::memory_order_relaxed);
    dump = ini && GetPrivateProfileIntW(L"experiment", L"lmu_mvr_dump", 0, ini) != 0;
    attach = attachTwins;
    // Texture sharpening's twins only when it's on at launch (as its hook, qvfr_frame.cpp install_mvr).
    makeBiasTwins = attach && ini && simqvfr::read_dlss_settings(ini).textureSharpening != 0;
    {  // other cars' motion: as the adapter decides it (games/lmu/adapter.cpp): the player's [dlss] car_vectors with
       // DLSS on, or the diagnostics' lmu_car_track / lmu_car_vectors above 0
        const simqvfr::DlssSettings player = ini ? simqvfr::read_dlss_settings(ini) : simqvfr::DlssSettings{};
        // (DLSS on, or frame generation's vectors with it off: dlss_flow_key.h)
        const bool playerCars =
            (player.on || simqvfr::framegen_wanted(ini)) && player.carVectors && !::lmu::dlss_flow_replaces_cars(ini);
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
    {  // development builds only (dev_build.h): a release ignores it, and the log says so
        const bool asked = ini && GetPrivateProfileIntW(L"experiment", L"multi_view_force_nvidia", 0, ini) != 0;
        forceNvidia = asked && simqvfr::kDevBuild;
        if (asked && !simqvfr::kDevBuild)
            simqvfr::log_line("lmu mvr probe: [experiment] multi_view_force_nvidia=1 ignored: only a development build "
                              "honours it");
    }
    // Every shader named by its checksum when the mod asks (the LMU mod's YEBIS roles and lens mask come from that).
    markChecksums = attach && nameShaders;
    underRenderDoc = GetModuleHandleW(L"renderdoc.dll") != nullptr;
    if (!simqvfr::minhook_ready("lmu mvr probe", "; probe off"))
        return false;
    // SQVFR_MVS_ADOPT_EXISTING_DEVICE: D3D11's device functions hooked first (their throwaway device made before device
    // creation is hooked). Off (the default): nothing here.
    if (adoptExisting.load(std::memory_order_acquire) && !functionHooks.load())
        hook_device_functions();
    const bool device = MH_CreateHookApiEx(L"d3d11.dll", "D3D11CreateDevice", reinterpret_cast<void*>(&create_device),
                                           reinterpret_cast<void**>(&originalCreateDevice), &deviceCreation[0]) == MH_OK &&
                        MH_EnableHook(deviceCreation[0]) == MH_OK;
    const bool chain = MH_CreateHookApiEx(L"d3d11.dll", "D3D11CreateDeviceAndSwapChain",
                                          reinterpret_cast<void*>(&create_device_and_swap_chain),
                                          reinterpret_cast<void**>(&originalCreateDeviceAndSwapChain),
                                          &deviceCreation[1]) == MH_OK &&
                       MH_EnableHook(deviceCreation[1]) == MH_OK;
    simqvfr::logf("lmu mvr probe: on (%s)%s%s%s%s; device creation %s%s",
                  attach ? "each shader's twin attached for lmu_mvr" : "log only",
                  forceInstanced ? "; instancing, not NVIDIA's multi-view rendering (multi_view_software=1)" : "",
                  forceNvidia && !forceInstanced
                      ? "; NVIDIA's multi-view rendering even on a card without RTX (multi_view_force_nvidia=1)"
                      : "",
                  dump ? (markChecksums ? ", vertex and pixel shaders dumped to logs\\shaders" : ", shaders dumped to logs\\shaders")
                       : "",
                  markChecksums ? "; shaders named by checksum for the log's traces" : "",
                  device && chain ? "hooked" : "not hooked (the session's device instead)",
                  underRenderDoc ? "; under RenderDoc" : "");
    return true;
}

void mvr_probe_device(ID3D11Device* device) {
    // The default: device creation unhooked at the first session (the game's device is known from here; any device
    // made later, the runtime's among them, is left alone). With SQVFR_MVS_KEEP_DEVICE_HOOKS it stays, and only the
    // game's own devices are hooked from here (hook_at_creation).
    const bool keep = keepDeviceHooks.load(std::memory_order_acquire) && mvr_probe_device_creation_hooked();
    if (keep) {
        if (!pastFirstSession.load())
            simqvfr::log_line("lmu mvr probe: device creation stays hooked past this session (SQVFR_MVS_KEEP_DEVICE_HOOKS): "
                              "a device the game's own code makes later is seen from its creation; the runtime's and "
                              "other tools' devices made from now on are left alone");
    } else {
        unhook_device_creation();
    }
    pastFirstSession.store(true, std::memory_order_release);
    if (adoptExisting.load(std::memory_order_acquire) && device) {  // the session's device, once each (at most 4)
        static std::mutex saidMutex;
        static std::vector<ID3D11Device*> said;
        std::lock_guard guard(saidMutex);
        if (std::find(said.begin(), said.end(), device) == said.end() && said.size() < 4) {
            said.push_back(device);
            describe_device("the session's device", device);
        }
    }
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
        {
            std::lock_guard guard(hookMutex);
            sessionHook = &hookedDevices[index];
        }
        const HookedDevice& h = hookedDevices[index];
        if (h.adopted) {
            LARGE_INTEGER now, freq;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            const uint64_t vs = h.vertexSeen.load(), ps = h.pixelSeen.load(), layouts = h.layoutsSeen.load(),
                           textures = h.texturesSeen.load();
            simqvfr::logf("lmu mvr probe: the session's device was adopted at %s (%.1f s before this session), %llu "
                          "shaders (%llu vertex, %llu pixel; %llu input layouts) and %llu textures seen since; how many "
                          "shaders and layouts were made on it before its adoption isn't known (device %d of the %d "
                          "hooked; not hooked again)",
                          h.hookedClock, static_cast<double>(now.QuadPart - h.hookedQpc) / static_cast<double>(freq.QuadPart),
                          static_cast<unsigned long long>(vs + ps), static_cast<unsigned long long>(vs),
                          static_cast<unsigned long long>(ps), static_cast<unsigned long long>(layouts),
                          static_cast<unsigned long long>(textures), index + 1, before);
            return;
        }
        if (hookedDevices[index].late)
            simqvfr::logf("lmu mvr probe: the session's device is number %d of the %d hooked, hooked late at "
                          "xrCreateSession: shaders made before aren't seen",
                          index + 1, before);
        else if (before > 1)
            simqvfr::logf("lmu mvr probe: the session's device is number %d of the %d created (another tool's made "
                          "before or beside it): its shaders seen from its creation",
                          index + 1, before);
        return;
    }
    if (before)
        simqvfr::log_line("lmu mvr probe: the session's device isn't one of those created while hooked: its shaders "
                          "aren't seen");
    if (functionHooks.load(std::memory_order_acquire) && device) {
        // SQVFR_MVS_ADOPT_EXISTING_DEVICE on, yet the session's device wasn't adopted: why.
        void* const* vt = *reinterpret_cast<void* const* const*>(device);
        simqvfr::log_line(vt == plainVtable
                              ? "lmu mvr probe: the session's device wasn't adopted: no call by the game's own code on it "
                                "reached the hooked functions since the layer loaded"
                              : "lmu mvr probe: the session's device wasn't adopted: its methods aren't the hooked "
                                "d3d11.dll functions (the debug layer, a wrapper of another tool's, or another D3D11 "
                                "implementation)");
    }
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
                  "(max %.3f), NVAPI creation %.3f ms avg%s",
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
                  dump ? (", " + std::to_string(stats.dumped) + " dumped").c_str() : "");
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
    if (pixelPositionTwins.load(std::memory_order_relaxed)) {
        std::string why;
        for (const auto& [reason, count] : stats.pixelPositionRefused)
            why += (why.empty() ? "" : ", ") + reason + " x" + std::to_string(count);
        simqvfr::logf("lmu mvr probe: pixel-position twins: %llu pixel shaders given one (remap at pixel slot %u)%s%s, "
                      "%llu not created",
                      static_cast<unsigned long long>(stats.pixelPositionTwins), pixelRemapSlot.load(),
                      why.empty() ? "" : "; none for: ", why.c_str(),
                      static_cast<unsigned long long>(stats.pixelPositionFailed));
    }
    if (msDimsTwins.load(std::memory_order_relaxed)) {
        std::string why;
        for (const auto& [reason, count] : stats.msDimsRefused)
            why += (why.empty() ? "" : ", ") + reason + " x" + std::to_string(count);
        simqvfr::logf("lmu mvr probe: MS-dims twins: %llu pixel shaders ask a multisampled texture its size, %llu given "
                      "the twin (sizes at pixel slot %u, rows from %u)%s%s, %llu not created",
                      static_cast<unsigned long long>(stats.msDimsShaders),
                      static_cast<unsigned long long>(stats.msDimsTwins), pixelRemapSlot.load(),
                      sqvfr::kMultiViewMsDimsFirstRow, why.empty() ? "" : "; none for: ", why.c_str(),
                      static_cast<unsigned long long>(stats.msDimsFailed));
    }
    if (sampleScaleTwins.load(std::memory_order_relaxed)) {
        std::string why;
        for (const auto& [reason, count] : stats.sampleScaleRefused)
            why += (why.empty() ? "" : ", ") + reason + " x" + std::to_string(count);
        simqvfr::logf("lmu mvr probe: sample-scale twins: %llu pixel shaders sample a Texture2D, %llu given the twin "
                      "(scales at pixel slot %u, rows from %u)%s%s, %llu not created",
                      static_cast<unsigned long long>(stats.sampleScaleShaders),
                      static_cast<unsigned long long>(stats.sampleScaleTwins), pixelRemapSlot.load(),
                      sqvfr::kMultiViewSampleScaleFirstRow, why.empty() ? "" : "; none for: ", why.c_str(),
                      static_cast<unsigned long long>(stats.sampleScaleFailed));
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
        std::string markWhy;
        for (const auto& [why, count] : markRefused)
            markWhy += (markWhy.empty() ? "" : ", ") + why + " x" + std::to_string(count);
        simqvfr::logf(
            "lmu mvr probe: screen marks (dash digits): %llu slot twins given a screen mark twin, %llu of "
            "their mip bias twins%s%s%s, %llu not created",
            static_cast<unsigned long long>(markTwinned), static_cast<unsigned long long>(markBiasTwinned),
            markWhy.empty() ? "" : " (none for: ", markWhy.c_str(), markWhy.empty() ? "" : ")",
            static_cast<unsigned long long>(markFailed));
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

// The core marks no game's shaders since 2.0.2 (the ABI's SQVFR_MVC_YEBIS_* counters stay, always 0).
uint64_t mvr_probe_yebis_copies() { return 0; }
uint64_t mvr_probe_final_blits() { return 0; }

uint64_t mvr_shader_generation() { return shaderGeneration.load(std::memory_order_acquire); }
uint64_t mvr_pixel_shader_generation() { return pixelGeneration.load(std::memory_order_acquire); }

bool mvr_probe_remap_slots(uint32_t vertexSlot, uint32_t pixelSlot, std::string* why) {
    const char* refused = vertexSlot >= sqvfr::kMultiViewSlotCount || pixelSlot >= sqvfr::kMultiViewSlotCount
                              ? "a slot outside D3D11's 0-13"
                          : installed.load(std::memory_order_relaxed)
                              ? "after multi_view_shaders_install (set the slots before it)"
                          : twinsMade.load(std::memory_order_relaxed) ? "after twins were made" : nullptr;
    if (refused) {
        if (why)
            *why = refused;
        return false;
    }
    vertexRemapSlot.store(vertexSlot, std::memory_order_relaxed);
    pixelRemapSlot.store(pixelSlot, std::memory_order_relaxed);
    return true;
}
uint32_t mvr_probe_vertex_remap_slot() { return vertexRemapSlot.load(std::memory_order_relaxed); }
uint32_t mvr_probe_pixel_remap_slot() { return pixelRemapSlot.load(std::memory_order_relaxed); }

std::vector<uint8_t> mvr_twin_code(const void* code, size_t size, MvrTwinKind kind, std::string* why) {
    const auto* bytes = static_cast<const uint8_t*>(code);
    std::vector<uint8_t> out;
    std::string error;
    if (kind == MvrTwinKind::nvidia) {
        dxbc::SecondView v = dxbc::add_second_view(bytes, size, second_view_options());
        out = std::move(v.bytecode);
        error = std::move(v.error);
    } else {
        dxbc::InstancedView v = dxbc::add_instanced_view(bytes, size, instanced_view_options());
        out = std::move(v.bytecode);
        error = std::move(v.error);
    }
    if (why)
        *why = error;
    return out;
}

std::vector<uint8_t> mvr_pixel_twin_code(const void* code, size_t size, std::string* why, int* reads) {
    dxbc::PixelPositionRemap p =
        dxbc::add_pixel_position_remap(static_cast<const uint8_t*>(code), size, pixel_position_options());
    if (why)
        *why = p.error;
    if (reads)
        *reads = p.reads;
    return std::move(p.bytecode);
}

std::vector<uint8_t> mvr_sample_scale_twin_code(const void* code, size_t size, std::string* why, int* samples) {
    dxbc::SampleScale s = dxbc::add_sample_scale(static_cast<const uint8_t*>(code), size, sample_scale_options());
    if (why)
        *why = s.error;
    if (samples)
        *samples = s.samples;
    return std::move(s.bytecode);
}

std::vector<uint8_t> mvr_ms_dims_twin_code(const void* code, size_t size, std::string* why, int* reads) {
    dxbc::MsDims m = dxbc::add_ms_dims(static_cast<const uint8_t*>(code), size, ms_dims_options());
    if (why)
        *why = m.error;
    if (reads)
        *reads = m.reads;
    return std::move(m.bytecode);
}

bool mvr_world_matrix_place(const void* code, size_t size, unsigned& slot, unsigned& offset) {
    UINT s = 0, o = 0;
    if (!code || !size || !world_matrix_slot(code, size, s, o))
        return false;
    slot = s;
    offset = o;
    return true;
}

}  // namespace simqvfr::mvs
