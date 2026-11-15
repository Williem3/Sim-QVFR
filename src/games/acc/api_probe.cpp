// ACC's API-level probe (api_probe.h).
#include "api_probe.h"

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../../engine/context_hooks.h"
#include "../../engine/dxbc_patch.h"
#include "../../engine/nvapi_stereo.h"
#include "../../engine/object_vtable.h"
#include "../../log.h"
#include "MinHook.h"

namespace acc {
namespace {

namespace dxbc = simqvfr::dxbc;
namespace hooks = simqvfr::context_hooks;
using Microsoft::WRL::ComPtr;

// Each game shader's id (its checksum's first 8 bytes) and what its signature says, as private data on it.
constexpr GUID kShaderInfoGuid = {0x4b2e91c7, 0x6a3d, 0x4f08, {0x95, 0x1c, 0x2d, 0x7e, 0xa8, 0x43, 0x60, 0xbf}};
enum ShaderFlag : uint32_t {
    kReadsPosition = 1,    // pixel shader: SV_Position x or y read
    kEyeIndex = 2,         // pixel shader: UE's PACKED_EYE_INDEX input; vertex shader: that output
    kReadsInstance = 4,    // vertex shader: SV_InstanceID read
    kClipDistance = 8,     // vertex shader: SV_ClipDistance written
    kReflection = 16,      // the container kept its RDEF chunk
};
struct ShaderInfo {
    uint64_t id = 0;
    uint32_t flags = 0;
};

// ---- DXBC containers: chunks and signatures -----------------------------------------------------------------------

uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

uint64_t id_of(const uint8_t* code, size_t size) {
    uint64_t id = 0;
    if (size >= 12)
        std::memcpy(&id, code + 4, 8);
    return id;
}

// A chunk's data and size, or null.
const uint8_t* chunk(const uint8_t* code, size_t size, const char (&fourcc)[5], uint32_t& chunkSize) {
    if (size < 32 || std::memcmp(code, "DXBC", 4) != 0)
        return nullptr;
    const uint32_t count = rd32(code + 28);
    for (uint32_t i = 0; i < count && 32 + 4 * (i + 1) <= size; ++i) {
        const uint32_t at = rd32(code + 32 + 4 * i);
        if (at + 8 > size)
            continue;
        if (std::memcmp(code + at, fourcc, 4) == 0) {
            chunkSize = rd32(code + at + 4);
            if (at + 8 + chunkSize > size)
                return nullptr;
            return code + at + 8;
        }
    }
    return nullptr;
}

struct SigElement {
    std::string name;
    uint32_t systemValue = 0, reg = 0;
    uint8_t mask = 0, rw = 0;  // inputs: rw = components read; outputs: components never written
};

// An ISGN/OSGN (24-byte elements) or ISG1/OSG1 (32-byte elements, with a stream and a min precision) chunk.
std::vector<SigElement> signature(const uint8_t* code, size_t size, bool output) {
    std::vector<SigElement> out;
    uint32_t n = 0;
    const uint8_t* c = chunk(code, size, output ? "OSGN" : "ISGN", n);
    size_t stride = 24, base = 0;
    if (!c) {
        c = chunk(code, size, output ? "OSG1" : "ISG1", n);
        stride = 32;
        base = 4;  // the stream index first
    }
    if (!c || n < 8)
        return out;
    const uint32_t count = rd32(c);
    for (uint32_t i = 0; i < count && 8 + stride * (i + 1) <= n; ++i) {
        const uint8_t* e = c + 8 + stride * i + base;
        SigElement s;
        const uint32_t nameAt = rd32(e);
        if (nameAt < n)
            s.name.assign(reinterpret_cast<const char*>(c + nameAt), strnlen(reinterpret_cast<const char*>(c + nameAt), n - nameAt));
        s.systemValue = rd32(e + 8);
        s.reg = rd32(e + 16);
        s.mask = e[20];
        s.rw = e[21];
        out.push_back(std::move(s));
    }
    return out;
}

bool starts_with_ci(const std::string& s, const char* prefix) {
    return _strnicmp(s.c_str(), prefix, std::strlen(prefix)) == 0;
}

uint32_t shader_flags(const uint8_t* code, size_t size, bool pixel) {
    uint32_t flags = 0, n = 0;
    if (chunk(code, size, "RDEF", n))
        flags |= kReflection;
    if (pixel) {
        for (const SigElement& e : signature(code, size, false)) {
            if (e.systemValue == 1 /* D3D_NAME_POSITION */ && (e.rw & 3))
                flags |= kReadsPosition;
            if (starts_with_ci(e.name, "PACKED_EYE_INDEX"))
                flags |= kEyeIndex;
        }
    } else {
        for (const SigElement& e : signature(code, size, false))
            if (e.systemValue == 8 /* D3D_NAME_INSTANCE_ID */ && e.rw)
                flags |= kReadsInstance;
        for (const SigElement& e : signature(code, size, true)) {
            if (e.systemValue == 2 /* D3D_NAME_CLIP_DISTANCE */)
                flags |= kClipDistance;
            if (starts_with_ci(e.name, "PACKED_EYE_INDEX"))
                flags |= kEyeIndex;
        }
    }
    return flags;
}

double ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

std::string top(const std::map<std::string, uint64_t>& m, size_t n = 4) {
    std::vector<std::pair<uint64_t, std::string>> v;
    for (const auto& [k, c] : m)
        v.push_back({c, k});
    std::sort(v.rbegin(), v.rend());
    std::string s;
    for (size_t i = 0; i < v.size() && i < n; ++i)
        s += (s.empty() ? "" : ", ") + v[i].second + " x" + std::to_string(v[i].first);
    return s;
}

// ---- State -------------------------------------------------------------------------------------------------------

ApiProbeConfig config;
std::mutex mutex;  // everything below: shader creation may run on loading threads, the context on UE's RHI thread
ApiProbeTotals totals;
std::map<std::string, uint64_t> secondRefused, instancedRefused;
std::map<unsigned, uint64_t> cbCreatedBySize;  // ByteWidth -> creations
uint64_t cbCreatedWithData = 0, cbDynamic = 0;
double convertMs = 0;
std::unordered_map<uint64_t, uint32_t> vsSeen, psSeen;  // distinct bytecode -> flags
std::unordered_set<uint64_t> instancedOk;
bool instancedDevice = false;
bool underRenderDoc = false;

// View buffer discovery: sizes of the buffer at vertex slot 0 of even-instanced draws, until one dominates.
std::map<unsigned, uint64_t> pairSlot0Sizes;
std::atomic<unsigned> viewSize{0};

// Per sampled frame (every 8th) and per 900-frame window.
struct Window {
    uint64_t frames = 0, sampled = 0;
    uint64_t draws = 0, byEntry[hooks::kEntries] = {}, pairDraws = 0, viewPairDraws = 0, viewDraws = 0, dispatches = 0,
             viewDispatches = 0, noCount = 0, lists = 0;
    uint64_t viewMaps = 0, viewUpdates = 0, cbMaps = 0, cbUpdates = 0;
    std::map<std::string, uint64_t> viewRects;  // non-instanced draws binding a View buffer, by viewport
    std::map<std::string, uint64_t> viewSlots;  // which slots held a View buffer
} win;

std::atomic<uint64_t> frame{0};
bool sampling = false;  // this frame's draws are classified (the context's thread)
bool censusing = false;

// The context's bound targets and viewports (as last set).
struct Targets {
    UINT count = 0;
    int w = 0, h = 0, samples = 0, format = 0, depthW = 0, depthH = 0;
    bool depth = false;
} targets;
D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
UINT viewportCount = 0;
uint64_t targetsSerial = 0, viewportSerial = 0;

// The census frame's passes.
struct Segment {
    uint64_t targetsSerial = ~0ull, viewportSerial = ~0ull;
    bool compute = false;
    Targets t;
    std::string viewports;
    uint64_t byEntry[hooks::kEntries] = {}, pairDraws = 0, dispatches = 0, viewDraws = 0;
    std::string firstGroups;
    std::string viewSlots;
    uint64_t firstVs = 0, firstPs = 0, firstCs = 0;
    uint32_t psFlags = 0, vsFlags = 0;
};
std::vector<Segment> census;
int censusesWritten = 0;
uint64_t nextCensus = 0;
// The View buffers of the census frame: index by buffer, contents as last written.
std::unordered_map<ID3D11Buffer*, int> censusBuffers;
std::vector<std::vector<uint8_t>> censusContents;
// The census frames' View-sized buffers as each pass sees them (UE rewrites the same buffers between passes): copied on
// the GPU at a pass's first draw or dispatch and read back at once (a stall, in census frames only).
struct Snapshot {
    size_t segment;
    std::string slot;
    std::vector<uint8_t> bytes;
};
std::vector<Snapshot> snapshots;
std::map<unsigned, ComPtr<ID3D11Buffer>> stagings;  // by size
struct Pending {
    ID3D11Resource* resource;
    void* data;
    UINT size;
};
std::vector<Pending> pendingMaps;

// ---- Device: shaders and buffers ---------------------------------------------------------------------------------

using CreateBufferFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*, const D3D11_SUBRESOURCE_DATA*,
                                                   ID3D11Buffer**);
using CreateShaderFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, void**);
// ID3D11Device's vtable: IUnknown (3), CreateBuffer 3, ..., CreateVertexShader 12, CreatePixelShader 15,
// CreateComputeShader 18.
constexpr int kCreateBufferSlot = 3, kCreateVertexShaderSlot = 12, kCreatePixelShaderSlot = 15, kCreateComputeShaderSlot = 18;

