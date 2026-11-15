// ACC's API-level QVFR, route R1 (api_focus.h).
#include "api_focus.h"

#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <cstring>
#include <filesystem>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "../../engine/context_hooks.h"
#include "../../log.h"
#include "../../quad/offaxis_focus.h"
#include "../../probe/d3d11_capture.h"
#include "focus_view.h"

namespace acc {
namespace {

namespace hooks = simqvfr::context_hooks;
namespace fv = focus_view;
using Microsoft::WRL::ComPtr;

constexpr int kSlots = 8;            // constant buffer slots looked at per stage
constexpr UINT kViewBytes = 8192;    // UE's View pool size in ACC (2026-11-15 census)
constexpr UINT kInstancedBytes = 4096;  // InstancedView's
constexpr int kGap = 2;              // between the pair's two views, as UE lays out its eyes

ApiFocusConfig config;
ComPtr<ID3D11Device> device;
ComPtr<ID3D11DeviceContext1> context1;
std::mutex mutex;  // the context's observers (UE's render thread) and the frame end
ApiFocusTotals totals;
std::atomic<uint64_t> frame{0};

double qpc_ms() {
    static const double perMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) / perMs;
}

unsigned buffer_bytes(ID3D11Buffer* b) {
    if (!b)
        return 0;
    D3D11_BUFFER_DESC d{};
    b->GetDesc(&d);
    return (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? d.ByteWidth : 0;
}

bool shadowed_size(unsigned bytes) { return bytes == kViewBytes || bytes == kInstancedBytes; }

// ---- The View buffers' CPU copies, as written ------------------------------------------------------------------------

struct Shadow {
    std::vector<float> floats;
    uint64_t generation = 0;
};
std::unordered_map<ID3D11Buffer*, Shadow> shadows;
struct PendingMap {
    ID3D11Resource* resource;
    const void* data;
    unsigned bytes;
};
std::vector<PendingMap> pendingMaps;

void write_shadow(ID3D11Buffer* b, const void* data, unsigned offset, unsigned bytes, unsigned total) {
    Shadow& s = shadows[b];
    if (s.floats.size() != total / 4)
        s.floats.assign(total / 4, 0.0f);
    if (offset + bytes > total)
        return;
    std::memcpy(reinterpret_cast<uint8_t*>(s.floats.data()) + offset, data, bytes);
    ++s.generation;
    ++totals.viewWrites;
}

void on_map(ID3D11DeviceContext*, ID3D11Resource* r, UINT, D3D11_MAP type, const D3D11_MAPPED_SUBRESOURCE& m) {
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || type == D3D11_MAP_READ)
        return;
    const unsigned bytes = buffer_bytes(static_cast<ID3D11Buffer*>(r));
    if (!shadowed_size(bytes))
        return;
    std::lock_guard guard(mutex);
    if (pendingMaps.size() < 64)
        pendingMaps.push_back({r, m.pData, bytes});
}

void on_unmap(ID3D11DeviceContext*, ID3D11Resource* r, UINT) {
    std::lock_guard guard(mutex);
    for (size_t i = 0; i < pendingMaps.size(); ++i)
        if (pendingMaps[i].resource == r) {
            if (pendingMaps[i].data)
                write_shadow(static_cast<ID3D11Buffer*>(r), pendingMaps[i].data, 0, pendingMaps[i].bytes, pendingMaps[i].bytes);
            pendingMaps.erase(pendingMaps.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
}

void on_update(ID3D11DeviceContext*, ID3D11Resource* r, UINT, const D3D11_BOX* box, const void* data, UINT, UINT) {
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER || !data)
        return;
    const unsigned bytes = buffer_bytes(static_cast<ID3D11Buffer*>(r));
    if (!shadowed_size(bytes))
        return;
    std::lock_guard guard(mutex);
    if (box)
        write_shadow(static_cast<ID3D11Buffer*>(r), data, box->left, box->right - box->left, bytes);
    else
        write_shadow(static_cast<ID3D11Buffer*>(r), data, 0, bytes, bytes);
}

// ---- The focus box and layout --------------------------------------------------------------------------------------

struct EyeFocus {
    bool valid = false;
    uint64_t frame = ~0ull;
    simqvfr::ClipRemap now, prev;
    bool hadPrev = false;
    float eyeRectMin[2] = {}, eyeSize[2] = {};
    float proj[16] = {};  // the deciding View's projection
    // Views of this eye taken later in a frame with another projection or rect, since the last gate (they get a
    // twin made with the deciding View's remap): the hand-off's suspect for eye 0's failing gates.
    unsigned others = 0, otherFrames = 0;
    uint64_t lastOtherFrame = ~0ull;
    float otherRect[2] = {}, otherSize[2] = {}, otherBuffer[2] = {}, otherProj[4] = {};
};
EyeFocus eyes[2];
int focusW = 0, focusH = 0;  // each focus view, fixed at the first one

const float* vec(const std::vector<float>& f, int v) { return f.data() + v * 4; }

bool looks_like_view(const std::vector<float>& f) {
    if (f.size() < static_cast<size_t>(fv::kRewrittenBelow) * 4)
        return false;
    float shape[16];
    std::memcpy(shape, vec(f, fv::kViewToClipNoAA), sizeof(shape));
    return simqvfr::projection_shape(shape) && vec(f, fv::kViewSizeAndInvSize)[0] > 16;
}

int eye_of(const std::vector<float>& f) { return vec(f, fv::kViewRectMin)[0] > 0.5f ? 1 : 0; }

// This frame's remap for the eye of View contents `f` (the first View of each eye in a frame decides it).
EyeFocus* focus_for(const std::vector<float>& f) {
    const int e = eye_of(f);
    EyeFocus& ef = eyes[e];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (ef.frame == now) {
        if (ef.valid) {
            const float* p = vec(f, fv::kViewToClipNoAA);
            const float* rect = vec(f, fv::kViewRectMin);
            const float* size = vec(f, fv::kViewSizeAndInvSize);
            bool same = std::fabs(rect[0] - ef.eyeRectMin[0]) < 0.5f && std::fabs(rect[1] - ef.eyeRectMin[1]) < 0.5f &&
                        std::fabs(size[0] - ef.eyeSize[0]) < 0.5f && std::fabs(size[1] - ef.eyeSize[1]) < 0.5f;
            for (int i = 0; same && i < 16; ++i)
                same = std::fabs(p[i] - ef.proj[i]) <= 1e-4f * std::max(1.0f, std::fabs(ef.proj[i]));
            if (!same) {
                ++ef.others;
                if (ef.lastOtherFrame != now) {
                    ef.lastOtherFrame = now;
                    ++ef.otherFrames;
                }
                std::memcpy(ef.otherRect, rect, sizeof(ef.otherRect));
                std::memcpy(ef.otherSize, size, sizeof(ef.otherSize));
                std::memcpy(ef.otherBuffer, vec(f, fv::kBufferSizeAndInvSize), sizeof(ef.otherBuffer));
                ef.otherProj[0] = p[0];
                ef.otherProj[1] = p[5];
                ef.otherProj[2] = p[8];
                ef.otherProj[3] = p[9];
            }
        }
        return ef.valid ? &ef : nullptr;
    }
    float eyeP[16], focusP[16];
    std::memcpy(eyeP, vec(f, fv::kViewToClipNoAA), sizeof(eyeP));
    double cx = 0, cy = 0;  // straight ahead (no gaze yet)
    simqvfr::FocusBox box;
    if (!simqvfr::clamp_focus_centre(eyeP, config.box, config.box, cx, cy) ||
        !simqvfr::focus_projection(eyeP, config.box, config.box, cx, cy, box, focusP)) {
        ef.valid = false;
        ef.frame = now;
        return nullptr;
    }
    std::memcpy(ef.proj, eyeP, sizeof(ef.proj));
    const simqvfr::ClipRemap r = simqvfr::clip_remap(eyeP, focusP);
    ef.prev = ef.valid ? ef.now : r;
    ef.now = r;
    ef.valid = true;
    ef.frame = now;
    std::memcpy(ef.eyeRectMin, vec(f, fv::kViewRectMin), sizeof(ef.eyeRectMin));
    std::memcpy(ef.eyeSize, vec(f, fv::kViewSizeAndInvSize), sizeof(ef.eyeSize));
    if (!focusW) {
        focusW = std::max(16, static_cast<int>(std::lround(ef.eyeSize[0] * config.box * config.density)));
        focusH = std::max(16, static_cast<int>(std::lround(ef.eyeSize[1] * config.box * config.density)));
        totals.focusSize[0] = focusW;
        totals.focusSize[1] = focusH;
        simqvfr::logf("acc api focus: each focus view %dx%d (box %.0f%% of the eye's %gx%g tangent span, density %.0f%%); "
                      "the pair %dx%d",
                      focusW, focusH, config.box * 100, ef.eyeSize[0], ef.eyeSize[1], config.density * 100,
                      2 * focusW + kGap, focusH);
    }
    return &ef;
}

int pair_width() { return 2 * focusW + kGap; }
int pair_buffer_width() { return pair_width() + kGap; }  // UE's eye targets are 2 px wider than their viewport

// ---- Focus twins of the View buffers -------------------------------------------------------------------------------

struct TwinView {
    ComPtr<ID3D11Buffer> buffer;
    uint64_t generation = ~0ull, frame = ~0ull;
};
std::unordered_map<ID3D11Buffer*, TwinView> twinViews;
std::vector<float> scratch;

// The focus twin of game View buffer `b`, current; null: not a View (or not seen written).
ID3D11Buffer* twin_view(ID3D11Buffer* b) {
    const auto s = shadows.find(b);
    if (s == shadows.end() || !looks_like_view(s->second.floats))
        return nullptr;
    EyeFocus* ef = focus_for(s->second.floats);
    if (!ef)
        return nullptr;
    TwinView& t = twinViews[b];
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (t.buffer && t.generation == s->second.generation && t.frame == now)
        return t.buffer.Get();
    const unsigned bytes = static_cast<unsigned>(s->second.floats.size() * 4);
    if (!t.buffer) {
        const D3D11_BUFFER_DESC d = {bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&d, nullptr, &t.buffer)))
            return nullptr;
        ++totals.twinsMade;
    }
    const int e = eye_of(s->second.floats);
    fv::Params p;
    p.now = ef->now;
    p.prev = ef->prev;
    p.rectMin[0] = static_cast<float>(e == 0 ? 0 : focusW + kGap);
    p.rectMin[1] = 0;
    p.size[0] = static_cast<float>(focusW);
    p.size[1] = static_cast<float>(focusH);
    p.buffer[0] = static_cast<float>(pair_buffer_width());
    p.buffer[1] = static_cast<float>(focusH);
    scratch.resize(s->second.floats.size());
    if (!fv::synthesize(s->second.floats.data(), scratch.size(), p, scratch.data()))
        return nullptr;
    // ACC's instanced stereo: each eye's share of the pair's viewport (UE's 2 x 3462 / 6926), the vertex shaders'
    // squeeze into their half.
    constexpr int kWidthShare = 195;
    scratch[kWidthShare * 4 + 1] = static_cast<float>(2.0 * focusW / pair_width());
    context1->UpdateSubresource(t.buffer.Get(), 0, nullptr, scratch.data(), 0, 0);
    t.generation = s->second.generation;
    t.frame = now;
    ++totals.syntheses;
    return t.buffer.Get();
}

