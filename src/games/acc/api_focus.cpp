// ACC's API-level QVFR, R1 step 1 (api_focus.h).
#include "api_focus.h"

#include <windows.h>
#include <d3d11_1.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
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
    if (ef.frame == now)
        return ef.valid ? &ef : nullptr;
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

// ---- Depth twins ---------------------------------------------------------------------------------------------------

struct TwinDepth {
    ID3D11Resource* game = nullptr;  // compared only
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11DepthStencilView> dsv;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
std::unordered_map<ID3D11DepthStencilView*, TwinDepth> twinDepths;
ComPtr<ID3D11Texture2D> eyeDepthTexture;  // the game's, for the gate (this frame's prepass target)
ID3D11DepthStencilView* lastTwinDsv = nullptr;

TwinDepth* twin_depth(ID3D11DepthStencilView* dsv) {
    ComPtr<ID3D11Resource> r;
    dsv->GetResource(&r);
    ComPtr<ID3D11Texture2D> tex;
    if (!r || FAILED(r.As(&tex)))
        return nullptr;
    TwinDepth& t = twinDepths[dsv];
    if (t.dsv && t.game == r.Get())
        return &t;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
    dsv->GetDesc(&vd);
    d.Width = static_cast<UINT>(pair_buffer_width());
    d.Height = static_cast<UINT>(focusH);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.MiscFlags &= ~static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                      D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
    t = TwinDepth{};
    if (FAILED(device->CreateTexture2D(&d, nullptr, &t.texture)) ||
        FAILED(device->CreateDepthStencilView(t.texture.Get(), &vd, &t.dsv))) {
        twinDepths.erase(dsv);
        return nullptr;
    }
    t.game = r.Get();
    t.format = d.Format;
    context1->ClearDepthStencilView(t.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);  // UE's reversed Z
    simqvfr::logf("acc api focus: a depth twin %ux%u (format %d) of UE's %ux%u", d.Width, d.Height, static_cast<int>(d.Format),
                  [&] {
                      D3D11_TEXTURE2D_DESC g{};
                      tex->GetDesc(&g);
                      return g.Width;
                  }(),
                  [&] {
                      D3D11_TEXTURE2D_DESC g{};
                      tex->GetDesc(&g);
                      return g.Height;
                  }());
    return &t;
}

void on_clear_depth(ID3D11DeviceContext*, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil) {
    std::lock_guard guard(mutex);
    const auto it = twinDepths.find(dsv);
    if (it != twinDepths.end() && it->second.dsv)
        context1->ClearDepthStencilView(it->second.dsv.Get(), flags, depth, stencil);
}

// ---- The re-issue --------------------------------------------------------------------------------------------------

struct FrameState {
    uint64_t frame = ~0ull;
    uint64_t reissued = 0;
    double ms = 0;
    bool gateDue = false, gateDone = false;
} fs;
uint64_t windowFrames = 0, windowReissued = 0, windowNoView = 0, windowNoTwin = 0, windowOtherDepth = 0;
int imagesSaved[2] = {0, 0};
double windowMs = 0;
unsigned gatesTaken = 0, skyGates = 0;

bool is_gate_frame(uint64_t f) {
    return gatesTaken < config.gateSamples && f >= config.gateFirst && (f - config.gateFirst) % config.gateEvery == 0;
}

uint32_t depth_texel(const uint8_t* row, int x, DXGI_FORMAT f, float& out) {
    switch (f) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            std::memcpy(&out, row + x * 4, 4);
            return 1;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            std::memcpy(&out, row + x * 8, 4);
            return 1;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT: {
            uint32_t v;
            std::memcpy(&v, row + x * 4, 4);
            out = static_cast<float>(v & 0xFFFFFF) / 16777215.0f;
            return 1;
        }
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM: {
            uint16_t v;
            std::memcpy(&v, row + x * 2, 2);
            out = v / 65535.0f;
            return 1;
        }
        default:
            return 0;
    }
}