CreateBufferFn originalCreateBuffer = nullptr;
CreateShaderFn originalCreateVertexShader = nullptr, originalCreatePixelShader = nullptr, originalCreateComputeShader = nullptr;
// The game's devices (OpenComposite's first session and the real one may bring different ones), each on its own vtable
// copy; never put back (the device may be gone by then: the copy stays allocated, as object_vtable.h says).
std::vector<simqvfr::ObjectVtable*> deviceVtables;
std::vector<ID3D11Device*> hookedDevices;  // compared only
thread_local bool inProbe = false;

void save(const uint8_t* code, size_t size, const char* stage) {
    uint32_t id[2] = {};
    std::memcpy(id, code + 4, 8);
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
    }
}

void mark(void* shader, uint64_t id, uint32_t flags) {
    if (!shader)
        return;
    const ShaderInfo info{id, flags};
    static_cast<ID3D11DeviceChild*>(shader)->SetPrivateData(kShaderInfoGuid, sizeof(info), &info);
}

void examine_vertex(ID3D11Device* device, const uint8_t* code, size_t size, void* shader) {
    const uint64_t id = id_of(code, size);
    uint32_t flags = 0;
    {
        std::lock_guard guard(mutex);
        if (const auto it = vsSeen.find(id); it != vsSeen.end()) {
            mark(shader, id, it->second);
            return;
        }
    }
    flags = shader_flags(code, size, false);
    LARGE_INTEGER start;
    QueryPerformanceCounter(&start);
    const dxbc::SecondView sv = dxbc::add_second_view(code, size);
    const dxbc::InstancedView iv = dxbc::add_instanced_view(code, size);
    bool created = false;
    if (!iv.bytecode.empty() && instancedDevice) {
        ComPtr<ID3D11VertexShader> twin;
        inProbe = true;
        created = SUCCEEDED(originalCreateVertexShader(device, iv.bytecode.data(), iv.bytecode.size(), nullptr,
                                                       reinterpret_cast<void**>(twin.GetAddressOf()))) && twin;
        inProbe = false;
    }
    const double ms = ms_since(start);
    if (config.dump)
        save(code, size, "VS");
    mark(shader, id, flags);
    std::lock_guard guard(mutex);
    vsSeen[id] = flags;
    ++totals.vsDistinct;
    totals.withReflection += (flags & kReflection) ? 1 : 0;
    convertMs += ms;
    if (sv.bytecode.empty())
        ++secondRefused[sv.error];
    else
        ++totals.vsSecondView;
    if (iv.bytecode.empty())
        ++instancedRefused[iv.error];
    else
        ++totals.vsInstanced;
    totals.vsInstancedCreated += created ? 1 : 0;
}