// ---- Twins of UE's eye-size textures, and views made like the game's ----------------------------------------------

// The eye pair's target size (the Views' BufferSize): the largest side-by-side pair seen. ACC also draws two-eye at
// half size (3464x1392 targets, 1731x1391 per eye), and a half-size View taken for the left eye made its focus box
// half size in some frames (2026-11-15 08:56).
float eyeBuffer[2] = {0, 0};

struct TwinTexture {
    ComPtr<ID3D11Texture2D> texture;
    D3D11_TEXTURE2D_DESC game{};  // the game texture's description when the twin was made
};
std::unordered_map<ID3D11Resource*, TwinTexture> twinTextures;

// The twin of game texture `r`, made at the pair's size if `r` is a texture of the eye pair's size. Null: not one.
ID3D11Texture2D* twin_texture(ID3D11Resource* r) {
    if (!r || !focusW || !(eyeBuffer[0] > 0))
        return nullptr;
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return nullptr;
    D3D11_TEXTURE2D_DESC d{};
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    if (std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) > 0.5f ||
        std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) > 0.5f || d.SampleDesc.Count != 1)
        return nullptr;
    TwinTexture& t = twinTextures[r];
    if (t.texture && std::memcmp(&t.game, &d, sizeof(d)) == 0)
        return t.texture.Get();
    t = TwinTexture{};
    t.game = d;
    D3D11_TEXTURE2D_DESC td = d;
    td.Width = static_cast<UINT>(pair_buffer_width());
    td.Height = static_cast<UINT>(focusH);
    td.MipLevels = 1;
    td.MiscFlags &= ~static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GENERATE_MIPS);
    if (FAILED(device->CreateTexture2D(&td, nullptr, &t.texture))) {
        twinTextures.erase(r);
        return nullptr;
    }
    ++totals.twinTextures;
    simqvfr::logf("acc api focus: a twin %ux%u (format %d, bind 0x%x) of UE's %ux%u", td.Width, td.Height,
                  static_cast<int>(td.Format), td.BindFlags, d.Width, d.Height);
    return t.texture.Get();
}

bool has_twin(ID3D11Resource* r) {
    const auto it = twinTextures.find(r);
    return it != twinTextures.end() && it->second.texture;
}

template <typename V>
struct ViewTwin {
    ID3D11Resource* game = nullptr;  // compared only
    ID3D11Texture2D* twinOf = nullptr;
    ComPtr<V> twin;                  // null: the game view isn't one to swap
};
std::unordered_map<ID3D11RenderTargetView*, ViewTwin<ID3D11RenderTargetView>> rtvTwins;
std::unordered_map<ID3D11DepthStencilView*, ViewTwin<ID3D11DepthStencilView>> dsvTwins;
std::unordered_map<ID3D11ShaderResourceView*, ViewTwin<ID3D11ShaderResourceView>> srvTwins;

// The twin view of `view` (a view of an eye-size texture), made like it; null: not one, or not makeable.
template <typename V, typename Map, typename Make>
V* twin_view_of(V* view, Map& map, Make make) {
    if (!view)
        return nullptr;
    ComPtr<ID3D11Resource> r;
    view->GetResource(&r);
    // Known: the twin as made (or none: material textures, shadow maps), without describing the texture again.
    if (const auto it = map.find(view); it != map.end() && it->second.game == r.Get() &&
                                        (!it->second.twinOf || has_twin(r.Get())))
        return it->second.twin.Get();
    ID3D11Texture2D* twinTex = twin_texture(r.Get());
    auto& t = map[view];
    if (t.game == r.Get() && t.twinOf == twinTex && (t.twin || !twinTex))
        return t.twin.Get();
    t.game = r.Get();
    t.twinOf = twinTex;
    t.twin.Reset();
    if (twinTex)
        make(view, twinTex, t.twin);
    return t.twin.Get();
}

ID3D11RenderTargetView* twin_rtv(ID3D11RenderTargetView* v) {
    return twin_view_of(v, rtvTwins, [](ID3D11RenderTargetView* g, ID3D11Texture2D* tex, ComPtr<ID3D11RenderTargetView>& out) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D)
            return;
        d.Texture2D.MipSlice = 0;
        device->CreateRenderTargetView(tex, &d, &out);
    });
}

ID3D11DepthStencilView* twin_dsv(ID3D11DepthStencilView* v) {
    return twin_view_of(v, dsvTwins, [](ID3D11DepthStencilView* g, ID3D11Texture2D* tex, ComPtr<ID3D11DepthStencilView>& out) {
        D3D11_DEPTH_STENCIL_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D)
            return;
        d.Texture2D.MipSlice = 0;
        if (SUCCEEDED(device->CreateDepthStencilView(tex, &d, &out)) && !(d.Flags & D3D11_DSV_READ_ONLY_DEPTH))
            context1->ClearDepthStencilView(out.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);  // reversed Z
    });
}

ID3D11ShaderResourceView* twin_srv(ID3D11ShaderResourceView* v) {
    return twin_view_of(v, srvTwins, [](ID3D11ShaderResourceView* g, ID3D11Texture2D* tex, ComPtr<ID3D11ShaderResourceView>& out) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
            return;
        d.Texture2D.MostDetailedMip = 0;
        d.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(tex, &d, &out);
    });
}

void on_clear_depth(ID3D11DeviceContext*, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil) {
    std::lock_guard guard(mutex);
    ComPtr<ID3D11Resource> r;
    dsv->GetResource(&r);
    if (!has_twin(r.Get()))
        return;
    if (ID3D11DepthStencilView* t = twin_dsv(dsv))
        context1->ClearDepthStencilView(t, flags, depth, stencil);
}

void on_clear_target(ID3D11DeviceContext*, ID3D11RenderTargetView* rtv, const FLOAT* color) {
    std::lock_guard guard(mutex);
    ComPtr<ID3D11Resource> r;
    rtv->GetResource(&r);
    if (!has_twin(r.Get()))
        return;
    if (ID3D11RenderTargetView* t = twin_rtv(rtv))
        context1->ClearRenderTargetView(t, color);
}