struct Readback {
    std::vector<uint8_t> bytes;
    UINT rowPitch = 0, width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

bool read_back(ID3D11Texture2D* tex, Readback& out) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    if (d.SampleDesc.Count != 1)
        return false;
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging)))
        return false;
    context1->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(context1->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return false;
    out.rowPitch = m.RowPitch;
    out.width = d.Width;
    out.height = d.Height;
    out.format = d.Format;
    const auto* p = static_cast<const uint8_t*>(m.pData);
    out.bytes.assign(p, p + static_cast<size_t>(m.RowPitch) * d.Height);
    context1->Unmap(staging.Get(), 0);
    return true;
}

bool sample(const Readback& r, int x, int y, float& v) {
    if (x < 0 || y < 0 || x >= static_cast<int>(r.width) || y >= static_cast<int>(r.height))
        return false;
    return depth_texel(r.bytes.data() + static_cast<size_t>(y) * r.rowPitch, x, r.format, v) != 0;
}

// The twin's depth against the eye's at the same points: each focus pixel (a grid) mapped to the eye's pixels through
// the inverse clip remap (the NoAA one: the jitters differ by a fraction of a pixel), nearest texel.
// Depth (reversed Z, UE units: depth = near / distance) as grey, log scale from 1e-4 (far) to 1 (near); sky black.
uint8_t grey(float d) {
    if (!(d > 0))
        return 0;
    const double g = (std::log10(d) + 4.0) / 4.0;
    return static_cast<uint8_t>(std::clamp(g, 0.02, 1.0) * 255);
}

// One gate's images for eye `e`, every focus pixel: the focus depth | the eye's at the same points | where they
// disagree (red: depth only in the focus, blue: only in the eye, yellow: both but more than 2% apart).
void save_images(int e, const Readback& eyeR, const Readback& focusR, double agree) {
    const EyeFocus& ef = eyes[e];
    const int fx0 = e == 0 ? 0 : focusW + kGap, w = focusW, h = focusH;
    std::vector<uint8_t> img(static_cast<size_t>(3 * w) * h * 4, 255);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double nfx = (x + 0.5) / w * 2 - 1, nfy = 1 - (y + 0.5) / h * 2;
            const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
            const int ex = static_cast<int>(std::floor(ef.eyeRectMin[0] + (nex + 1) / 2 * ef.eyeSize[0]));
            const int ey = static_cast<int>(std::floor(ef.eyeRectMin[1] + (1 - ney) / 2 * ef.eyeSize[1]));
            float df = 0, de = 0;
            sample(focusR, fx0 + x, y, df);
            sample(eyeR, ex, ey, de);
            const auto put = [&](int panel, uint8_t b, uint8_t g, uint8_t r) {
                uint8_t* p = &img[(static_cast<size_t>(y) * 3 * w + static_cast<size_t>(panel) * w + x) * 4];
                p[0] = b;
                p[1] = g;
                p[2] = r;
                p[3] = 255;
            };
            put(0, grey(df), grey(df), grey(df));
            put(1, grey(de), grey(de), grey(de));
            const bool fs0 = !(df > 0), es0 = !(de > 0);
            const uint8_t base = static_cast<uint8_t>(grey(de) / 3);
            if (fs0 == es0 && (fs0 || std::fabs(df - de) <= 0.02 * std::max(df, de)))
                put(2, base, base, base);
            else if (es0)
                put(2, 0, 0, 255);  // only in the focus
            else if (fs0)
                put(2, 255, 0, 0);  // only in the eye
            else
                put(2, 0, 220, 255);  // both, apart
        }
    const std::filesystem::path dir = std::filesystem::path(simqvfr::log_directory()) / L"captures";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::wstring path = (dir / (L"acc-focus-depth-gate" + std::to_wstring(gatesTaken) + L"-frame" +
                                      std::to_wstring(fs.frame) + L"-eye" + std::to_wstring(e) + L".png"))
                                  .wstring();
    if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(3 * w), static_cast<unsigned>(h)))
        simqvfr::logf("acc api focus: depth gate %u eye %d (%.2f%%): images in %ls (focus | the eye at the same points | "
                      "red only in the focus, blue only in the eye, yellow apart)",
                      gatesTaken, e, agree * 100, path.c_str());
}