void examine_pixel(const uint8_t* code, size_t size, void* shader, const char* stage) {
    const uint64_t id = id_of(code, size);
    {
        std::lock_guard guard(mutex);
        if (const auto it = psSeen.find(id); it != psSeen.end()) {
            mark(shader, id, it->second);
            return;
        }
    }
    const bool pixel = stage[0] == 'P';
    const uint32_t flags = pixel ? shader_flags(code, size, true) : 0;
    if (config.dump)
        save(code, size, stage);
    mark(shader, id, flags);
    std::lock_guard guard(mutex);
    psSeen[id] = flags;
    if (pixel) {
        ++totals.psDistinct;
        totals.psReadPosition += (flags & kReadsPosition) ? 1 : 0;
        totals.psEyeIndex += (flags & kEyeIndex) ? 1 : 0;
        totals.withReflection += (flags & kReflection) ? 1 : 0;
    }
}

HRESULT STDMETHODCALLTYPE create_vertex_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                               ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreateVertexShader(device, code, size, linkage, shader);
    if (SUCCEEDED(hr) && code && size && !inProbe)
        examine_vertex(device, static_cast<const uint8_t*>(code), size, shader ? *shader : nullptr);
    return hr;
}

HRESULT STDMETHODCALLTYPE create_pixel_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                              ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreatePixelShader(device, code, size, linkage, shader);
    if (SUCCEEDED(hr) && code && size && !inProbe)
        examine_pixel(static_cast<const uint8_t*>(code), size, shader ? *shader : nullptr, "PS");
    return hr;
}

HRESULT STDMETHODCALLTYPE create_compute_shader(ID3D11Device* device, const void* code, SIZE_T size,
                                                ID3D11ClassLinkage* linkage, void** shader) {
    const HRESULT hr = originalCreateComputeShader(device, code, size, linkage, shader);
    if (SUCCEEDED(hr) && code && size && !inProbe)
        examine_pixel(static_cast<const uint8_t*>(code), size, shader ? *shader : nullptr, "CS");
    return hr;
}

HRESULT STDMETHODCALLTYPE create_buffer(ID3D11Device* device, const D3D11_BUFFER_DESC* desc,
                                        const D3D11_SUBRESOURCE_DATA* data, ID3D11Buffer** buffer) {
    const HRESULT hr = originalCreateBuffer(device, desc, data, buffer);
    if (SUCCEEDED(hr) && desc && (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) && !inProbe) {
        std::lock_guard guard(mutex);
        ++totals.cbCreated;
        ++cbCreatedBySize[desc->ByteWidth];
        cbCreatedWithData += data && data->pSysMem ? 1 : 0;
        cbDynamic += desc->Usage == D3D11_USAGE_DYNAMIC ? 1 : 0;
        // A View buffer made with its contents (UE's single-frame uniform buffers without pooling): kept for the census.
        if (censusing && data && data->pSysMem && desc->ByteWidth == viewSize.load() && buffer && *buffer &&
            censusContents.size() < 64) {
            censusBuffers[*buffer] = static_cast<int>(censusContents.size());
            const auto* p = static_cast<const uint8_t*>(data->pSysMem);
            censusContents.emplace_back(p, p + desc->ByteWidth);
        }
    }
    return hr;
}

// Only the device the game hands its OpenXR session: UE makes it before xrCreateInstance, and devices made later in the
// process are the runtime's or OpenComposite's own (a vtable copy on a Pimax runtime's device, 2026-11-15, is not ours
// to make).
void hook_device(ID3D11Device* device, const char* when) {
    if (!device)
        return;
    for (ID3D11Device* d : hookedDevices)
        if (d == device)
            return;
    D3D11_FEATURE_DATA_D3D11_OPTIONS3 o3{};
    instancedDevice = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS3, &o3, sizeof(o3))) &&
                      o3.VPAndRTArrayIndexFromAnyShaderFeedingRasterizer;
    auto* vtable = new simqvfr::ObjectVtable;
    const bool ok = vtable->install(
        device, simqvfr::kD3D11DeviceSlots,
        {{kCreateBufferSlot, reinterpret_cast<void*>(&create_buffer), reinterpret_cast<void**>(&originalCreateBuffer)},
         {kCreateVertexShaderSlot, reinterpret_cast<void*>(&create_vertex_shader),
          reinterpret_cast<void**>(&originalCreateVertexShader)},
         {kCreatePixelShaderSlot, reinterpret_cast<void*>(&create_pixel_shader),
          reinterpret_cast<void**>(&originalCreatePixelShader)},
         {kCreateComputeShaderSlot, reinterpret_cast<void*>(&create_compute_shader),
          reinterpret_cast<void**>(&originalCreateComputeShader)}});
    hookedDevices.push_back(device);
    deviceVtables.push_back(vtable);
    simqvfr::logf("acc api probe: buffer and shader creation %s (%s; the device on a vtable copy); a vertex shader %s pick "
                  "the viewport; shaders and buffers made before it aren't seen (UE's global shaders: bound without "
                  "their signature's flags)",
                  ok ? "hooked" : "NOT hooked", when, instancedDevice ? "may" : "may NOT");
}