// ---- Read-backs and texel decoding ---------------------------------------------------------------------------------

struct Readback {
    std::vector<uint8_t> bytes;
    UINT rowPitch = 0, width = 0, height = 0;
    int left = 0, top = 0;  // where in the texture it starts
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// `box` of `tex` (all of it: null) through a staging texture of the box's size.
bool read_back(ID3D11Texture2D* tex, const D3D11_BOX* box, Readback& out) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count != 1)
        return false;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Width = box ? box->right - box->left : d.Width;
    sd.Height = box ? box->bottom - box->top : d.Height;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging)))
        return false;
    context1->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, 0, box);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    out.rowPitch = m.RowPitch;
    out.width = sd.Width;
    out.height = sd.Height;
    out.left = box ? static_cast<int>(box->left) : 0;
    out.top = box ? static_cast<int>(box->top) : 0;
    out.format = d.Format;
    const auto* p = static_cast<const uint8_t*>(m.pData);
    out.bytes.assign(p, p + static_cast<size_t>(m.RowPitch) * sd.Height);
    context1->Unmap(staging.Get(), 0);
    return true;
}

// A depth texture can't be copied by box (Direct3D copies depth-stencil resources whole: 154 MB for UE's eye target),
// so its box goes through a compute shader that reads the depth through a shader resource view into an R32 texture of
// the box's size. The game's compute state is put back.
ComPtr<ID3D11ComputeShader> depthCopy;
ComPtr<ID3D11Buffer> depthCopyOrigin;

DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool read_depth_box(ID3D11Texture2D* tex, const D3D11_BOX& box, Readback& out) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const DXGI_FORMAT srvFormat = depth_srv_format(d.Format);
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE) || srvFormat == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1)
        return false;
    if (!depthCopy) {
        static const char kCs[] = R"(
Texture2D<float> Source : register(t0);
RWTexture2D<float> Target : register(u0);
cbuffer Origin : register(b0) { uint4 OriginAndSize; };
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x < OriginAndSize.z && id.y < OriginAndSize.w)
        Target[id.xy] = Source[id.xy + OriginAndSize.xy];
}
)";
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_depth_box", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &depthCopy)))
            return false;
        const D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(device->CreateBuffer(&bd, nullptr, &depthCopyOrigin)))
            return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = srvFormat;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> srv;
    const UINT w = box.right - box.left, h = box.bottom - box.top;
    const D3D11_TEXTURE2D_DESC td = {w, h, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                     D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ComPtr<ID3D11Texture2D> target;
    ComPtr<ID3D11UnorderedAccessView> uav;
    if (FAILED(device->CreateShaderResourceView(tex, &sd, &srv)) || FAILED(device->CreateTexture2D(&td, nullptr, &target)) ||
        FAILED(device->CreateUnorderedAccessView(target.Get(), nullptr, &uav)))
        return false;
    const UINT origin[4] = {box.left, box.top, w, h};
    context1->UpdateSubresource(depthCopyOrigin.Get(), 0, nullptr, origin, 0, 0);
    // The depth is the game's bound depth target here (the base pass's start): Direct3D won't read a texture bound for
    // writing, so the output targets come off around the copy and go back as they were.
    ID3D11RenderTargetView* omRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* omDsv = nullptr;
    context1->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, omRtvs, &omDsv);
    UINT omTop = 0;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (omRtvs[i])
            omTop = i + 1;
    context1->OMSetRenderTargets(0, nullptr, nullptr);
    // The game's compute state, put back after.
    ComPtr<ID3D11ComputeShader> oldCs;
    ID3D11ClassInstance* oldInstances[256] = {};
    UINT oldInstanceCount = 256;
    context1->CSGetShader(&oldCs, oldInstances, &oldInstanceCount);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUav = nullptr;
    ID3D11Buffer* oldCb = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    context1->CSGetUnorderedAccessViews(0, 1, &oldUav);
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    ID3D11ShaderResourceView* s0 = srv.Get();
    ID3D11UnorderedAccessView* u0 = uav.Get();
    ID3D11Buffer* b0 = depthCopyOrigin.Get();
    context1->CSSetShader(depthCopy.Get(), nullptr, 0);
    context1->CSSetShaderResources(0, 1, &s0);
    context1->CSSetUnorderedAccessViews(0, 1, &u0, nullptr);
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context1->CSSetShaderResources(0, 1, &nullSrv);
    context1->CSSetShader(oldCs.Get(), oldInstances, oldInstanceCount);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    const UINT keep = static_cast<UINT>(-1);
    context1->CSSetUnorderedAccessViews(0, 1, &oldUav, &keep);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    context1->OMSetRenderTargets(omTop, omRtvs, omDsv);
    for (ID3D11RenderTargetView* v : omRtvs)
        if (v)
            v->Release();
    if (omDsv)
        omDsv->Release();
    for (UINT i = 0; i < oldInstanceCount; ++i)
        if (oldInstances[i])
            oldInstances[i]->Release();
    if (oldSrv)
        oldSrv->Release();
    if (oldUav)
        oldUav->Release();
    if (oldCb)
        oldCb->Release();
    if (!read_back(target.Get(), nullptr, out))
        return false;
    out.left = static_cast<int>(box.left);
    out.top = static_cast<int>(box.top);
    return true;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? (m ? NAN : INFINITY)
                                                                        : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

float small_float(uint32_t bits, int mantissa) {  // R11G11B10's: 5 exponent bits, no sign
    const uint32_t e = bits >> mantissa, m = bits & ((1u << mantissa) - 1);
    if (e == 0)
        return std::ldexp(static_cast<float>(m), -14 - mantissa);
    if (e == 31)
        return INFINITY;
    return std::ldexp(static_cast<float>(m | (1u << mantissa)), static_cast<int>(e) - 15 - mantissa);
}

// Texture coordinates (x, y) of the texture the read-back came from.
const uint8_t* texel_at(const Readback& r, int x, int y, int bytes) {
    x -= r.left;
    y -= r.top;
    if (x < 0 || y < 0 || x >= static_cast<int>(r.width) || y >= static_cast<int>(r.height))
        return nullptr;
    return r.bytes.data() + static_cast<size_t>(y) * r.rowPitch + static_cast<size_t>(x) * bytes;
}

bool depth_at(const Readback& r, int x, int y, float& out) {
    switch (r.format) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                std::memcpy(&out, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                std::memcpy(&out, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                out = static_cast<float>(v & 0xFFFFFF) / 16777215.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 2)) {
                uint16_t v;
                std::memcpy(&v, p, 2);
                out = v / 65535.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool colour_supported(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return true;
        default:
            return false;
    }
}

bool colour_at(const Readback& r, int x, int y, float (&c)[4]) {
    c[0] = c[1] = c[2] = 0;
    c[3] = 1;
    const auto u16 = [](const uint8_t* p, int i) {
        uint16_t v;
        std::memcpy(&v, p + 2 * i, 2);
        return v;
    };
    switch (r.format) {
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = half_to_float(u16(p, i));
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16B16A16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 8)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = u16(p, i) / 65535.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            if (const uint8_t* p = texel_at(r, x, y, 16)) {
                std::memcpy(c, p, 16);
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                c[0] = half_to_float(u16(p, 0));
                c[1] = half_to_float(u16(p, 1));
                return true;
            }
            return false;
        case DXGI_FORMAT_R16G16_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                c[0] = u16(p, 0) / 65535.0f;
                c[1] = u16(p, 1) / 65535.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R32_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                std::memcpy(c, p, 4);
                return true;
            }
            return false;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                c[0] = (v & 1023) / 1023.0f;
                c[1] = ((v >> 10) & 1023) / 1023.0f;
                c[2] = ((v >> 20) & 1023) / 1023.0f;
                c[3] = (v >> 30) / 3.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                uint32_t v;
                std::memcpy(&v, p, 4);
                c[0] = small_float(v & 2047, 6);
                c[1] = small_float((v >> 11) & 2047, 6);
                c[2] = small_float(v >> 22, 5);
                return true;
            }
            return false;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 4)) {
                for (int i = 0; i < 4; ++i)
                    c[i] = p[i] / 255.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R8G8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 2)) {
                c[0] = p[0] / 255.0f;
                c[1] = p[1] / 255.0f;
                return true;
            }
            return false;
        case DXGI_FORMAT_R8_UNORM:
            if (const uint8_t* p = texel_at(r, x, y, 1)) {
                c[0] = p[0] / 255.0f;
                return true;
            }
            return false;
        default:
            return false;
    }
}

// ---- Gates ---------------------------------------------------------------------------------------------------------