void gate(ID3D11Texture2D* eyeTex, ID3D11Texture2D* twinTex) {
    Readback eyeR, focusR;
    if (!read_back(eyeTex, eyeR) || !read_back(twinTex, focusR)) {
        simqvfr::log_line("acc api focus: depth gate: read-back failed (multisampled depth?)");
        return;
    }
    // A sample counts only with something in front of the eyes: menus and loading screens (both eyes' boxes 90% or
    // more empty depth) are skipped, so the samples land in the first seconds on track (runs are 1-2 minutes).
    {
        uint64_t n = 0, sky = 0;
        for (int e = 0; e < 2; ++e) {
            const int fx0 = e == 0 ? 0 : focusW + kGap;
            for (int y = 2; y < focusH - 2; y += 16)
                for (int x = 2; x < focusW - 2; x += 16) {
                    float df = 0;
                    if (!sample(focusR, fx0 + x, y, df))
                        continue;
                    ++n;
                    sky += df > 0 ? 0 : 1;
                }
        }
        if (!n || sky * 10 >= n * 9) {
            if (skyGates++ % 20 == 0)
                simqvfr::logf("acc api focus: depth gate skipped at frame %llu: the focus boxes are %.0f%% empty (menus or "
                              "loading); %u skipped so far",
                              static_cast<unsigned long long>(fs.frame), n ? 100.0 * sky / n : 100.0, skyGates);
            return;
        }
    }
    ++gatesTaken;
    ++totals.gates;
    for (int e = 0; e < 2; ++e) {
        const EyeFocus& ef = eyes[e];
        if (!ef.valid)
            continue;
        const int fx0 = e == 0 ? 0 : focusW + kGap;
        int best = -1, bestDx = 0, bestDy = 0;
        double agree0 = 0;
        uint64_t skyBoth = 0, focusOnly = 0, eyeOnly = 0, apart = 0, n0 = 0;
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                uint64_t n = 0, agree = 0;
                for (int y = 2; y < focusH - 2; y += 4)
                    for (int x = 2; x < focusW - 2; x += 4) {
                        const double nfx = (x + 0.5) / focusW * 2 - 1, nfy = 1 - (y + 0.5) / focusH * 2;
                        const double nex = (nfx - ef.now.b) / ef.now.a, ney = (nfy - ef.now.d) / ef.now.c;
                        const int ex = static_cast<int>(std::floor(ef.eyeRectMin[0] + (nex + 1) / 2 * ef.eyeSize[0])) + dx;
                        const int ey = static_cast<int>(std::floor(ef.eyeRectMin[1] + (1 - ney) / 2 * ef.eyeSize[1])) + dy;
                        float df = 0, de = 0;
                        if (!sample(focusR, fx0 + x, y, df) || !sample(eyeR, ex, ey, de))
                            continue;
                        ++n;
                        const bool fs0 = df <= 0, es0 = de <= 0;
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
        if (agree0 < 0.99 && imagesSaved[e] < 3) {
            ++imagesSaved[e];
            save_images(e, eyeR, focusR, agree0);
        }
        totals.lastBest[e][0] = bestDx;
        totals.lastBest[e][1] = bestDy;
        simqvfr::logf("acc api focus: depth gate %u frame %llu eye %d: %.2f%% of %llu points agree at 0,0 (best %.2f%% at "
                      "%d,%d eye px); sky in both %.1f%%, depth only in the focus %.2f%%, only in the eye %.2f%%, in both but "
                      "more than 2%% apart %.2f%%",
                      gatesTaken, static_cast<unsigned long long>(fs.frame), e, agree0 * 100,
                      static_cast<unsigned long long>(n0), best / 100.0, bestDx, bestDy,
                      n0 ? 100.0 * skyBoth / n0 : 0.0, n0 ? 100.0 * focusOnly / n0 : 0.0, n0 ? 100.0 * eyeOnly / n0 : 0.0,
                      n0 ? 100.0 * apart / n0 : 0.0);
    }
}

uint64_t previousReissued = 0;  // the last frame's prepass draws drawn again

void new_frame_if_needed() {
    const uint64_t f = frame.load(std::memory_order_relaxed);
    if (fs.frame == f)
        return;
    previousReissued = fs.reissued;
    fs = FrameState{};
    fs.frame = f;
    fs.gateDue = is_gate_frame(f);
}

void on_draw_call(ID3D11DeviceContext* context, const hooks::DrawCall& call) {
    std::lock_guard guard(mutex);
    new_frame_if_needed();
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    int rtCount = 0;
    for (ID3D11RenderTargetView* r : rtvs)
        if (r) {
            ++rtCount;
            r->Release();
        }
    const bool pair = call.instances >= 2 && call.instances % 2 == 0 &&
                      (call.entry == hooks::kDrawIndexedInstanced || call.entry == hooks::kDrawInstanced);
    // The gate: at the base pass's first draw (UE's GBuffer, 3 or more targets, on the eye depth), once a real share of
    // the frame's prepass was drawn again: the prepass is complete there. (The first run took the first other draw
    // after any re-issue, and some frames had a stray two-eye depth draw before UE's clear: half the gates read a
    // twin holding that alone, 2026-11-15 08:30.)
    bool baseStart = false;
    if (fs.gateDue && !fs.gateDone && fs.reissued >= std::max<uint64_t>(10, previousReissued / 2) && rtCount >= 3 && dsv &&
        eyeDepthTexture) {
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(&r);
        baseStart = r.Get() == eyeDepthTexture.Get();
    }
    if (baseStart) {
        fs.gateDone = true;
        const auto it = lastTwinDsv ? twinDepths.find(lastTwinDsv) : twinDepths.end();
        if (eyeDepthTexture && it != twinDepths.end())
            gate(eyeDepthTexture.Get(), it->second.texture.Get());
    }
    if (!pair || rtCount != 0 || !dsv) {  // R1 step 1: the depth prepass only (two-eye draws into depth alone)
        if (dsv)
            dsv->Release();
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
    int views = 0, missing = 0;
    float eyeBuffer[2] = {0, 0};  // the bound Views' target size: the eye pair's (shadow depth passes bind a View too)
    const auto swap = [&](ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots]) {
        for (int i = 0; i < kSlots; ++i) {
            out[i] = in[i];
            const unsigned bytes = buffer_bytes(in[i]);
            if (!shadowed_size(bytes))
                continue;
            const auto s = shadows.find(in[i]);
            const bool isView = s != shadows.end() && looks_like_view(s->second.floats);
            if (!isView) {
                if (s == shadows.end() && bytes == kViewBytes)
                    ++missing;  // a View-sized buffer never seen written
                continue;
            }
            std::memcpy(eyeBuffer, vec(s->second.floats, fv::kBufferSizeAndInvSize), sizeof(eyeBuffer));
            if (ID3D11Buffer* t = twin_view(in[i])) {
                out[i] = t;
                ++views;
            }
        }
    };
    swap(vs, vsTwin);
    swap(ps, psTwin);
    // Only into the eye pair's depth target: its size is the Views' BufferSize (UE's shadow depth passes draw two-eye
    // too, into the shadow maps: 2026-11-15 08:19 run).
    bool eyeTarget = false;
    {
        ComPtr<ID3D11Resource> r;
        dsv->GetResource(&r);
        ComPtr<ID3D11Texture2D> tex;
        if (r && SUCCEEDED(r.As(&tex))) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            eyeTarget = std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) < 0.5f &&
                        std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) < 0.5f;
        }
    }
    if (views && !eyeTarget) {
        ++windowOtherDepth;
        for (ID3D11Buffer* b : vs)
            if (b)
                b->Release();
        for (ID3D11Buffer* b : ps)
            if (b)
                b->Release();
        dsv->Release();
        return;
    }
    TwinDepth* td = views ? twin_depth(dsv) : nullptr;
    if (!views || !td) {
        ++(views ? windowNoTwin : windowNoView);
        ++(views ? totals.skippedNoTwin : totals.skippedNoView);
        (void)missing;
    } else {
        D3D11_VIEWPORT oldVp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        UINT nVp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetViewports(&nVp, oldVp);
        D3D11_RECT oldSc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        UINT nSc = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        context->RSGetScissorRects(&nSc, oldSc);
        const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(pair_width()), static_cast<float>(focusH),
                                   nVp ? oldVp[0].MinDepth : 0.0f, nVp ? oldVp[0].MaxDepth : 1.0f};
        const D3D11_RECT sc = {0, 0, pair_width(), focusH};
        context->OMSetRenderTargets(0, nullptr, td->dsv.Get());
        context->RSSetViewports(1, &vp);
        context->RSSetScissorRects(1, &sc);
        context1->VSSetConstantBuffers1(0, kSlots, vsTwin, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, psTwin, psFirst, psNum);
        if (call.entry == hooks::kDrawIndexedInstanced)
            context->DrawIndexedInstanced(call.count, call.instances, call.start, call.baseVertex, call.startInstance);
        else
            context->DrawInstanced(call.count, call.instances, call.start, call.startInstance);
        context1->VSSetConstantBuffers1(0, kSlots, vs, vsFirst, vsNum);
        context1->PSSetConstantBuffers1(0, kSlots, ps, psFirst, psNum);
        context->RSSetViewports(nVp, oldVp);
        context->RSSetScissorRects(nSc, oldSc);
        context->OMSetRenderTargets(0, nullptr, dsv);
        ++fs.reissued;
        ++totals.reissued;
        lastTwinDsv = dsv;
        if (fs.gateDue) {
            ComPtr<ID3D11Resource> r;
            dsv->GetResource(&r);
            eyeDepthTexture.Reset();
            if (r)
                r.As(&eyeDepthTexture);
        }
    }
    for (ID3D11Buffer* b : vs)
        if (b)
            b->Release();
    for (ID3D11Buffer* b : ps)
        if (b)
            b->Release();
    dsv->Release();
    fs.ms += qpc_ms() - t0;
}

}  // namespace