// ---- The context ---------------------------------------------------------------------------------------------------

unsigned buffer_size(ID3D11Buffer* b) {
    if (!b)
        return 0;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    return d.ByteWidth;
}

bool is_constant_buffer(ID3D11Resource* r, unsigned& size) {
    if (!r)
        return false;
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return false;
    D3D11_BUFFER_DESC d{};
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    size = d.ByteWidth;
    return (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
}

ShaderInfo info_of(ID3D11DeviceChild* shader) {
    ShaderInfo info;
    UINT size = sizeof(info);
    if (shader && FAILED(shader->GetPrivateData(kShaderInfoGuid, &size, &info)))
        info = {};
    return info;
}

std::string rects_text() {
    std::string s;
    for (UINT i = 0; i < viewportCount && i < 4; ++i) {
        char b[64];
        std::snprintf(b, sizeof(b), "%s%.0f,%.0f %.0fx%.0f", i ? " | " : "", viewports[i].TopLeftX, viewports[i].TopLeftY,
                      viewports[i].Width, viewports[i].Height);
        s += b;
    }
    if (viewportCount > 4)
        s += " +" + std::to_string(viewportCount - 4);
    return s.empty() ? "-" : s;
}

int census_index(ID3D11Buffer* b) {
    const auto it = censusBuffers.find(b);
    if (it != censusBuffers.end())
        return it->second;
    const int n = static_cast<int>(censusContents.size());
    if (n >= 64)
        return -1;
    censusBuffers[b] = n;
    censusContents.emplace_back();  // contents unknown (filled before the census frame, or not yet)
    return n;
}

void snapshot(ID3D11DeviceContext* context, ID3D11Buffer* buffer, size_t segment, const std::string& slot) {
    if (!buffer || snapshots.size() >= 2000)
        return;
    D3D11_BUFFER_DESC d{};
    buffer->GetDesc(&d);
    ComPtr<ID3D11Buffer>& staging = stagings[d.ByteWidth];
    if (!staging) {
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        const D3D11_BUFFER_DESC sd = {d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (!device || FAILED(device->CreateBuffer(&sd, nullptr, &staging)))
            return;
    }
    context->CopyResource(staging.Get(), buffer);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    const auto* p = static_cast<const uint8_t*>(m.pData);
    snapshots.push_back({segment, slot, std::vector<uint8_t>(p, p + d.ByteWidth)});
    context->Unmap(staging.Get(), 0);
}

// Every constant buffer of 2 KB or more: UE's View (its own, larger pool size) and InstancedView (the 4096-byte pool,
// with the unused third view beside it: 07:38 run) aren't the same size, so not only the learned one.
void snapshot_slots(ID3D11DeviceContext* context, const char* stage, ID3D11Buffer* const* cbs, UINT n, unsigned) {
    for (UINT i = 0; i < n; ++i)
        if (cbs[i] && buffer_size(cbs[i]) >= 2048)
            snapshot(context, cbs[i], census.size() - 1, stage + std::to_string(i));
}

// Which slots of a stage hold a View buffer: "VS0 VS2 ..." (and the census's buffer indices).
std::string view_slots(const char* stage, ID3D11Buffer* const* cbs, UINT n, unsigned view, int& hits) {
    std::string s;
    for (UINT i = 0; i < n; ++i)
        if (cbs[i] && buffer_size(cbs[i]) == view) {
            ++hits;
            s += std::string(s.empty() ? "" : " ") + stage + std::to_string(i);
            if (censusing)
                s += "#" + std::to_string(census_index(cbs[i]));
        }
    return s;
}

Segment& segment(bool compute) {
    if (census.empty() || census.back().targetsSerial != targetsSerial || census.back().viewportSerial != viewportSerial ||
        census.back().compute != compute) {
        Segment s;
        s.targetsSerial = targetsSerial;
        s.viewportSerial = viewportSerial;
        s.compute = compute;
        s.t = targets;
        s.viewports = rects_text();
        census.push_back(std::move(s));
    }
    return census.back();
}

void on_targets(ID3D11DeviceContext*, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!sampling && !censusing)
        return;
    Targets t;
    t.count = count;
    ID3D11RenderTargetView* first = nullptr;
    for (UINT i = 0; i < count && rtvs && !first; ++i)
        first = rtvs[i];
    auto describe = [](ID3D11View* view, int& w, int& h, int* samples, int* format) {
        ComPtr<ID3D11Resource> r;
        view->GetResource(&r);
        ComPtr<ID3D11Texture2D> tex;
        if (r && SUCCEEDED(r.As(&tex))) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            w = static_cast<int>(d.Width);
            h = static_cast<int>(d.Height);
            if (samples)
                *samples = static_cast<int>(d.SampleDesc.Count);
            if (format)
                *format = static_cast<int>(d.Format);
        }
    };
    if (first)
        describe(first, t.w, t.h, &t.samples, &t.format);
    if (dsv) {
        t.depth = true;
        describe(dsv, t.depthW, t.depthH, nullptr, nullptr);
    }
    std::lock_guard guard(mutex);
    targets = t;
    ++targetsSerial;
}

bool on_viewports(ID3D11DeviceContext*, UINT count, const D3D11_VIEWPORT* in, D3D11_VIEWPORT*) {
    if (!in)
        return false;
    std::lock_guard guard(mutex);
    viewportCount = (std::min)(count, static_cast<UINT>(D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE));
    std::memcpy(viewports, in, sizeof(D3D11_VIEWPORT) * viewportCount);
    ++viewportSerial;
    return false;  // observed only
}