// The eye texel seen at focus pixel (x, y) of eye `e` (the NoAA clip remap backwards).
void eye_texel(int e, double x, double y, int& ex, int& ey) {
    const EyeFocus& ef = eyes[e];
    const double nfx = (x + 0.5) / focusW * 2 - 1, nfy = 1 - (y + 0.5) / focusH * 2;
    const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
    ex = static_cast<int>(std::floor(ef.eyeRectMin[0] + (nex + 1) / 2 * ef.eyeSize[0]));
    ey = static_cast<int>(std::floor(ef.eyeRectMin[1] + (1 - ney) / 2 * ef.eyeSize[1]));
}

// The box of an eye texture covering eye `e`'s focus box, with a margin for the alignment search.
D3D11_BOX eye_box(int e, ID3D11Texture2D* tex) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    int x0, y0, x1, y1;
    eye_texel(e, -0.5, -0.5, x0, y0);
    eye_texel(e, focusW - 0.5, focusH - 0.5, x1, y1);
    const int m = 4;
    D3D11_BOX b{};
    b.left = static_cast<UINT>(std::clamp(std::min(x0, x1) - m, 0, static_cast<int>(d.Width) - 1));
    b.right = static_cast<UINT>(std::clamp(std::max(x0, x1) + m, static_cast<int>(b.left) + 1, static_cast<int>(d.Width)));
    b.top = static_cast<UINT>(std::clamp(std::min(y0, y1) - m, 0, static_cast<int>(d.Height) - 1));
    b.bottom = static_cast<UINT>(std::clamp(std::max(y0, y1) + m, static_cast<int>(b.top) + 1, static_cast<int>(d.Height)));
    b.back = 1;
    return b;
}

int focus_x0(int e) { return e == 0 ? 0 : focusW + kGap; }

uint8_t grey(float d) {  // depth (reversed Z) as grey, log scale from 1e-4 (far) to 1 (near); sky black
    if (!(d > 0))
        return 0;
    const double g = (std::log10(d) + 4.0) / 4.0;
    return static_cast<uint8_t>(std::clamp(g, 0.02, 1.0) * 255);
}

uint8_t tone(float v) {  // a colour channel for an image: floats tone-mapped
    if (!(v > 0))
        return 0;
    return static_cast<uint8_t>(std::clamp(v / (1 + v) * 2, 0.0f, 1.0f) * 255);
}

std::wstring captures_path(const std::wstring& name) {
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return (dir / name).wstring();
}

// Three panels: the focus view | the eye at the same points | where they disagree.
template <typename Pixel>
void save_panels(const std::wstring& name, const char* what, double agree, Pixel pixel) {
    const int w = focusW, h = focusH;
    std::vector<uint8_t> img(static_cast<size_t>(3 * w) * h * 4, 255);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t px[3][3];
            pixel(x, y, px);
            for (int p = 0; p < 3; ++p) {
                uint8_t* o = &img[(static_cast<size_t>(y) * 3 * w + static_cast<size_t>(p) * w + x) * 4];
                o[0] = px[p][2];
                o[1] = px[p][1];
                o[2] = px[p][0];
                o[3] = 255;
            }
        }
    const std::wstring path = captures_path(name);
    if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(3 * w), static_cast<unsigned>(h)))
        simqvfr::logf("acc api focus: %s (%.2f%%): images in %ls (focus | the eye at the same points | red only in the "
                      "focus, blue only in the eye, yellow apart)",
                      what, agree * 100, path.c_str());
}

struct FrameState {
    uint64_t frame = ~0ull;
    uint64_t prepass = 0, base = 0, velocity = 0, translucent = 0;
    double ms = 0;
    bool gateDue = false, depthDone = false, depthCounted = false, gbufferDone = false, velocityDone = false;
} fs;
uint64_t previousPrepass = 0, previousBase = 0, previousVelocity = 0;
uint64_t windowFrames = 0, windowPrepass = 0, windowBase = 0, windowNoView = 0, windowNoTwin = 0, windowOtherDepth = 0,
         windowSrvs = 0, windowVelocity = 0, windowTranslucent = 0;
double windowMs = 0;
unsigned gatesTaken = 0, skyGates = 0;
int depthImages[2] = {0, 0}, targetImages[8] = {}, wholeEyeImages[2] = {0, 0};
ComPtr<ID3D11Texture2D> eyeDepth, twinDepth;  // this gate frame's
ComPtr<ID3D11Texture2D> eyeTargets[8], twinTargets[8];
ComPtr<ID3D11Texture2D> eyeVelocity, twinVelocity;  // this gate frame's
int velocityImages[2] = {0, 0};

bool is_gate_frame(uint64_t f) {
    return gatesTaken < config.gateSamples && f >= config.gateFirst && (f - config.gateFirst) % config.gateEvery == 0;
}