ApiFocusConfig api_focus_config(const wchar_t* ini) {
    ApiFocusConfig c;
    if (!ini)
        return c;
    c.on = GetPrivateProfileIntW(L"experiment", L"acc_api_focus", 0, ini) != 0;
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
    using E = hooks::Entry;
    uint32_t wanted = 0;
    for (const E e : {E::kDrawIndexed, E::kDraw, E::kDrawIndexedInstanced, E::kDrawInstanced, E::kMap, E::kUnmap,
                      E::kUpdateSubresource, E::kClearDepthStencilView})
        wanted |= 1u << e;
    if (!hooks::install(ctx.Get(), wanted, o)) {
        simqvfr::log_line("acc api focus: the immediate context's hooks NOT installed: off");
        return false;
    }
    simqvfr::logf("acc api focus: on (R1 step 1: the two-eye depth prepass drawn again for the focus views, log only); box "
                  "%.0f%%, density %.0f%%; depth gate from frame %u every %u, %u samples",
                  c.box * 100, c.density * 100, c.gateFirst, c.gateEvery, c.gateSamples);
    return true;
}

void api_focus_frame_end() {
    if (!hooks::installed())
        return;
    hooks::rescan();
    std::lock_guard guard(mutex);
    ++totals.frames;
    ++windowFrames;
    windowReissued += fs.frame == frame.load() ? fs.reissued : 0;
    windowMs += fs.frame == frame.load() ? fs.ms : 0;
    frame.fetch_add(1);
    if (windowFrames >= 900) {
        simqvfr::logf("acc api focus: %llu frames: %.1f prepass draws drawn again per frame (%.3f ms CPU per frame), not "
                      "drawn: %llu without a View twin, %llu without a depth twin, %.1f per frame into other depth targets "
                      "(shadow maps); %llu View twins, %llu syntheses, %llu View-sized writes seen",
                      static_cast<unsigned long long>(windowFrames), static_cast<double>(windowReissued) / windowFrames,
                      windowMs / windowFrames, static_cast<unsigned long long>(windowNoView),
                      static_cast<unsigned long long>(windowNoTwin), static_cast<double>(windowOtherDepth) / windowFrames,
                      static_cast<unsigned long long>(totals.twinsMade),
                      static_cast<unsigned long long>(totals.syntheses), static_cast<unsigned long long>(totals.viewWrites));
        windowFrames = windowReissued = windowNoView = windowNoTwin = windowOtherDepth = 0;
        windowMs = 0;
    }
}

void api_focus_stop() {
    hooks::uninstall();
    std::lock_guard guard(mutex);
    twinViews.clear();
    twinDepths.clear();
    shadows.clear();
    eyeDepthTexture.Reset();
    lastTwinDsv = nullptr;
    context1.Reset();
    device.Reset();
}

ApiFocusTotals api_focus_totals() {
    std::lock_guard guard(mutex);
    return totals;
}

}  // namespace acc