// UE binds its View and InstancedView uniform buffers wherever each shader's parameters put them (cb0, cb1 or cb2 in
// ACC's shaders, 2026-11-15), but both are the same struct: a two-eye draw binds two different vertex constant
// buffers of the same size, at least 3 KB (the shaders declare up to 196-211 vectors of them). That size, once it is
// most of the candidates seen.
void learn_view_size(ID3D11Buffer* const (&vs)[8]) {
    unsigned size[8] = {};
    for (int i = 0; i < 8; ++i)
        size[i] = buffer_size(vs[i]);
    bool counted = false;
    for (int i = 0; i < 8 && !counted; ++i)
        for (int k = i + 1; k < 8 && !counted; ++k)
            if (vs[i] && vs[k] && vs[i] != vs[k] && size[i] == size[k] && size[i] >= 3072) {
                ++pairSlot0Sizes[size[i]];
                counted = true;
            }
    uint64_t best = 0, all = 0;
    unsigned bestSize = 0;
    for (const auto& [sz, n] : pairSlot0Sizes) {
        all += n;
        if (n > best) {
            best = n;
            bestSize = sz;
        }
    }
    if (all >= 200 && best * 10 >= all * 6 && bestSize) {
        viewSize = bestSize;
        std::string others;
        for (const auto& [sz, n] : pairSlot0Sizes)
            if (sz != bestSize)
                others += (others.empty() ? "" : ", ") + std::to_string(sz) + " B x" + std::to_string(n);
        simqvfr::logf("acc api probe: UE's View uniform buffer is %u bytes (two vertex buffers of that size in %llu of %llu "
                      "two-eye draws with such a pair%s%s)",
                      bestSize, static_cast<unsigned long long>(best), static_cast<unsigned long long>(all),
                      others.empty() ? "" : "; other sizes: ", others.c_str());
    }
}

void on_draw(ID3D11DeviceContext* context, hooks::Entry entry, UINT, UINT instances) {
    const bool noCount = entry == hooks::kDrawIndexedInstancedIndirect || entry == hooks::kDrawInstancedIndirect ||
                         entry == hooks::kDrawAuto;
    if (!sampling && !censusing) {
        return;
    }
    ID3D11Buffer* vs[8] = {};
    ID3D11Buffer* ps[8] = {};
    context->VSGetConstantBuffers(0, 8, vs);
    context->PSGetConstantBuffers(0, 8, ps);
    ComPtr<ID3D11VertexShader> v;
    ComPtr<ID3D11PixelShader> p;
    context->VSGetShader(&v, nullptr, nullptr);
    context->PSGetShader(&p, nullptr, nullptr);
    const ShaderInfo vi = info_of(v.Get()), pi = info_of(p.Get());
    // A shader made before the session has no info: an even instance count alone then (UE's instanced stereo).
    const bool pair = instances >= 2 && instances % 2 == 0 && (!vi.id || (vi.flags & kReadsInstance));
    {
        std::lock_guard guard(mutex);
        const unsigned view = viewSize.load();
        if (pair && !view)
            learn_view_size(vs);
        int hits = 0;
        std::string slots;
        if (view) {
            slots = view_slots("VS", vs, 8, view, hits);
            const std::string psSlots = view_slots("PS", ps, 8, view, hits);
            slots += (slots.empty() || psSlots.empty() ? "" : " ") + psSlots;
        }
        if (sampling) {
            ++win.draws;
            ++win.byEntry[entry];
            win.noCount += noCount ? 1 : 0;
            win.pairDraws += pair ? 1 : 0;
            if (hits) {
                ++(pair ? win.viewPairDraws : win.viewDraws);
                ++win.viewSlots[(pair ? "pair " : "") + slots];
                if (!pair)
                    ++win.viewRects[rects_text()];
            }
            ++totals.draws;
            totals.pairDraws += pair ? 1 : 0;
            totals.viewPairDraws += pair && hits ? 1 : 0;
            totals.viewDraws += !pair && hits ? 1 : 0;
            totals.noCountDraws += noCount ? 1 : 0;
        }
        if (censusing) {
            Segment& s = segment(false);
            const bool first = !s.byEntry[hooks::kDrawIndexed] && !s.byEntry[hooks::kDraw] &&
                               !s.byEntry[hooks::kDrawIndexedInstanced] && !s.byEntry[hooks::kDrawInstanced];
            if (first) {
                snapshot_slots(context, "VS", vs, 8, view);
                snapshot_slots(context, "PS", ps, 8, view);
            }
            ++s.byEntry[entry];
            s.pairDraws += pair ? 1 : 0;
            s.viewDraws += hits ? 1 : 0;
            if (!slots.empty() && s.viewSlots.find(slots) == std::string::npos && s.viewSlots.size() < 120)
                s.viewSlots += (s.viewSlots.empty() ? "" : "; ") + slots;
            if (!s.firstVs) {
                s.firstVs = vi.id;
                s.firstPs = pi.id;
                s.vsFlags = vi.flags;
            }
            s.psFlags |= pi.flags;
        }
    }
    for (ID3D11Buffer* b : vs)
        if (b)
            b->Release();
    for (ID3D11Buffer* b : ps)
        if (b)
            b->Release();
}