// At the base pass's start: the twin's depth against the eye's. False: skipped (menus, loading) or failed.
bool depth_gate() {
    Readback focusR;
    if (!eyeDepth || !twinDepth || !read_back(twinDepth.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: depth gate: read-back failed (multisampled depth?)");
        return false;
    }
    {
        uint64_t n = 0, sky = 0;
        for (int e = 0; e < 2; ++e)
            for (int y = 2; y < focusH - 2; y += 16)
                for (int x = 2; x < focusW - 2; x += 16) {
                    float df = 0;
                    if (!depth_at(focusR, focus_x0(e) + x, y, df))
                        continue;
                    ++n;
                    sky += df > 0 ? 0 : 1;
                }
        if (!n || sky * 10 >= n * 9) {
            if (skyGates++ % 20 == 0)
                simqvfr::logf("acc api focus: depth gate skipped at frame %llu: the focus boxes are %.0f%% empty (menus or "
                              "loading); %u skipped so far",
                              static_cast<unsigned long long>(fs.frame), n ? 100.0 * sky / n : 100.0, skyGates);
            return false;
        }
    }
    ++gatesTaken;
    ++totals.gates;
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const D3D11_BOX box = eye_box(e, eyeDepth.Get());
        Readback eyeR;
        if (!read_depth_box(eyeDepth.Get(), box, eyeR)) {
            simqvfr::logf("acc api focus: depth gate eye %d: the eye depth's box couldn't be read", e);
            continue;
        }
        int best = -1, bestDx = 0, bestDy = 0;
        double agree0 = 0;
        uint64_t skyBoth = 0, focusOnly = 0, eyeOnly = 0, apart = 0, n0 = 0;
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                uint64_t n = 0, agree = 0;
                for (int y = 2; y < focusH - 2; y += 4)
                    for (int x = 2; x < focusW - 2; x += 4) {
                        int ex, ey;
                        eye_texel(e, x, y, ex, ey);
                        float df = 0, de = 0;
                        if (!depth_at(focusR, focus_x0(e) + x, y, df) || !depth_at(eyeR, ex + dx, ey + dy, de))
                            continue;
                        ++n;
                        const bool fs0 = !(df > 0), es0 = !(de > 0);
                        if (fs0 && es0) {
                            ++agree;
                            if (dx == 0 && dy == 0)
                                ++skyBoth;
                        } else if (!fs0 && !es0 && std::fabs(df - de) <= 0.02 * std::max(df, de)) {
                            ++agree;
                        } else if (dx == 0 && dy == 0) {
                            ++(fs0 ? eyeOnly : es0 ? focusOnly : apart);
                        }
                    }
                const int pct = n ? static_cast<int>(agree * 10000 / n) : 0;
                if (dx == 0 && dy == 0) {
                    agree0 = n ? static_cast<double>(agree) / n : 0;
                    n0 = n;
                }
                if (pct > best || (pct == best && dx == 0 && dy == 0)) {  // ties: no offset
                    best = pct;
                    bestDx = dx;
                    bestDy = dy;
                }
            }
        totals.lastAgree[e] = agree0;
        {
            const EyeFocus& ef = eyes[e];
            simqvfr::logf("acc api focus: depth gate %u eye %d used: remap a %.5f b %.5f c %.5f d %.5f, the eye at %g,%g "
                          "%gx%g, its box %u,%u-%u,%u of the eye depth",
                          gatesTaken, e, ef.now.a, ef.now.b, ef.now.c, ef.now.d, ef.eyeRectMin[0], ef.eyeRectMin[1],
                          ef.eyeSize[0], ef.eyeSize[1], box.left, box.top, box.right, box.bottom);
            simqvfr::logf("acc api focus: depth gate %u eye %d: its projection %.4f %.4f %.4f %.4f (xx yy zx zy); since "
                          "the last gate %u later Views of this eye with another projection or rect, in %u frames%s",
                          gatesTaken, e, ef.proj[0], ef.proj[5], ef.proj[8], ef.proj[9], ef.others, ef.otherFrames,
                          ef.others ? "" : " (none)");
            if (ef.others)
                simqvfr::logf("acc api focus: depth gate %u eye %d: the last other View at %g,%g %gx%g, buffer %gx%g, "
                              "projection %.4f %.4f %.4f %.4f",
                              gatesTaken, e, ef.otherRect[0], ef.otherRect[1], ef.otherSize[0], ef.otherSize[1],
                              ef.otherBuffer[0], ef.otherBuffer[1], ef.otherProj[0], ef.otherProj[1], ef.otherProj[2],
                              ef.otherProj[3]);
            eyes[e].others = eyes[e].otherFrames = 0;
        }
        // A failing eye: its whole depth as the eye depth holds it, quarter size, the box outlined in red: where the
        // gate looked (2026-11-15 09:05: eye 0 failing in gates 3-6, the box's eye panel a near surface).
        if (agree0 < 0.5 && wholeEyeImages[e] < 1) {
            ++wholeEyeImages[e];
            const EyeFocus& ef = eyes[e];
            D3D11_TEXTURE2D_DESC dd{};
            eyeDepth->GetDesc(&dd);
            D3D11_BOX whole{};
            whole.left = static_cast<UINT>(ef.eyeRectMin[0]);
            whole.top = static_cast<UINT>(ef.eyeRectMin[1]);
            whole.right = std::min(dd.Width, static_cast<UINT>(ef.eyeRectMin[0] + ef.eyeSize[0]));
            whole.bottom = std::min(dd.Height, static_cast<UINT>(ef.eyeRectMin[1] + ef.eyeSize[1]));
            whole.back = 1;
            Readback all;
            if (read_depth_box(eyeDepth.Get(), whole, all)) {
                const int w = static_cast<int>(all.width) / 4, h = static_cast<int>(all.height) / 4;
                std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4, 255);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        float d = 0;
                        depth_at(all, all.left + x * 4, all.top + y * 4, d);
                        const int tx = all.left + x * 4, ty = all.top + y * 4;
                        const bool edge = (std::abs(tx - static_cast<int>(box.left)) < 4 || std::abs(tx - static_cast<int>(box.right)) < 4) &&
                                              ty >= static_cast<int>(box.top) && ty <= static_cast<int>(box.bottom) ||
                                          (std::abs(ty - static_cast<int>(box.top)) < 4 || std::abs(ty - static_cast<int>(box.bottom)) < 4) &&
                                              tx >= static_cast<int>(box.left) && tx <= static_cast<int>(box.right);
                        uint8_t* o = &img[(static_cast<size_t>(y) * w + x) * 4];
                        o[0] = edge ? 0 : grey(d);
                        o[1] = edge ? 0 : grey(d);
                        o[2] = edge ? 255 : grey(d);
                        o[3] = 255;
                    }
                const std::wstring path = captures_path(L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-eye" +
                                                        std::to_wstring(e) + L"-whole.png");
                if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(w), static_cast<unsigned>(h)))
                    simqvfr::logf("acc api focus: depth gate %u eye %d: the eye's whole depth (quarter size, the box in red) "
                                  "in %ls",
                                  gatesTaken, e, path.c_str());
            }
        }
        totals.lastBest[e][0] = bestDx;
        totals.lastBest[e][1] = bestDy;
        simqvfr::logf("acc api focus: depth gate %u frame %llu eye %d: %.2f%% of %llu points agree at 0,0 (best %.2f%% at "
                      "%d,%d eye px); sky in both %.1f%%, depth only in the focus %.2f%%, only in the eye %.2f%%, in both "
                      "but more than 2%% apart %.2f%%",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree0 * 100,
                      static_cast<unsigned long long>(n0), best / 100.0, bestDx, bestDy, n0 ? 100.0 * skyBoth / n0 : 0.0,
                      n0 ? 100.0 * focusOnly / n0 : 0.0, n0 ? 100.0 * eyeOnly / n0 : 0.0, n0 ? 100.0 * apart / n0 : 0.0);
        if (agree0 < 0.99 && depthImages[e] < 3) {
            ++depthImages[e];
            char what[64];
            std::snprintf(what, sizeof(what), "depth gate %u eye %d", gatesTaken, e);
            save_panels(L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png", what,
                        agree0, [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            float df = 0, de = 0;
                            depth_at(focusR, focus_x0(e) + x, y, df);
                            depth_at(eyeR, ex, ey, de);
                            for (int c = 0; c < 3; ++c) {
                                px[0][c] = grey(df);
                                px[1][c] = grey(de);
                            }
                            const bool fs0 = !(df > 0), es0 = !(de > 0);
                            const uint8_t base = static_cast<uint8_t>(grey(de) / 3);
                            const bool same = fs0 == es0 && (fs0 || std::fabs(df - de) <= 0.02 * std::max(df, de));
                            if (same) {
                                px[2][0] = px[2][1] = px[2][2] = base;
                            } else if (es0) {
                                px[2][0] = 255, px[2][1] = 0, px[2][2] = 0;  // only in the focus: red
                            } else if (fs0) {
                                px[2][0] = 0, px[2][1] = 0, px[2][2] = 255;  // only in the eye: blue
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;  // apart: yellow
                            }
                        });
        }
    }
    return true;
}

// At the base pass's end: each GBuffer target's twin against the eye's at the same points.
void gbuffer_gate() {
    ++totals.gbufferGates;
    int compared = 0;
    for (int t = 0; t < 8; ++t) {
        if (!eyeTargets[t] || !twinTargets[t])
            continue;
        D3D11_TEXTURE2D_DESC d{};
        eyeTargets[t]->GetDesc(&d);
        if (!colour_supported(d.Format)) {
            simqvfr::logf("acc api focus: gbuffer gate %u target %d: format %d not compared", gatesTaken, t,
                          static_cast<int>(d.Format));
            continue;
        }
        Readback focusR;
        if (!read_back(twinTargets[t].Get(), nullptr, focusR))
            continue;
        ++compared;
        double agreeEye[2] = {0, 0};
        for (int e = 0; e < 2; ++e) {
            if (!eyes[e].valid)
                continue;
            const D3D11_BOX box = eye_box(e, eyeTargets[t].Get());
            Readback eyeR;
            if (!read_back(eyeTargets[t].Get(), &box, eyeR))
                continue;
            uint64_t n = 0, agree = 0;
            const auto close = [](const float (&a)[4], const float (&b)[4]) {
                for (int c = 0; c < 4; ++c) {
                    const float x = a[c], y = b[c];
                    if (!(std::fabs(x - y) <= 0.03f + 0.03f * std::max(std::fabs(x), std::fabs(y))))
                        return false;
                }
                return true;
            };
            for (int y = 2; y < focusH - 2; y += 4)
                for (int x = 2; x < focusW - 2; x += 4) {
                    int ex, ey;
                    eye_texel(e, x, y, ex, ey);
                    float cf[4], ce[4];
                    if (!colour_at(focusR, focus_x0(e) + x, y, cf) || !colour_at(eyeR, ex, ey, ce))
                        continue;
                    ++n;
                    agree += close(cf, ce) ? 1 : 0;
                }
            agreeEye[e] = n ? static_cast<double>(agree) / n : 0;
            totals.lastTargetAgree[t][e] = agreeEye[e];
            if (agreeEye[e] < 0.95 && targetImages[t] < 2) {
                ++targetImages[t];
                char what[80];
                std::snprintf(what, sizeof(what), "gbuffer gate %u target %d eye %d", gatesTaken, t, e);
                save_panels(L"acc-focus-gbuffer-gate" + std::to_wstring(gatesTaken) + L"-rt" + std::to_wstring(t) + L"-eye" +
                                std::to_wstring(e) + L".png",
                            what, agreeEye[e], [&](int x, int y, uint8_t (&px)[3][3]) {
                                int ex, ey;
                                eye_texel(e, x, y, ex, ey);
                                float cf[4] = {}, ce[4] = {};
                                colour_at(focusR, focus_x0(e) + x, y, cf);
                                colour_at(eyeR, ex, ey, ce);
                                for (int c = 0; c < 3; ++c) {
                                    px[0][c] = tone(cf[c]);
                                    px[1][c] = tone(ce[c]);
                                }
                                if (close(cf, ce)) {
                                    const uint8_t g = static_cast<uint8_t>((px[1][0] + px[1][1] + px[1][2]) / 9);
                                    px[2][0] = px[2][1] = px[2][2] = g;
                                } else {
                                    px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                                }
                            });
            }
        }
        simqvfr::logf("acc api focus: gbuffer gate %u frame %llu target %d (format %d): %.2f%% / %.2f%% of points agree "
                      "(eye 0 / eye 1, within 3%%)",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), t, static_cast<int>(d.Format),
                      agreeEye[0] * 100, agreeEye[1] * 100);
    }
    totals.gbufferTargets = compared;
}