void on_dispatch(ID3D11DeviceContext* context, UINT x, UINT y, UINT z) {
    if (!sampling && !censusing)
        return;
    ID3D11Buffer* cs[8] = {};
    context->CSGetConstantBuffers(0, 8, cs);
    ComPtr<ID3D11ComputeShader> c;
    context->CSGetShader(&c, nullptr, nullptr);
    const ShaderInfo ci = info_of(c.Get());
    {
        std::lock_guard guard(mutex);
        int hits = 0;
        const unsigned view = viewSize.load();
        const std::string slots = view ? view_slots("CS", cs, 8, view, hits) : std::string();
        if (sampling) {
            ++win.dispatches;
            win.viewDispatches += hits ? 1 : 0;
            if (hits)
                ++win.viewSlots["dispatch " + slots];
            ++totals.dispatches;
            totals.viewDispatches += hits ? 1 : 0;
        }
        if (censusing) {
            Segment& s = segment(true);
            if (!s.dispatches)
                snapshot_slots(context, "CS", cs, 8, view);
            if (!s.dispatches) {
                char b[48];
                std::snprintf(b, sizeof(b), "%ux%ux%u", x, y, z);
                s.firstGroups = b;
                s.firstCs = ci.id;
            }
            ++s.dispatches;
            s.viewDraws += hits ? 1 : 0;
            if (!slots.empty() && s.viewSlots.find(slots) == std::string::npos && s.viewSlots.size() < 120)
                s.viewSlots += (s.viewSlots.empty() ? "" : "; ") + slots;
        }
    }
    for (ID3D11Buffer* b : cs)
        if (b)
            b->Release();
}

void on_map(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, D3D11_MAP, const D3D11_MAPPED_SUBRESOURCE& mapped) {
    unsigned size = 0;
    if (!is_constant_buffer(resource, size))
        return;
    std::lock_guard guard(mutex);
    ++totals.cbMapped;
    const bool view = size == viewSize.load() && size;
    if (sampling) {
        ++win.cbMaps;
        win.viewMaps += view ? 1 : 0;
    }
    if (censusing && view && pendingMaps.size() < 16)
        pendingMaps.push_back({resource, mapped.pData, size});
}

void on_unmap(ID3D11DeviceContext*, ID3D11Resource* resource, UINT) {
    if (!censusing)
        return;
    std::lock_guard guard(mutex);
    for (size_t i = 0; i < pendingMaps.size(); ++i)
        if (pendingMaps[i].resource == resource) {
            const int n = census_index(static_cast<ID3D11Buffer*>(resource));
            if (n >= 0 && pendingMaps[i].data) {
                const auto* p = static_cast<const uint8_t*>(pendingMaps[i].data);
                censusContents[static_cast<size_t>(n)].assign(p, p + pendingMaps[i].size);
            }
            pendingMaps.erase(pendingMaps.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
}

void on_update(ID3D11DeviceContext*, ID3D11Resource* resource, UINT, const D3D11_BOX* box, const void* data, UINT, UINT) {
    unsigned size = 0;
    if (!is_constant_buffer(resource, size))
        return;
    std::lock_guard guard(mutex);
    ++totals.cbUpdated;
    const bool view = size == viewSize.load() && size;
    if (sampling) {
        ++win.cbUpdates;
        win.viewUpdates += view ? 1 : 0;
    }
    if (censusing && view && data && !box) {
        const int n = census_index(static_cast<ID3D11Buffer*>(resource));
        if (n >= 0) {
            const auto* p = static_cast<const uint8_t*>(data);
            censusContents[static_cast<size_t>(n)].assign(p, p + size);
        }
    }
}

void on_execute(ID3D11DeviceContext*, ID3D11CommandList*) {
    if (!sampling)
        return;
    std::lock_guard guard(mutex);
    ++win.lists;
}

// ---- Reports -------------------------------------------------------------------------------------------------------

std::string hex(uint64_t id) {
    char b[24];
    uint32_t w[2];
    std::memcpy(w, &id, 8);
    std::snprintf(b, sizeof(b), "%08x%08x", w[0], w[1]);
    return b;
}

void write_census(uint64_t at) {
    const std::filesystem::path dir = simqvfr::log_directory();
    const std::filesystem::path path = dir / (L"acc-api-census-" + std::to_wstring(at) + L".txt");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") != 0 || !f) {
        simqvfr::logf("acc api probe: census file not written (%ls)", path.c_str());
        return;
    }
    std::fprintf(f, "# ACC API-level census, frame %llu: one line per pass (targets and viewports unchanged)\n"
                    "# View uniform buffer: %u bytes; #n = the census's View buffer n (acc-view-ub-%llu-<n>.bin)\n"
                    "# columns: n | rt count WxH format xsamples | depth WxH | viewports | DI D DII DI_ indirect auto (pair) "
                    "| dispatches (first groups) | draws binding a View buffer: its slots | first VS / PS / CS | PS reads "
                    "SV_Position / eye index\n",
                    static_cast<unsigned long long>(at), viewSize.load(), static_cast<unsigned long long>(at));
    size_t n = 0;
    for (const Segment& s : census) {
        std::fprintf(f, "%zu | %s %u %dx%d f%d x%d | %s | %s | DI %llu D %llu DII %llu DI_ %llu ind %llu auto %llu (pair %llu) | "
                        "disp %llu %s | view %llu: %s | %s / %s / %s | %s%s\n",
                     n++, s.compute ? "CS" : "rt", s.t.count, s.t.w, s.t.h, s.t.format, s.t.samples,
                     s.t.depth ? (std::to_string(s.t.depthW) + "x" + std::to_string(s.t.depthH)).c_str() : "-",
                     s.viewports.c_str(),
                     static_cast<unsigned long long>(s.byEntry[hooks::kDrawIndexed]),
                     static_cast<unsigned long long>(s.byEntry[hooks::kDraw]),
                     static_cast<unsigned long long>(s.byEntry[hooks::kDrawIndexedInstanced]),
                     static_cast<unsigned long long>(s.byEntry[hooks::kDrawInstanced]),
                     static_cast<unsigned long long>(s.byEntry[hooks::kDrawIndexedInstancedIndirect] +
                                                     s.byEntry[hooks::kDrawInstancedIndirect]),
                     static_cast<unsigned long long>(s.byEntry[hooks::kDrawAuto]),
                     static_cast<unsigned long long>(s.pairDraws), static_cast<unsigned long long>(s.dispatches),
                     s.firstGroups.c_str(), static_cast<unsigned long long>(s.viewDraws), s.viewSlots.c_str(),
                     hex(s.firstVs).c_str(), hex(s.firstPs).c_str(), hex(s.firstCs).c_str(),
                     (s.psFlags & kReadsPosition) ? "pos" : "-", (s.psFlags & kEyeIndex) ? " eye" : "");
    }
    std::fclose(f);
    size_t saved = 0;
    const std::filesystem::path captures = dir / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(captures, ec);
    for (size_t i = 0; i < censusContents.size(); ++i) {
        if (censusContents[i].empty())
            continue;
        const std::filesystem::path ub =
            captures / (L"acc-view-ub-" + std::to_wstring(at) + L"-" + std::to_wstring(i) + L".bin");
        FILE* u = nullptr;
        if (_wfopen_s(&u, ub.c_str(), L"wb") == 0 && u) {
            std::fwrite(censusContents[i].data(), 1, censusContents[i].size(), u);
            std::fclose(u);
            ++saved;
        }
    }
    for (const Snapshot& snap : snapshots) {
        const std::filesystem::path ub = captures / (L"acc-view-ub-" + std::to_wstring(at) + L"-p" +
                                                     std::to_wstring(snap.segment) + L"-" +
                                                     std::wstring(snap.slot.begin(), snap.slot.end()) + L".bin");
        FILE* u = nullptr;
        if (_wfopen_s(&u, ub.c_str(), L"wb") == 0 && u) {
            std::fwrite(snap.bytes.data(), 1, snap.bytes.size(), u);
            std::fclose(u);
            ++saved;
        }
    }
    totals.censusLines = census.size();
    totals.viewBuffersSaved = saved;
    simqvfr::logf("acc api probe: census of frame %llu: %zu passes in %ls; %zu of %zu View buffers' contents saved in "
                  "logs\\captures (%zu of them pass snapshots)",
                  static_cast<unsigned long long>(at), census.size(), path.filename().c_str(), saved,
                  censusContents.size() + snapshots.size(), snapshots.size());
}

void log_window() {
    const double s = win.sampled ? static_cast<double>(win.sampled) : 1.0;
    auto per = [&](uint64_t v) { return static_cast<double>(v) / s; };
    std::string rects;
    {
        std::vector<std::pair<uint64_t, std::string>> v;
        for (const auto& [k, c] : win.viewRects)
            v.push_back({c, k});
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 6; ++i) {
            char b[160];
            std::snprintf(b, sizeof(b), "%s%s x%.1f", i ? "; " : "", v[i].second.c_str(), per(v[i].first));
            rects += b;
        }
    }
    simqvfr::logf("acc api probe: %llu frames (%llu sampled), per sampled frame: draws %.1f (DI %.1f D %.1f DII %.1f DI_ %.1f "
                  "indirect %.1f auto %.1f), instanced-stereo %.1f (with a View buffer %.1f), other draws with a View "
                  "buffer %.1f, dispatches %.1f (with a View buffer %.1f), command lists %.1f; constant buffers mapped "
                  "%.1f (View %.1f), updated %.1f (View %.1f)",
                  static_cast<unsigned long long>(win.frames), static_cast<unsigned long long>(win.sampled), per(win.draws),
                  per(win.byEntry[hooks::kDrawIndexed]), per(win.byEntry[hooks::kDraw]),
                  per(win.byEntry[hooks::kDrawIndexedInstanced]), per(win.byEntry[hooks::kDrawInstanced]),
                  per(win.byEntry[hooks::kDrawIndexedInstancedIndirect] + win.byEntry[hooks::kDrawInstancedIndirect]),
                  per(win.byEntry[hooks::kDrawAuto]), per(win.pairDraws), per(win.viewPairDraws), per(win.viewDraws),
                  per(win.dispatches), per(win.viewDispatches), per(win.lists), per(win.cbMaps), per(win.viewMaps),
                  per(win.cbUpdates), per(win.viewUpdates));
    if (!rects.empty())
        simqvfr::logf("acc api probe: other draws with a View buffer by viewport: %s", rects.c_str());
    if (!viewSize.load()) {
        std::string c;
        for (const auto& [sz, n] : pairSlot0Sizes)
            c += (c.empty() ? "" : ", ") + std::to_string(sz) + " B x" + std::to_string(n);
        simqvfr::logf("acc api probe: View buffer not known yet; two-eye draws' same-size vertex buffer pairs: %s",
                      c.empty() ? "none" : c.c_str());
    }
    if (!win.viewSlots.empty()) {
        std::map<std::string, uint64_t> slots(win.viewSlots.begin(), win.viewSlots.end());
        simqvfr::logf("acc api probe: View buffer slots (draws per window): %s", top(slots, 8).c_str());
    }
    std::string sizes;
    {
        std::vector<std::pair<uint64_t, unsigned>> v;
        for (const auto& [k, c] : cbCreatedBySize)
            v.push_back({c, k});
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 8; ++i)
            sizes += (i ? ", " : "") + std::to_string(v[i].second) + " B x" + std::to_string(v[i].first);
    }
    simqvfr::logf("acc api probe: shaders: %llu vertex (second view %llu%s%s%s; instanced %llu, %llu created by D3D11%s%s%s; "
                  "%.3f ms avg), %llu pixel (%llu read SV_Position, %llu UE's eye index), %llu with reflection data; "
                  "constant buffers created %llu (%llu with data, %llu dynamic; by size: %s)",
                  static_cast<unsigned long long>(totals.vsDistinct), static_cast<unsigned long long>(totals.vsSecondView),
                  secondRefused.empty() ? "" : ", refused: ", top(secondRefused).c_str(), "",
                  static_cast<unsigned long long>(totals.vsInstanced), static_cast<unsigned long long>(totals.vsInstancedCreated),
                  instancedRefused.empty() ? "" : ", refused: ", top(instancedRefused).c_str(), "",
                  totals.vsDistinct ? convertMs / static_cast<double>(totals.vsDistinct) : 0.0,
                  static_cast<unsigned long long>(totals.psDistinct), static_cast<unsigned long long>(totals.psReadPosition),
                  static_cast<unsigned long long>(totals.psEyeIndex), static_cast<unsigned long long>(totals.withReflection),
                  static_cast<unsigned long long>(totals.cbCreated), static_cast<unsigned long long>(cbCreatedWithData),
                  static_cast<unsigned long long>(cbDynamic), sizes.c_str());
    win = Window{};
}

}  // namespace