// UE's velocity target: 0 where nothing moving was drawn (the clear), else the clip-space motion (current - previous,
// NDC) encoded as v * 0.2495 + 32767 / 65535 (4.26's EncodeVelocityToTexture). ACC's is RGBA16 UNORM (format 11):
// 4.26's VELOCITY_ENCODE_DEPTH, the pixel's device depth as a float's high and low 16 bits in .zw (2026-11-15 09:59:
// an R16G16-only rule matched none of ACC's 38 velocity draws). R16G16 (no depth) is UE's other layout.
bool is_velocity_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16_UNORM || f == DXGI_FORMAT_R16G16_TYPELESS || f == DXGI_FORMAT_R16G16B16A16_UNORM ||
           f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}

// depth: the .zw depth (NaN where the layout has none).
bool velocity_at(const Readback& r, int x, int y, bool& written, double (&v)[2], float& depth) {
    const bool four = r.format == DXGI_FORMAT_R16G16B16A16_UNORM || r.format == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    const uint8_t* p = texel_at(r, x, y, four ? 8 : 4);
    if (!p)
        return false;
    uint16_t u[4] = {};
    std::memcpy(u, p, four ? 8 : 4);
    written = u[0] || u[1] || u[2] || u[3];
    for (int i = 0; i < 2; ++i)
        v[i] = (u[i] / 65535.0 - 32767.0 / 65535.0) / (0.499 * 0.5);
    depth = std::numeric_limits<float>::quiet_NaN();
    if (four) {
        const uint32_t bits = (static_cast<uint32_t>(u[2]) << 16) | u[3];  // saturate(k / 65535 + 0.1 / 65535): k back
        std::memcpy(&depth, &bits, 4);
    }
    return true;
}

// After the velocity pass: the twin's motion against the eye's at the same points. The focus view's clip is the eye's
// through the remap (x a, y c), so its motion is the eye's times a and c; the medians of the measured ratios check that
// (and the encoding: a square-root encoding would show sqrt(a)).
void velocity_gate() {
    if (!eyeVelocity || !twinVelocity)
        return;
    ++totals.velocityGates;
    Readback focusR;
    if (!read_back(twinVelocity.Get(), nullptr, focusR)) {
        simqvfr::log_line("acc api focus: velocity gate: read-back failed");
        return;
    }
    for (int e = 0; e < 2; ++e) {
        if (!eyes[e].valid)
            continue;
        const EyeFocus& ef = eyes[e];
        const D3D11_BOX box = eye_box(e, eyeVelocity.Get());
        Readback eyeR;
        if (!read_back(eyeVelocity.Get(), &box, eyeR))
            continue;
        const double tol = 2 * 2.0 / focusW;  // two focus pixels of motion, in NDC
        const auto close = [&](const double (&f)[2], const double (&g)[2]) {
            const double ex = ef.now.a * g[0], ey = ef.now.c * g[1];
            return std::fabs(f[0] - ex) <= tol + 0.05 * std::fabs(ex) && std::fabs(f[1] - ey) <= tol + 0.05 * std::fabs(ey);
        };
        uint64_t n = 0, neither = 0, both = 0, bothClose = 0, onlyFocus = 0, onlyEye = 0, depthN = 0, depthClose = 0;
        std::vector<double> rx, ry;
        for (int y = 2; y < focusH - 2; y += 4)
            for (int x = 2; x < focusW - 2; x += 4) {
                int ex, ey;
                eye_texel(e, x, y, ex, ey);
                bool wf = false, we = false;
                double vf[2], ve[2];
                float zf, ze;
                if (!velocity_at(focusR, focus_x0(e) + x, y, wf, vf, zf) || !velocity_at(eyeR, ex, ey, we, ve, ze))
                    continue;
                ++n;
                if (!wf && !we) {
                    ++neither;
                } else if (wf && we) {
                    ++both;
                    bothClose += close(vf, ve) ? 1 : 0;
                    if (zf == zf && ze == ze) {
                        ++depthN;
                        depthClose += std::fabs(zf - ze) <= 0.02f * std::max(std::fabs(zf), std::fabs(ze)) ? 1 : 0;
                    }
                    const double minMotion = 8.0 / ef.eyeSize[0];  // 4 eye pixels
                    if (std::fabs(ve[0]) > minMotion)
                        rx.push_back(vf[0] / ve[0]);
                    if (std::fabs(ve[1]) > minMotion)
                        ry.push_back(vf[1] / ve[1]);
                } else {
                    ++(wf ? onlyFocus : onlyEye);
                }
            }
        const auto median = [](std::vector<double>& v) {
            if (v.empty())
                return 0.0;
            std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
            return v[v.size() / 2];
        };
        const double agree = n ? static_cast<double>(neither + bothClose) / n : 0;
        const double mx = median(rx), my = median(ry);
        totals.lastVelocityAgree[e] = agree;
        totals.lastVelocityWritten[e] = n ? static_cast<double>(both + onlyEye) / n : 0;
        totals.lastVelocityRatio[e][0] = mx;
        totals.lastVelocityRatio[e][1] = my;
        totals.lastVelocityDepthAgree[e] = depthN ? static_cast<double>(depthClose) / depthN : 0;
        const auto pct = [&](uint64_t k) { return n ? 100.0 * static_cast<double>(k) / n : 0.0; };
        simqvfr::logf("acc api focus: velocity gate %u frame %llu eye %d: %.2f%% of %llu points agree (nothing moving in "
                      "both %.1f%%, moving in both %.1f%% of which %.1f%% within 2 focus px + 5%%, only in the focus %.2f%%, "
                      "only in the eye %.2f%%); median focus/eye motion x %.3f (%zu points, expected %.3f) y %.3f (%zu, "
                      "expected %.3f); format %d, its depth (.zw) within 2%% at %.1f%% of %llu points moving in both",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree * 100,
                      static_cast<unsigned long long>(n), pct(neither), pct(both),
                      both ? 100.0 * static_cast<double>(bothClose) / both : 0.0, pct(onlyFocus), pct(onlyEye), mx,
                      rx.size(), ef.now.a, my, ry.size(), ef.now.c, static_cast<int>(eyeR.format),
                      depthN ? 100.0 * static_cast<double>(depthClose) / depthN : 0.0,
                      static_cast<unsigned long long>(depthN));
        if (agree < 0.95 && velocityImages[e] < 2) {
            ++velocityImages[e];
            char what[80];
            std::snprintf(what, sizeof(what), "velocity gate %u eye %d", gatesTaken, e);
            const auto shade = [](bool w, const double (&v)[2], double scale, uint8_t (&px)[3]) {
                if (!w) {
                    px[0] = px[1] = px[2] = 0;
                    return;
                }
                px[0] = static_cast<uint8_t>(std::clamp(128 + v[0] * scale * 2000, 0.0, 255.0));
                px[1] = static_cast<uint8_t>(std::clamp(128 + v[1] * scale * 2000, 0.0, 255.0));
                px[2] = 128;
            };
            save_panels(L"acc-focus-velocity-gate" + std::to_wstring(gatesTaken) + L"-eye" + std::to_wstring(e) + L".png",
                        what, agree, [&](int x, int y, uint8_t (&px)[3][3]) {
                            int ex, ey;
                            eye_texel(e, x, y, ex, ey);
                            bool wf = false, we = false;
                            double vf[2] = {}, ve[2] = {};
                            float zf, ze;
                            velocity_at(focusR, focus_x0(e) + x, y, wf, vf, zf);
                            velocity_at(eyeR, ex, ey, we, ve, ze);
                            shade(wf, vf, 1.0 / ef.now.a, px[0]);
                            shade(we, ve, 1.0, px[1]);
                            if (!wf && !we) {
                                px[2][0] = px[2][1] = px[2][2] = 40;
                            } else if (wf && we && close(vf, ve)) {
                                px[2][0] = px[2][1] = px[2][2] = 110;
                            } else if (wf && !we) {
                                px[2][0] = 255, px[2][1] = 0, px[2][2] = 0;
                            } else if (we && !wf) {
                                px[2][0] = 0, px[2][1] = 0, px[2][2] = 255;
                            } else {
                                px[2][0] = 255, px[2][1] = 220, px[2][2] = 0;
                            }
                        });
        }
    }
}

// ---- The re-issue --------------------------------------------------------------------------------------------------

constexpr int kSrvSlots = 24;  // pixel shader resources looked at per base pass draw

void new_frame_if_needed() {
    const uint64_t f = frame.load(std::memory_order_relaxed);
    if (fs.frame == f)
        return;
    previousPrepass = fs.prepass;
    previousBase = fs.base;
    previousVelocity = fs.velocity;
    fs = FrameState{};
    fs.frame = f;
    fs.gateDue = is_gate_frame(f);
}

ID3D11Texture2D* texture_of(ID3D11View* v, ComPtr<ID3D11Resource>& hold) {
    hold.Reset();
    if (!v)
        return nullptr;
    v->GetResource(&hold);
    ComPtr<ID3D11Texture2D> t;
    return hold && SUCCEEDED(hold.As(&t)) ? t.Get() : nullptr;
}

void release_all(ID3D11View* const* v, int n) {
    for (int i = 0; i < n; ++i)
        if (v[i])
            v[i]->Release();
}

void on_draw_call(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    std::lock_guard guard(mutex);
    new_frame_if_needed();
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    int rtCount = 0, rtTop = 0;
    for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (rtvs[i]) {
            ++rtCount;
            rtTop = i + 1;
        }
    const auto done = [&] {
        release_all(reinterpret_cast<ID3D11View* const*>(rtvs), D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
        if (dsv)
            dsv->Release();
    };
    const bool pair = call.instances >= 2 && call.instances % 2 == 0 &&
                      (call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced);
    ComPtr<ID3D11Resource> dsvRes;
    ID3D11Texture2D* depthTex = texture_of(dsv, dsvRes);
    const bool onEyeDepth = depthTex && eyeDepth && depthTex == eyeDepth.Get();
    // Gates. The depth gate at the base pass's first draw (3+ targets on the eye depth) once a real share of the frame's
    // prepass was drawn again (a stray two-eye depth draw before UE's clear made the first build gate too early,
    // 2026-11-15 08:30); the GBuffer gate at the first other draw once the base pass was.
    if (fs.gateDue && !fs.depthDone && rtCount >= 3 && onEyeDepth &&
        fs.prepass >= std::max<uint64_t>(10, previousPrepass / 2)) {
        fs.depthDone = true;
        fs.depthCounted = depth_gate();
    }
    if (fs.gateDue && fs.depthCounted && !fs.gbufferDone && config.base &&
        fs.base >= std::max<uint64_t>(10, previousBase / 2) && !(pair && rtCount >= 3 && onEyeDepth)) {
        fs.gbufferDone = true;
        gbuffer_gate();
    }
    // After the base pass (acc_api_focus_after): the velocity pass (one R16G16 target) and translucency (one or two
    // targets: scene colour, ACC's separate translucency). Translucency blends over lit scene colour, which the focus
    // twins hold only once the per-eye lighting passes are drawn again: drawn now, not gated yet.
    DXGI_FORMAT rt0Format = DXGI_FORMAT_UNKNOWN;
    if (rtvs[0]) {
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rtvs[0]->GetDesc(&rd);
        rt0Format = rd.Format;
    }
    const bool velocityDraw = config.after && pair && dsv && rtCount == 1 && rtvs[0] && is_velocity_format(rt0Format);
    const bool translucentDraw = config.after && pair && dsv && rtCount >= 1 && rtCount <= 2 && !velocityDraw;
    if (fs.gateDue && fs.depthCounted && !fs.velocityDone && !velocityDraw &&
        fs.velocity >= std::max<uint64_t>(4, previousVelocity / 2)) {
        fs.velocityDone = true;
        velocity_gate();
    }
    const bool prepassDraw = pair && rtCount == 0 && dsv;
    const bool baseDraw = config.base && pair && rtCount >= 3 && dsv;
    if (!prepassDraw && !baseDraw && !velocityDraw && !translucentDraw) {
        done();
        return;
    }
    const double t0 = qpc_ms();
    // The View buffers bound: their twins (any slot: UE's slots move per shader).
    ID3D11Buffer* vs[kSlots] = {};
    ID3D11Buffer* ps[kSlots] = {};
    UINT vsFirst[kSlots] = {}, vsNum[kSlots] = {}, psFirst[kSlots] = {}, psNum[kSlots] = {};
    context1->VSGetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSGetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    ID3D11Buffer* vsTwin[kSlots], * psTwin[kSlots];
    int views = 0, otherViews = 0;
    // An eye View is a View whose BufferSize is the depth target this draw draws into: UE's other perspective Views
    // (ACC's planar reflection at 0,0, 2048x512; the shadow passes binding the main View over a shadow map) aren't, and
    // one taken for the left eye made its focus box and the gate's mapping wrong in most frames (2026-11-15 08:49).
    D3D11_TEXTURE2D_DESC depthDesc{};
    if (depthTex)
        depthTex->GetDesc(&depthDesc);
    const auto swap = [&](ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots]) {
        for (int i = 0; i < kSlots; ++i) {
            out[i] = in[i];
            if (!shadowed_size(buffer_bytes(in[i])))
                continue;
            const auto s = shadows.find(in[i]);
            if (s == shadows.end() || !looks_like_view(s->second.floats))
                continue;
            const float* bufferSize = vec(s->second.floats, fv::kBufferSizeAndInvSize);
            const float viewWidth = vec(s->second.floats, fv::kViewSizeAndInvSize)[0];
            const float viewHeight = vec(s->second.floats, fv::kViewSizeAndInvSize)[1];
            // And one of a side-by-side pair filling the target: two views and UE's gap across it (3462 + 2 + 3462 of
            // 6928), its height (2781 of 2784). ACC's planar reflection draws into the eye targets' corner with
            // BufferSize the eye pair's (rect 0,0, 2048x512, its own projection): taken as the left eye's when it came
            // first in a frame, it made eye 0's focus box and gate wrong in most gates (2026-11-15 09:32).
            if (std::fabs(bufferSize[0] - static_cast<float>(depthDesc.Width)) > 0.5f ||
                std::fabs(bufferSize[1] - static_cast<float>(depthDesc.Height)) > 0.5f ||
                std::fabs(2 * viewWidth + kGap - bufferSize[0]) > 4.5f || bufferSize[1] - viewHeight > 8.5f ||
                viewHeight > bufferSize[1] + 0.5f) {
                ++otherViews;
                continue;
            }
            if (bufferSize[0] * bufferSize[1] > eyeBuffer[0] * eyeBuffer[1] + 0.5f) {
                std::memcpy(eyeBuffer, bufferSize, sizeof(eyeBuffer));
                for (EyeFocus& ef : eyes)
                    ef = EyeFocus{};  // this frame's boxes again, from the eye pair's own Views
                focusW = focusH = 0;  // and the focus size from them; twins made for a smaller pair go
                twinViews.clear();
                rtvTwins.clear();
                dsvTwins.clear();
                srvTwins.clear();
                twinTextures.clear();
                eyeDepth.Reset();
                twinDepth.Reset();
                simqvfr::logf("acc api focus: the eye pair's targets are %gx%g (each eye %gx%g)", eyeBuffer[0], eyeBuffer[1],
                              viewWidth, vec(s->second.floats, fv::kViewSizeAndInvSize)[1]);
            } else if (std::fabs(bufferSize[0] - eyeBuffer[0]) > 0.5f || std::fabs(bufferSize[1] - eyeBuffer[1]) > 0.5f) {
                ++otherViews;  // a pair of another size (the half-size targets)
                continue;
            }
            if (ID3D11Buffer* t = twin_view(in[i])) {
                out[i] = t;
                ++views;
            }
        }
    };
    swap(vs, vsTwin);
    swap(ps, psTwin);
    const auto finish = [&] {
        for (ID3D11Buffer* b : vs)
            if (b)
                b->Release();
        for (ID3D11Buffer* b : ps)
            if (b)
                b->Release();
        done();
        fs.ms += qpc_ms() - t0;
    };
    if (!views) {
        if (otherViews) {
            ++windowOtherDepth;  // the shadow passes: Views of the eyes over another depth target
        } else {
            ++windowNoView;
            ++totals.skippedNoView;
        }
        finish();
        return;
    }
    // Only into the eye pair's depth target (the Views' BufferSize): UE's shadow depth passes draw two-eye too.
    ID3D11DepthStencilView* dsvTwin = twin_dsv(dsv);
    if (!dsvTwin) {
        D3D11_TEXTURE2D_DESC d{};
        if (depthTex)
            depthTex->GetDesc(&d);
        const bool eyeSize = std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) < 0.5f &&
                             std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) < 0.5f;
        ++(eyeSize ? windowNoTwin : windowOtherDepth);
        totals.skippedNoTwin += eyeSize ? 1 : 0;
        finish();
        return;
    }
    ID3D11RenderTargetView* rtvTwin[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    for (int i = 0; i < rtTop; ++i)
        if (rtvs[i] && !(rtvTwin[i] = twin_rtv(rtvs[i]))) {
            ++windowNoTwin;
            ++totals.skippedNoTwin;
            finish();
            return;
        }
    // Screen-space inputs of the eye pair's size read from their twins.
    ID3D11ShaderResourceView* srvs[kSrvSlots] = {};
    ID3D11ShaderResourceView* srvTwin[kSrvSlots] = {};
    int srvSwapped = 0;
    if (!prepassDraw) {
        context->PSGetShaderResources(0, kSrvSlots, srvs);
        for (int i = 0; i < kSrvSlots; ++i) {
            srvTwin[i] = srvs[i];
            if (srvs[i])
                if (ID3D11ShaderResourceView* t = twin_srv(srvs[i])) {
                    srvTwin[i] = t;
                    ++srvSwapped;
                }
        }
    }
    D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetViewports(&nVp, oldVp);
    D3D11_RECT oldSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    UINT nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    context->RSGetScissorRects(&nSc, oldSc);
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pair_width()), static_cast<float>(focusH),
                               nVp ? oldVp[0].MinDepth : 0.0f, nVp ? oldVp[0].MaxDepth : 1.0f};
    const D3D11_RECT sc = {0, 0, pair_width(), focusH};
    context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvTwin, dsvTwin);
    context->RSSetViewports(1, &vp);
    context->RSSetScissorRects(1, &sc);
    context1->VSSetConstantBuffers1(0, kSlots, vsTwin, vsFirst, vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, psTwin, psFirst, psNum);
    if (srvSwapped)
        context->PSSetShaderResources(0, kSrvSlots, srvTwin);
    if (call.entry == hooks::kDrawIndexedInstanced)
        context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
    else
        context->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
    if (srvSwapped)
        context->PSSetShaderResources(0, kSrvSlots, srvs);
    context1->VSSetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
    context1->PSSetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
    context->RSSetViewports(nVp, oldVp);
    context->RSSetScissorRects(nSc, oldSc);
    context->OMSetRenderTargets(static_cast<UINT>(rtTop), rtvs, dsv);
    release_all(reinterpret_cast<ID3D11View* const*>(srvs), kSrvSlots);
    windowSrvs += static_cast<uint64_t>(srvSwapped);
    totals.srvsSwapped += static_cast<uint64_t>(srvSwapped);
    ++totals.reissued;
    if (baseDraw) {
        ++fs.base;
        ++totals.baseReissued;
    } else if (velocityDraw) {
        ++fs.velocity;
        ++totals.velocityReissued;
        if (fs.gateDue) {
            ComPtr<ID3D11Resource> hold;
            eyeVelocity = texture_of(rtvs[0], hold);
            twinVelocity = eyeVelocity ? twinTextures[eyeVelocity.Get()].texture : nullptr;
        }
    } else if (translucentDraw) {
        ++fs.translucent;
        ++totals.translucentReissued;
    } else {
        ++fs.prepass;
    }
    // What the gates compare: this frame's eye depth and GBuffer and their twins.
    if (prepassDraw || !eyeDepth) {
        eyeDepth = depthTex;
        twinDepth = twinTextures[depthTex].texture;
    }
    if (fs.gateDue && baseDraw)
        for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
            ComPtr<ID3D11Resource> hold;
            eyeTargets[i] = i < rtTop ? texture_of(rtvs[i], hold) : nullptr;
            twinTargets[i] = eyeTargets[i] ? twinTextures[eyeTargets[i].Get()].texture : nullptr;
        }
    finish();
}

}  // namespace