ApiProbeConfig api_probe_config(const wchar_t* ini) {
    ApiProbeConfig c;
    if (!ini)
        return c;
    c.on = GetPrivateProfileIntW(L"experiment", L"acc_api_probe", 0, ini) != 0;
    c.dump = GetPrivateProfileIntW(L"experiment", L"acc_api_dump", 0, ini) != 0;
    c.censusFrame = GetPrivateProfileIntW(L"experiment", L"acc_api_census_frame", 1800, ini);
    c.censusEvery = GetPrivateProfileIntW(L"experiment", L"acc_api_census_every", 2700, ini);
    c.censuses = GetPrivateProfileIntW(L"experiment", L"acc_api_censuses", 5, ini);
    return c;
}

bool api_probe_install(const ApiProbeConfig& c) {
    config = c;
    underRenderDoc = GetModuleHandleW(L"renderdoc.dll") != nullptr;
    if (const MH_STATUS init = MH_Initialize(); init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        simqvfr::log_line("acc api probe: MH_Initialize failed; probe off");
        return false;
    }
    simqvfr::logf("acc api probe: on (log only)%s; %u censuses from frame %u, every %u frames; the game's device from its "
                  "OpenXR session%s",
                  c.dump ? ", shaders dumped to logs\\shaders" : "", c.censuses, c.censusFrame, c.censusEvery,
                  underRenderDoc ? "; under RenderDoc" : "");
    return true;
}

void api_probe_device(ID3D11Device* device) {
    hook_device(device, "the session's");
    if (!underRenderDoc && device) {
        const simqvfr::nvapi::Support s = simqvfr::nvapi::query(device);
        simqvfr::logf("acc api probe: NVAPI on the game's device: loaded %d, single pass stereo %d, XYZW %d, multi-view %d (%s)",
                      s.loaded, s.singlePassStereo, s.xyzw, s.multiView, simqvfr::nvapi::status_name(s.status));
    }
    ComPtr<ID3D11DeviceContext> context;
    if (device)
        device->GetImmediateContext(&context);
    hooks::Observers o;
    o.targets = &on_targets;
    o.draw = &on_draw;
    o.execute = &on_execute;
    o.viewports = &on_viewports;
    o.unmap = &on_unmap;
    o.map = &on_map;
    o.update = &on_update;
    o.dispatch = &on_dispatch;
    using E = hooks::Entry;
    uint32_t wanted = 0;
    for (const E e : {E::kOMSetRenderTargets, E::kOMSetRenderTargetsAndUavs, E::kDrawIndexed, E::kDraw,
                      E::kDrawIndexedInstanced, E::kDrawInstanced, E::kDrawIndexedInstancedIndirect,
                      E::kDrawInstancedIndirect, E::kExecuteCommandList, E::kRSSetViewports, E::kUnmap, E::kMap,
                      E::kUpdateSubresource, E::kDispatch, E::kDispatchIndirect, E::kDrawAuto})
        wanted |= 1u << e;
    if (!context || !hooks::install(context.Get(), wanted, o))
        simqvfr::log_line("acc api probe: the immediate context's hooks NOT installed: no draw census");
    std::lock_guard guard(mutex);
    sampling = true;  // the first frame is sampled
}

void api_probe_frame_end() {
    if (!hooks::installed())
        return;
    hooks::rescan();
    const uint64_t f = frame.fetch_add(1) + 1;
    std::lock_guard guard(mutex);
    ++win.frames;
    if (sampling) {
        ++win.sampled;
        ++totals.sampledFrames;
    }
    if (censusing) {
        write_census(f - 1);
        censusing = false;
        ++censusesWritten;
        nextCensus = f + (config.censusEvery ? config.censusEvery : ~0ull / 2);
        census.clear();
        censusBuffers.clear();
        censusContents.clear();
        snapshots.clear();
        pendingMaps.clear();
    }
    // The census frame once the View buffer is known (later if it isn't yet at the asked frame).
    if (!nextCensus)
        nextCensus = config.censusFrame;
    if (censusesWritten < static_cast<int>(config.censuses) && f >= nextCensus && viewSize.load()) {
        censusing = true;
        census.clear();
        // Targets and viewports bound before the frame stay as they are: the first pass shows them.
    }
    sampling = (f % 8) == 0;
    if (win.frames >= 900)
        log_window();
}

void api_probe_stop() {
    hooks::uninstall();
    std::lock_guard guard(mutex);
    if (win.frames)
        log_window();
}

ApiProbeTotals api_probe_totals() {
    std::lock_guard guard(mutex);
    ApiProbeTotals t = totals;
    t.viewSize = viewSize.load();
    return t;
}

}  // namespace acc