ApiFocusConfig api_focus_config(const wchar_t* ini) {
    ApiFocusConfig c;
    if (!ini)
        return c;
    c.on = GetPrivateProfileIntW(L"experiment", L"acc_api_focus", 0, ini) != 0;
    c.base = GetPrivateProfileIntW(L"experiment", L"acc_api_focus_base", 1, ini) != 0;
    c.after = c.base && GetPrivateProfileIntW(L"experiment", L"acc_api_focus_after", 1, ini) != 0;
    c.box = std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_api_focus_box", 30, ini)), 5, 100) / 100.0;
    c.density =
        std::clamp(static_cast<int>(GetPrivateProfileIntW(L"experiment", L"acc_api_focus_density", 150, ini)), 25, 400) / 100.0;
    c.gateFirst = GetPrivateProfileIntW(L"experiment", L"acc_api_gate_first", 300, ini);
    c.gateEvery = std::max(1u, static_cast<unsigned>(GetPrivateProfileIntW(L"experiment", L"acc_api_gate_every", 90, ini)));
    c.gateSamples = GetPrivateProfileIntW(L"experiment", L"acc_api_gate_samples", 8, ini);
    return c;
}

bool api_focus_start(ID3D11Device* d, const ApiFocusConfig& c) {
    if (!d)
        return false;
    ComPtr<ID3D11DeviceContext> ctx;
    d->GetImmediateContext(&ctx);
    ComPtr<ID3D11DeviceContext1> ctx1;
    if (!ctx || FAILED(ctx.As(&ctx1))) {
        simqvfr::log_line("acc api focus: no ID3D11DeviceContext1: off");
        return false;
    }
    {
        std::lock_guard guard(mutex);
        config = c;
        device = d;
        context1 = ctx1;
    }
    hooks::Observers o;
    o.map = &on_map;
    o.unmap = &on_unmap;
    o.update = &on_update;
    o.draw_call_after = &on_draw_call;
    o.clear_depth = &on_clear_depth;
    o.clear_target = &on_clear_target;
    using E = hooks::Entry;
    uint32_t wanted = 0;
    for (const E e : {E::kDrawIndexed, E::kDraw, E::kDrawIndexedInstanced, E::kDrawInstanced, E::kMap, E::kUnmap,
                      E::kUpdateSubresource, E::kClearDepthStencilView, E::kClearRenderTargetView})
        wanted |= 1u << e;
    if (!hooks::install(ctx.Get(), wanted, o)) {
        simqvfr::log_line("acc api focus: the immediate context's hooks NOT installed: off");
        return false;
    }
    simqvfr::logf("acc api focus: on (R1, log only: the two-eye depth prepass%s drawn again for the focus views); box "
                  "%.0f%%, density %.0f%%; gates from frame %u every %u, %u samples",
                  c.after ? ", base pass, velocity and translucency" : c.base ? " and base pass" : "", c.box * 100, c.density * 100, c.gateFirst, c.gateEvery, c.gateSamples);
    return true;
}

void api_focus_frame_end() {
    if (!hooks::installed())
        return;
    hooks::rescan();
    std::lock_guard guard(mutex);
    ++totals.frames;
    ++windowFrames;
    if (fs.frame == frame.load()) {
        windowPrepass += fs.prepass;
        windowBase += fs.base;
        windowVelocity += fs.velocity;
        windowTranslucent += fs.translucent;
        windowMs += fs.ms;
    }
    frame.fetch_add(1);
    if (windowFrames >= 900) {
        const double n = static_cast<double>(windowFrames);
        simqvfr::logf("acc api focus: %llu frames: per frame %.1f prepass, %.1f base pass, %.1f velocity and %.1f "
                      "translucency draws drawn again (%.3f ms CPU), %.1f screen inputs read from twins; not drawn: %llu without a View twin, %llu without a target "
                      "twin, %.1f per frame into other depth targets (shadow maps); %llu View twins, %llu syntheses, %llu "
                      "texture twins",
                      static_cast<unsigned long long>(windowFrames), windowPrepass / n, windowBase / n,
                      windowVelocity / n, windowTranslucent / n, windowMs / n,
                      windowSrvs / n, static_cast<unsigned long long>(windowNoView),
                      static_cast<unsigned long long>(windowNoTwin), windowOtherDepth / n,
                      static_cast<unsigned long long>(totals.twinsMade), static_cast<unsigned long long>(totals.syntheses),
                      static_cast<unsigned long long>(totals.twinTextures));
        windowFrames = windowPrepass = windowBase = windowNoView = windowNoTwin = windowOtherDepth = windowSrvs = 0;
        windowVelocity = windowTranslucent = 0;
        windowMs = 0;
    }
}

void api_focus_stop() {
    hooks::uninstall();
    std::lock_guard guard(mutex);
    twinViews.clear();
    rtvTwins.clear();
    dsvTwins.clear();
    srvTwins.clear();
    twinTextures.clear();
    shadows.clear();
    eyeBuffer[0] = eyeBuffer[1] = 0;
    for (EyeFocus& ef : eyes)
        ef = EyeFocus{};
    eyeDepth.Reset();
    twinDepth.Reset();
    depthCopy.Reset();
    depthCopyOrigin.Reset();
    for (auto& t : eyeTargets)
        t.Reset();
    for (auto& t : twinTargets)
        t.Reset();
    eyeVelocity.Reset();
    twinVelocity.Reset();
    context1.Reset();
    device.Reset();
}

ApiFocusTotals api_focus_totals() {
    std::lock_guard guard(mutex);
    return totals;
}

}  // namespace acc
