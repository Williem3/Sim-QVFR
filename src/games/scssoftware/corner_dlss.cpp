// Sim-QVFR's own DLSS on the SCS games (corner.h CornerDlss; dlss_chain.h for the pure parts). On the game's render
// thread, inside the corner's D3D11 observers (our own calls on the context go straight through).
//
// Per eye, after both eyes are drawn, the game runs: copy the scene S into C, SMAA's edges and weights, SMAA's blend C ->
// S', the TAA (S' + history + this and last frame's closest-depth targets -> T), T copied back into S'; its tonemapping
// reads S'. With DLSS: the copy runs, the edges and weights are skipped, the blend is a copy of C into S' (the corner and
// the focus region), the TAA's draw is where DLSS runs in place on S' (its constants bound then: the reprojection the
// vectors take), and the TAA and the copy back are skipped, with their focus replays. The eyes' depth: the game's
// (D32S8, no shader binding) copied into one of ours at the first eye's pass end and again before the second eye's DLSS
// (the eyes share one depth target, and the post comes after both). DLSS needs the game's TAA running (in-game
// anti-aliasing on TAA); where its chain isn't seen, the game's frames stay as they are (logged).
#include "corner_internal.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "../../dev_build.h"
#include "../../engine/d3d11_kit.h"
#include "../../engine/dlss_math.h"
#include "../../log.h"
#include "../lmu/mvr_probe.h"
#include "dlss_chain.h"
#include "dlss_probe_math.h"
#include "pass_probe.h"

namespace scs {
namespace {

namespace dc = dlss_chain;
namespace pm = probe_math;
namespace d3s = simqvfr::d3d11_state;
namespace ch = simqvfr::context_hooks;
using Microsoft::WRL::ComPtr;
using simqvfr::dlss::M4;

// The vectors (DlssPass::vectorsScene), one full-screen triangle over the corner and the focus region.
constexpr char kVectorsShader[] = R"(
cbuffer O : register(b0) {
    float4 sizes;      // the corner's width, height; the focus region's width, height
    float4 remapNow;   // the focus view's clip remap this frame (x' = a x + b w, y' = c y + d w)
    float4 remapPrev;  // and the frame before's
    float4 flags;      // x: the TAA's row 8 offset added, y: the cab's box, z: the focus view on
    row_major float4x4 toTracking;          // the eye's view space (x right, y up, -z forward) -> the tracking space
    row_major float4x4 trackingToPrevClip;  // the tracking space -> the frame before's clip (its pose and FOV)
    float4 head;       // the head in the tracking space
    float4 boxMin;     // the cab's box about it (x right, y up, z back)
    float4 boxMax;
};
cbuffer T : register(b1) { float4 taa[14]; };  // the TAA's own constants as bound for its draw
Texture2D<float4> gbuffer : register(t0);     // the G-buffer target whose x is the view's -z (the sky: >= 0)
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
// Where the point at the eye's uv with view distance d was in the eye's uv the frame before. False: not known.
bool before(float2 uv, float d, out float2 was) {
    float2 ray = uv * taa[13].zw + taa[13].xy;
    float4 p = float4(-d * ray, -d, 1);
    if (flags.y > 0) {
        float3 q = mul(p, toTracking).xyz;
        float3 rel = q - head.xyz;
        if (all(rel > boxMin.xyz) && all(rel < boxMax.xyz)) {  // the cab: the head's motion alone
            float4 c = mul(float4(q, 1), trackingToPrevClip);
            was = c.w > 1e-6 ? c.xy / c.w * float2(0.5, -0.5) + 0.5 : uv;
            return c.w > 1e-6;
        }
    }
    float x = dot(taa[0], p), y = dot(taa[1], p), w = dot(taa[3], p);
    was = uv;
    if (w <= 1e-9)
        return false;
    was = float2(x, y) / w * float2(0.5, -0.5) + 0.5 + (flags.x > 0 ? taa[8].xy : float2(0, 0));
    return true;
}
float depth_at(int2 p) {
    float z = gbuffer.Load(int3(p, 0)).x;
    return z >= 0 ? 65504.0 : -z;
}
float2 ps(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    if (p.x < (int)sizes.x && p.y < (int)sizes.y) {  // the eye
        float2 uv = (float2(p) + 0.5) / sizes.xy;
        float2 was;
        if (!before(uv, depth_at(p), was))
            return float2(0, 0);
        return (was - uv) * sizes.xy;
    }
    int2 q = p - int2((int)sizes.x, 0);
    if (flags.z <= 0 || q.x < 0 || q.x >= (int)sizes.z || q.y >= (int)sizes.w)
        return float2(0, 0);
    float2 fu = (float2(q) + 0.5) / sizes.zw;
    float2 fn = float2(fu.x * 2 - 1, 1 - fu.y * 2);
    float2 en = float2((fn.x - remapNow.y) / remapNow.x, (fn.y - remapNow.w) / remapNow.z);
    float2 eu = float2(en.x * 0.5 + 0.5, 0.5 - en.y * 0.5);
    float2 was;
    if (!before(eu, depth_at(p), was))
        return float2(0, 0);
    float2 wn = float2(was.x * 2 - 1, 1 - was.y * 2);
    float2 pn = float2(remapPrev.x * wn.x + remapPrev.y, remapPrev.z * wn.y + remapPrev.w);
    float2 pu = float2(pn.x * 0.5 + 0.5, 0.5 - pn.y * 0.5);
    return (pu - fu) * sizes.zw;
}
)";

struct Ours {  // kVectorsShader's b0
    float sizes[4], remapNow[4], remapPrev[4], flags[4];
    float toTracking[16], trackingToPrevClip[16];
    float head[4], boxMin[4], boxMax[4];
};

// ---- What the OpenXR side gives (any thread) ----

struct Located {
    XrTime time = 0;
    XrPosef pose[2] = {};
    float tan[2][4] = {};       // as located (left, right, down, up)
    double ourShift[2][2] = {};  // our jitter's clip shift put into the FOV (ourJitter)
    bool valid = false;
};

struct Shared {
    std::mutex mutex;
    static constexpr int kRing = 16;
    Located ring[kRing];
    int next = 0;
    XrTime submitted = 0;
    // The player's settings, live.
    bool livePending = false;
    simqvfr::DlssLive live;
} xs;

std::atomic<bool> configured{false};
CornerDlss cfg;
std::atomic<bool> ourJitterNow{false};

// ---- The render thread ----

struct Track {  // one eye pass's scene camera copied for the jitter
    ComPtr<ID3D11Buffer> staging;
    bool busy = false;
    uint64_t frame = 0;
    int eye = 0;
    Located loc;
};

struct Stamps {  // one frame's anti-aliasing stretches on the GPU, per chain
    ComPtr<ID3D11Query> disjoint, start[2], end[2];
    bool open = false, pending = false, began[2] = {}, ended[2] = {}, dlss[2] = {};
    uint64_t frame = 0;
};

struct Render {
    bool on = false;          // the player's [dlss] on (live)
    bool hotOff = false;      // dev builds' Ctrl+Alt+L
    int jitter = 0, vectors = 0, flip = 0;
    bool keys[4] = {};
    uint64_t frame = 0;
    PassTracker tracker;
    // This frame's located views (the ones the game drew it with: the first after the last submitted frame's time) and
    // the frame before's.
    Located loc, prevLoc;
    float remapNow[2][4] = {}, remapPrev[2][4] = {};
    // The passes: the game's depth target; ours, a copy, and whose it holds.
    ComPtr<ID3D11Texture2D> passDepth[2];
    ComPtr<ID3D11Texture2D> depthCopy;
    ComPtr<ID3D11DepthStencilView> depthDsv;
    D3D11_TEXTURE2D_DESC depthDesc{};
    int depthHolds = -1;
    bool depthFailedSaid = false;
    // This frame's chains (by order: chain k is pass k's eye).
    int closest = 0, copies = 0, edges = 0, weights = 0, blends = 0, taas = 0, backs = 0;
    bool active[2] = {};
    ComPtr<ID3D11ShaderResourceView> gbufferDepth[2];
    uint64_t drawInPass = 0;
    bool tracked = false;
    // The vectors.
    ComPtr<ID3D11Texture2D> vec;
    ComPtr<ID3D11RenderTargetView> vecRtv;
    unsigned vecW = 0, vecH = 0;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> ours, taaRows;
    bool shadersFailed = false;
    // The jitter.
    Track tracks[16];
    dc::JitterTrack jt[2];
    bool lockSaid[2] = {}, gameJitterOn = false, gameJitterKnown = false;
    // The game's TAA seen (its chain), and frames without it.
    bool taaLastFrame = false;
    uint64_t framesWithoutTaa = 0, chainsDlss = 0, chainsGame = 0, waitsJitter = 0, waitsOther = 0, rowsShort = 0;
    bool taaMissingSaid = false;
    // GPU time of the anti-aliasing stretch per eye.
    Stamps stamps[4];
    int stampAt = 0;
    bool endPending = false;
    int endChain = 0;
    pm::Series aaDlss[2], aaGame[2];
    uint64_t evaluationsAt = 0;
    std::map<std::string, uint64_t> whys;  // chains left to the game, by reason
    bool firstRunSaid = false;
    // The texel check (chain 0, every ~10 s, DLSS on or off): four points (the corner's middle, its lower left and upper
    // right quarters, the focus view's middle) at three stages: the copy in's scene, the TAA's output (DLSS's in its
    // place), the copy back's decoded image the tonemapping reads. Read back a few frames later, logged.
    ComPtr<ID3D11Texture2D> probeTex[3][4];
    DXGI_FORMAT probeFormat[3] = {};
    bool probePending = false, probeDlss = false, probeTaken[3] = {};
    uint64_t probeFrame = 0, nextProbe = 300;
    ComPtr<ID3D11Resource> probeFinal;
    unsigned probeAt[4][2] = {};
} rd;

uint64_t pixel_id(ID3D11PixelShader* ps) {
    uint64_t id = 0;
    UINT size = sizeof(id);
    if (!ps || FAILED(ps->GetPrivateData(lmu::kPixelIdGuid, &size, &id)) || size != sizeof(id))
        return 0;
    return id;
}

ID3D11Resource* resource_of(ID3D11View* v) {
    if (!v)
        return nullptr;
    ID3D11Resource* r = nullptr;
    v->GetResource(&r);
    if (r)
        r->Release();  // the view holds it
    return r;
}

// A texture the corner's replays read through twins: written now outside a draw (twin_of copies it again).
void mark_written(ID3D11Resource* res) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (!res)
        return;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return;
    auto* t = static_cast<ID3D11Texture2D*>(res);
    detail::State::Tex& x = detail::g.texes[t];
    if (!x.game)
        x.game = t;
    ++x.writeSerial;
    x.writeFrame = detail::g.stats.frames;
    x.usedFrame = detail::g.stats.frames;
}

unsigned corner_w() { return static_cast<unsigned>(std::lround(detail::g.fx * detail::g.eyeW)); }
unsigned corner_h() { return static_cast<unsigned>(std::lround(detail::g.fy * detail::g.eyeH)); }

// The tracking space from an eye's view space (x right, y up, -z forward), row vectors: p_t = p_v M.
M4 pose_matrix(const XrPosef& pose) {
    const double x = pose.orientation.x, y = pose.orientation.y, z = pose.orientation.z, w = pose.orientation.w;
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};  // eye -> tracking
    M4 m = simqvfr::dlss::identity();
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            m[i * 4 + j] = r[j][i];
    m[12] = pose.position.x;
    m[13] = pose.position.y;
    m[14] = pose.position.z;
    return m;
}

// An eye's view space (x right, y up, -z forward) to its clip (w the distance ahead, no depth), row vectors.
M4 openxr_projection(const float (&t)[4]) {
    const double l = t[0], r = t[1], d = t[2], u = t[3];
    M4 m{};
    m[0] = 2 / (r - l);
    m[8] = (r + l) / (r - l);
    m[5] = 2 / (u - d);
    m[9] = (u + d) / (u - d);
    m[11] = -1;  // w = -z
    m[10] = -1;
    return m;
}

void to_floats(const M4& m, float* out) {
    for (int i = 0; i < 16; ++i)
        out[i] = static_cast<float>(m[i]);
}

// The engine's matrices for its own vectors' fallback, DLSS's depth and FSR's camera (dlss_set_matrices): the eye's view
// in the tracking space (left-handed, +z forward) and its located projection (ordinary depth, 0.2 to 4000 m).
bool engine_matrices(int eye, float (&view)[16], float (&projection)[16]) {
    if (eye < 0 || eye > 1 || !rd.loc.valid)
        return false;
    const XrPosef& p = rd.loc.pose[eye];
    const double q[4] = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
    const double t[3] = {p.position.x, p.position.y, p.position.z};
    to_floats(simqvfr::dlss::head_view(q, t), view);
    const float* f = rd.loc.tan[eye];
    const double l = f[0], r = f[1], d = f[2], u = f[3], n = 0.2, fa = 4000;
    M4 m{};
    m[0] = 2 / (r - l);
    m[8] = -(r + l) / (r - l);
    m[5] = 2 / (u - d);
    m[9] = -(u + d) / (u - d);
    m[10] = fa / (fa - n);
    m[14] = -n * fa / (fa - n);
    m[11] = 1;
    to_floats(m, projection);
    return true;
}

bool make_shaders() {
    if (rd.ps || rd.shadersFailed)
        return rd.ps != nullptr;
    ComPtr<ID3DBlob> vsCode, psCode, errors;
    const bool ok = SUCCEEDED(D3DCompile(kVectorsShader, std::strlen(kVectorsShader), "scs_dlss", nullptr, nullptr, "vs",
                                         "vs_5_0", 0, 0, &vsCode, &errors)) &&
                    SUCCEEDED(D3DCompile(kVectorsShader, std::strlen(kVectorsShader), "scs_dlss", nullptr, nullptr, "ps",
                                         "ps_5_0", 0, 0, &psCode, &errors)) &&
                    SUCCEEDED(detail::g.device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr,
                                                                    &rd.vs)) &&
                    SUCCEEDED(detail::g.device->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr,
                                                                   &rd.ps)) &&
                    simqvfr::make_constant_buffer(detail::g.device.Get(), sizeof(Ours), rd.ours) &&
                    simqvfr::make_constant_buffer(detail::g.device.Get(), 256, rd.taaRows);
    if (!ok) {
        rd.shadersFailed = true;
        rd.ps.Reset();
        simqvfr::logf("scs dlss: the vectors' shader couldn't be made (%s): DLSS off",
                      errors ? static_cast<const char*>(errors->GetBufferPointer()) : "no device object");
    }
    return ok;
}

bool depth_copy_of(ID3D11Texture2D* game) {
    if (!game)
        return false;
    D3D11_TEXTURE2D_DESC d;
    game->GetDesc(&d);
    DXGI_FORMAT typeless = DXGI_FORMAT_UNKNOWN, dsv = DXGI_FORMAT_UNKNOWN;
    switch (d.Format) {
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
            typeless = DXGI_FORMAT_R32G8X24_TYPELESS, dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            break;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
            typeless = DXGI_FORMAT_R24G8_TYPELESS, dsv = DXGI_FORMAT_D24_UNORM_S8_UINT;
            break;
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
            typeless = DXGI_FORMAT_R32_TYPELESS, dsv = DXGI_FORMAT_D32_FLOAT;
            break;
        default: break;
    }
    if (typeless == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1 || d.ArraySize != 1)
        return false;
    if (!rd.depthCopy || rd.depthDesc.Width != d.Width || rd.depthDesc.Height != d.Height || rd.depthDesc.Format != typeless) {
        rd.depthCopy.Reset();
        rd.depthDsv.Reset();
        D3D11_TEXTURE2D_DESC c = d;
        c.Format = typeless;
        c.MipLevels = 1;
        c.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        c.MiscFlags = 0;
        c.CPUAccessFlags = 0;
        c.Usage = D3D11_USAGE_DEFAULT;
        D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
        vd.Format = dsv;
        vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(detail::g.device->CreateTexture2D(&c, nullptr, &rd.depthCopy)) ||
            FAILED(detail::g.device->CreateDepthStencilView(rd.depthCopy.Get(), &vd, &rd.depthDsv))) {
            rd.depthCopy.Reset();
            rd.depthDsv.Reset();
            if (!rd.depthFailedSaid)
                simqvfr::logf("scs dlss: no copy of the eyes' depth (%ux%u format %d): DLSS off", d.Width, d.Height,
                              static_cast<int>(d.Format));
            rd.depthFailedSaid = true;
            return false;
        }
        rd.depthDesc = c;
        simqvfr::logf("scs dlss: the eyes' depth copied into one of ours for DLSS (%ux%u, format %d, %.0f MB)", d.Width,
                      d.Height, static_cast<int>(typeless),
                      d.Width * static_cast<double>(d.Height) * (typeless == DXGI_FORMAT_R32G8X24_TYPELESS ? 8 : 4) / 1048576.0);
    }
    detail::g.context->CopyResource(rd.depthCopy.Get(), game);
    return true;
}

// ---- GPU time of the anti-aliasing stretch (the game's SMAA + TAA, or ours in their place) ----

Stamps& stamps_now() { return rd.stamps[rd.stampAt]; }

void stamp_begin(int chain, bool dlss) {
    if (chain < 0 || chain > 1)
        return;
    Stamps& s = stamps_now();
    if (s.pending)
        return;  // its frame's results not read yet: this frame isn't timed
    if (!s.disjoint) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t{D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(detail::g.device->CreateQuery(&q, &s.disjoint));
        for (int k = 0; k < 2 && ok; ++k)
            ok = SUCCEEDED(detail::g.device->CreateQuery(&t, &s.start[k])) && SUCCEEDED(detail::g.device->CreateQuery(&t, &s.end[k]));
        if (!ok) {
            s.disjoint.Reset();
            return;
        }
    }
    if (!s.open) {
        detail::g.context->Begin(s.disjoint.Get());
        s.open = true;
        s.frame = rd.frame;
    }
    detail::g.context->End(s.start[chain].Get());
    s.began[chain] = true;
    s.dlss[chain] = dlss;
}

void stamp_end(int chain) {
    Stamps& s = stamps_now();
    if (chain < 0 || chain > 1 || !s.open || !s.began[chain] || s.ended[chain])
        return;
    detail::g.context->End(s.end[chain].Get());
    s.ended[chain] = true;
}

void stamps_frame() {
    Stamps& s = stamps_now();
    if (s.open) {
        detail::g.context->End(s.disjoint.Get());
        s.open = false;
        s.pending = true;
        rd.stampAt = (rd.stampAt + 1) % 4;
    }
    for (Stamps& p : rd.stamps) {
        if (!p.pending)
            continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        if (detail::g.context->GetData(p.disjoint.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            continue;
        bool ready = true;
        UINT64 t[2][2] = {};
        for (int k = 0; k < 2 && ready; ++k)
            if (p.began[k] && p.ended[k])
                ready = detail::g.context->GetData(p.start[k].Get(), &t[k][0], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                        detail::g.context->GetData(p.end[k].Get(), &t[k][1], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ready)
            continue;
        for (int k = 0; k < 2; ++k)
            if (!dj.Disjoint && dj.Frequency && p.began[k] && p.ended[k] && t[k][1] >= t[k][0])
                (p.dlss[k] ? rd.aaDlss[k] : rd.aaGame[k]).add(static_cast<double>(t[k][1] - t[k][0]) * 1000.0 / dj.Frequency);
        p.pending = false;
        p.began[0] = p.began[1] = p.ended[0] = p.ended[1] = false;
    }
}

// ---- The jitter ----

void track_scene_draw(int pass) {
    if (rd.tracked || rd.drawInPass < 96 || !detail::g.depthBound || !detail::g.fullSize || pass < 0 || pass > 1)
        return;
    rd.tracked = true;
    Track* t = nullptr;
    for (Track& k : rd.tracks)
        if (!k.busy) {
            t = &k;
            break;
        }
    if (!t)
        return;
    if (!t->staging) {
        const D3D11_BUFFER_DESC d = {512, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
        if (FAILED(detail::g.device->CreateBuffer(&d, nullptr, &t->staging)))
            return;
    }
    ID3D11Buffer* buf = nullptr;
    UINT first = 0, num = 0;
    detail::g.context->VSGetConstantBuffers1(0, 1, &buf, &first, &num);
    if (!buf)
        return;
    D3D11_BUFFER_DESC bd;
    buf->GetDesc(&bd);
    const UINT total = bd.ByteWidth / 16;
    if (!num) {
        first = 0;
        num = total;
    }
    if (first < total) {
        const UINT bytes = std::min(512u, std::min(num, total - first) * 16);
        const D3D11_BOX box{first * 16, 0, 0, first * 16 + bytes, 1, 1};
        detail::g.context->CopySubresourceRegion(t->staging.Get(), 0, 0, 0, 0, buf, 0, &box);
        t->busy = true;
        t->frame = rd.frame;
        t->eye = detail::g.passEye[pass];
        t->loc = rd.loc;
    }
    buf->Release();
}

void read_tracks() {
    for (Track& t : rd.tracks) {
        if (!t.busy || t.frame + 2 > rd.frame)
            continue;
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr = detail::g.context->Map(t.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && t.frame + 60 > rd.frame)
            continue;
        if (SUCCEEDED(hr)) {
            float data[128];
            std::memcpy(data, m.pData, sizeof(data));  // our own staging buffer
            detail::g.context->Unmap(t.staging.Get(), 0);
            const std::vector<pm::Hit> hits = pm::scan_rows(data, 32);
            double px[2];
            const unsigned w = detail::g.eyeW, h = detail::g.eyeH;
            if (t.loc.valid && w && h && pm::centre_offset_px(hits, t.loc.tan[t.eye & 1], w, h, px))
                rd.jt[t.eye & 1].measured(t.frame, px[0] * 2 / w, px[1] * 2 / h, w, h);
        }
        t.busy = false;
    }
    for (int e = 0; e < 2; ++e) {
        const bool locked = rd.jt[e].locked();
        if (locked != rd.lockSaid[e]) {
            rd.lockSaid[e] = locked;
            simqvfr::logf("scs dlss: frame %llu: the game's jitter for the %s eye %s (checks %llu, misses %llu, worst %.3f px)",
                          static_cast<unsigned long long>(rd.frame), e ? "right" : "left",
                          locked ? "LOCKED: predicted from 16 frames before" : "not predictable now",
                          static_cast<unsigned long long>(rd.jt[e].checks()), static_cast<unsigned long long>(rd.jt[e].misses()),
                          rd.jt[e].worst_px());
        }
    }
    // Whether the game jitters at all (its TAA's sequence), logged as it changes (an in-game AA change shows here).
    const double spread = std::max(rd.jt[0].spread_x() * detail::g.eyeW / 2, rd.jt[0].spread_y() * detail::g.eyeH / 2);
    const bool on = spread > 0.05;
    if (rd.jt[0].checks() > 16 && (!rd.gameJitterKnown || on != rd.gameJitterOn)) {
        rd.gameJitterKnown = true;
        rd.gameJitterOn = on;
        simqvfr::logf("scs dlss: frame %llu: the game's own jitter %s (the scene camera's centre spread %.3f px)",
                      static_cast<unsigned long long>(rd.frame), on ? "ON" : "OFF (none in its projection)", spread);
    }
}

// The jitter eye `eye`'s views were drawn with, in each view's render pixels (x right, y down). False: none to hand.
bool jitter_for(int eye, double (&eyePx)[2], double (&focusPx)[2], const float (&remap)[4], unsigned cw, unsigned ch,
                unsigned fw, unsigned fh) {
    double nx = 0, ny = 0;
    if (rd.jitter == 2)
        return false;
    if (rd.jitter == 1) {
        nx = rd.loc.ourShift[eye][0];
        ny = rd.loc.ourShift[eye][1];
    } else if (!rd.jt[eye].predict(rd.frame, nx, ny)) {
        return false;
    }
    const double fx = rd.flip & 1 ? -1 : 1, fy = rd.flip & 2 ? -1 : 1;
    eyePx[0] = fx * nx * cw / 2;
    eyePx[1] = -fy * ny * ch / 2;
    focusPx[0] = fx * nx * remap[0] * fw / 2;
    focusPx[1] = -fy * ny * remap[2] * fh / 2;
    rd.jt[eye].handed(rd.frame, nx, ny);
    return true;
}

// ---- The texel check ----

// Stage `stage`'s four texels of `res` copied into staging textures (read back in read_probe).
void texel_probe(int stage, ID3D11Resource* res) {
    detail::State& g = detail::g;
    D3D11_TEXTURE2D_DESC d{};
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (!res || stage < 0 || stage > 2)
        return;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return;
    static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
    if (d.SampleDesc.Count != 1)
        return;
    const unsigned cw = corner_w(), ch = corner_h();
    const D3D11_RECT f = detail::focus_rect();
    const bool focus = detail::focus_on() && f.right > f.left;
    const unsigned at[4][2] = {{cw / 2, ch / 2},
                               {cw / 4, ch * 3 / 4},
                               {cw * 3 / 4, ch / 4},
                               {focus ? static_cast<unsigned>((f.left + f.right) / 2) : cw / 3,
                                focus ? static_cast<unsigned>(f.bottom / 2) : ch / 3}};
    std::memcpy(rd.probeAt, at, sizeof(at));
    for (int p = 0; p < 4; ++p) {
        ComPtr<ID3D11Texture2D>& t = rd.probeTex[stage][p];
        if (t && rd.probeFormat[stage] != d.Format)
            t.Reset();
        if (!t) {
            D3D11_TEXTURE2D_DESC s{};
            s.Width = s.Height = 1;
            s.MipLevels = s.ArraySize = 1;
            s.Format = d.Format;
            s.SampleDesc.Count = 1;
            s.Usage = D3D11_USAGE_STAGING;
            s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(g.device->CreateTexture2D(&s, nullptr, &t)))
                return;
        }
        if (at[p][0] >= d.Width || at[p][1] >= d.Height)
            continue;
        const D3D11_BOX box{at[p][0], at[p][1], 0, at[p][0] + 1, at[p][1] + 1, 1};
        g.context->CopySubresourceRegion(t.Get(), 0, 0, 0, 0, res, 0, &box);
    }
    rd.probeFormat[stage] = d.Format;
    rd.probeTaken[stage] = true;
}

float half_to_float(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    const float v = e == 0 ? std::ldexp(static_cast<float>(m), -24)
                  : e == 31 ? (m ? NAN : INFINITY)
                            : std::ldexp(static_cast<float>(m | 1024), static_cast<int>(e) - 25);
    return s ? -v : v;
}

void read_probe() {
    if (!rd.probePending || rd.frame < rd.probeFrame + 3)
        return;
    std::string line;
    bool waiting = false;
    for (int p = 0; p < 4 && !waiting; ++p) {
        char head[64];
        std::snprintf(head, sizeof(head), " | (%u,%u):", rd.probeAt[p][0], rd.probeAt[p][1]);
        line += head;
        for (int s = 0; s < 3; ++s) {
            if (!rd.probeTaken[s] || !rd.probeTex[s][p]) {
                line += " -";
                continue;
            }
            D3D11_MAPPED_SUBRESOURCE m{};
            const HRESULT hr = detail::g.context->Map(rd.probeTex[s][p].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING && rd.frame < rd.probeFrame + 60) {
                waiting = true;
                break;
            }
            char b[96] = " ?";
            if (SUCCEEDED(hr)) {
                const DXGI_FORMAT f = rd.probeFormat[s];
                if (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
                    uint16_t h[4];
                    std::memcpy(h, m.pData, sizeof(h));
                    std::snprintf(b, sizeof(b), " %s %.4g,%.4g,%.4g,%.3g", s == 0 ? "in" : s == 1 ? "aa" : "out",
                                  half_to_float(h[0]), half_to_float(h[1]), half_to_float(h[2]), half_to_float(h[3]));
                } else {
                    uint32_t raw[2];
                    std::memcpy(raw, m.pData, sizeof(raw));
                    std::snprintf(b, sizeof(b), " %s format %d raw %08x %08x", s == 0 ? "in" : s == 1 ? "aa" : "out",
                                  static_cast<int>(f), raw[0], raw[1]);
                }
                detail::g.context->Unmap(rd.probeTex[s][p].Get(), 0);
            }
            line += b;
        }
    }
    if (waiting)
        return;
    simqvfr::logf("scs dlss: texels at frame %llu, DLSS %s (in: the copy in's scene, aa: the TAA's output or DLSS's in its "
                  "place, out: the copy back's decoded image the tonemapping reads)%s",
                  static_cast<unsigned long long>(rd.probeFrame), rd.probeDlss ? "ON" : "off (the game's TAA)", line.c_str());
    rd.probePending = false;
    rd.probeFinal.Reset();
    rd.nextProbe = rd.frame + 600;
}

// ---- The chain ----

// Why a chain was left to the game: counted, each reason logged the first time (and in the summaries).
void note_why(const char* why) {
    if (!why)
        return;
    uint64_t& n = rd.whys[why];
    if (n++ == 0)
        simqvfr::logf("scs dlss: frame %llu: a chain left to the game: %s", static_cast<unsigned long long>(rd.frame), why);
}

// Whether chain k (pass k's eye) goes through DLSS this frame (decided at its first draw).
bool can_run(int k, const char*& why) {
    why = nullptr;
    const detail::State& g = detail::g;
    if (!rd.on || rd.hotOff || !simqvfr::dlss_wanted())
        return why = "off", false;
    if (k > 1 || !g.active || g.stock || g.scaleMismatch || !g.eyeW)
        return why = "not a cornered frame", false;
    if (!rd.taaLastFrame)
        return why = "the game's TAA not seen in the frame before", false;
    // (The eye's G-buffer depth is taken at its closest-depth pass, which may come after this draw: checked at the TAA's.)
    if (k == 0 && rd.depthHolds != 0)
        return why = "the first eye's depth not copied", false;
    if (!rd.loc.valid || !rd.prevLoc.valid)
        return why = "no located views", false;
    if (rd.jitter == 0 && !rd.jt[g.passEye[k] & 1].locked()) {
        ++rd.waitsJitter;
        return why = "the game's jitter not locked", false;
    }
    if (!make_shaders())
        return why = "no shaders", false;
    return true;
}

void ensure_vectors(unsigned w, unsigned h) {
    if (rd.vec && rd.vecW == w && rd.vecH == h)
        return;
    rd.vec.Reset();
    rd.vecRtv.Reset();
    if (!simqvfr::make_texture2d(detail::g.device.Get(), rd.vec, w, h, DXGI_FORMAT_R16G16_FLOAT,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(detail::g.device->CreateRenderTargetView(rd.vec.Get(), nullptr, &rd.vecRtv))) {
        rd.vec.Reset();
        rd.vecRtv.Reset();
        return;
    }
    rd.vecW = w;
    rd.vecH = h;
    simqvfr::logf("scs dlss: the vectors' texture %ux%u", w, h);
}

// The vectors for chain k (its eye's corner and focus region) from the TAA's constants bound now.
bool draw_vectors(int k, int eye, unsigned cw, unsigned ch, unsigned fw, unsigned fh, bool focus) {
    detail::State& g = detail::g;
    ID3D11Buffer* buf = nullptr;
    UINT first = 0, num = 0;
    g.context->PSGetConstantBuffers1(0, 1, &buf, &first, &num);
    if (!buf)
        return false;
    D3D11_BUFFER_DESC bd;
    buf->GetDesc(&bd);
    const UINT total = bd.ByteWidth / 16;
    if (!num) {
        first = 0;
        num = total;
    }
    const bool rows = first + 14 <= total && num >= 14;
    if (rows) {
        const D3D11_BOX box{first * 16, 0, 0, first * 16 + 224, 1, 1};
        g.context->CopySubresourceRegion(rd.taaRows.Get(), 0, 0, 0, 0, buf, 0, &box);
    }
    buf->Release();
    if (!rows) {
        if (rd.rowsShort++ < 4)
            simqvfr::logf("scs dlss: the TAA's constants are shorter than its 14 rows (%u+%u of %u): this eye left to the game",
                          first, num, total);
        return false;
    }
    ensure_vectors(cw + (focus ? fw : 0), std::max(ch, focus ? fh : 0u));
    if (!rd.vec)
        return false;
    Ours o{};
    o.sizes[0] = static_cast<float>(cw);
    o.sizes[1] = static_cast<float>(ch);
    o.sizes[2] = static_cast<float>(fw);
    o.sizes[3] = static_cast<float>(fh);
    std::memcpy(o.remapNow, rd.remapNow[eye], sizeof(o.remapNow));
    std::memcpy(o.remapPrev, rd.remapPrev[eye], sizeof(o.remapPrev));
    o.flags[0] = rd.vectors == 0 ? 1.0f : 0.0f;
    o.flags[1] = cfg.cab ? 1.0f : 0.0f;
    o.flags[2] = focus ? 1.0f : 0.0f;
    to_floats(pose_matrix(rd.loc.pose[eye]), o.toTracking);
    M4 inv;
    if (!simqvfr::dlss::invert(pose_matrix(rd.prevLoc.pose[eye]), inv))
        inv = simqvfr::dlss::identity();
    to_floats(simqvfr::dlss::mul(inv, openxr_projection(rd.prevLoc.tan[eye])), o.trackingToPrevClip);
    for (int i = 0; i < 3; ++i) {
        const float a = (&rd.loc.pose[0].position.x)[i], b = (&rd.loc.pose[1].position.x)[i];
        o.head[i] = (a + b) / 2;
    }
    o.boxMin[0] = static_cast<float>(-cfg.cabBox[0]);
    o.boxMax[0] = static_cast<float>(cfg.cabBox[1]);
    o.boxMin[1] = static_cast<float>(-cfg.cabBox[2]);
    o.boxMax[1] = static_cast<float>(cfg.cabBox[3]);
    o.boxMin[2] = static_cast<float>(-cfg.cabBox[4]);
    o.boxMax[2] = static_cast<float>(cfg.cabBox[5]);
    g.context->UpdateSubresource(rd.ours.Get(), 0, nullptr, &o, 0, 0);
    if (rd.vectors == 3) {
        const float zero[4] = {};
        g.context->ClearRenderTargetView(rd.vecRtv.Get(), zero);
        return true;
    }
    d3s::Spec spec;
    spec.parts = d3s::kAll;
    spec.psCb = {0, 2};
    spec.psSrv = {0, 1};
    spec.instances = false;
    spec.emptyRects = true;
    const simqvfr::D3D11StateGuard guard(g.context.Get(), spec);
    g.context->GSSetShader(nullptr, nullptr, 0);
    g.context->HSSetShader(nullptr, nullptr, 0);
    g.context->DSSetShader(nullptr, nullptr, 0);
    g.context->RSSetState(nullptr);
    g.context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    g.context->OMSetDepthStencilState(nullptr, 0);
    g.context->IASetInputLayout(nullptr);
    g.context->OMSetRenderTargets(1, rd.vecRtv.GetAddressOf(), nullptr);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(rd.vecW), static_cast<float>(rd.vecH), 0, 1};
    g.context->RSSetViewports(1, &vp);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(rd.vs.Get(), nullptr, 0);
    g.context->PSSetShader(rd.ps.Get(), nullptr, 0);
    ID3D11Buffer* cbs[2] = {rd.ours.Get(), rd.taaRows.Get()};
    g.context->PSSetConstantBuffers(0, 2, cbs);
    ID3D11ShaderResourceView* srv = rd.gbufferDepth[k].Get();
    g.context->PSSetShaderResources(0, 1, &srv);
    g.context->Draw(3, 0);
    return true;
}

// False: not done (the game's TAA runs instead, on the scene as copied).
bool run_dlss(int k, ID3D11Resource* scene) {
    detail::State& g = detail::g;
    const int eye = g.passEye[k] & 1;
    const unsigned cw = corner_w(), ch = corner_h();
    const bool focus = detail::focus_on();
    const D3D11_RECT f = detail::focus_rect();
    const unsigned fw = focus ? static_cast<unsigned>(f.right - f.left) : 0, fh = focus ? static_cast<unsigned>(f.bottom) : 0;
    // The eye's depth: the first eye's copied at its pass's end; the second's is still the game's target now.
    if (rd.depthHolds != k) {
        if (k == 0 || !depth_copy_of(rd.passDepth[k].Get()))  // the first eye's is gone from the game's target by now
            return false;
        rd.depthHolds = k;
    }
    if (!rd.depthDsv)
        return false;
    const bool ownVectors = rd.vectors == 2;
    if (!ownVectors && !draw_vectors(k, eye, cw, ch, fw, fh, focus))
        return false;
    simqvfr::DlssPass pass;
    pass.eye = eye;
    pass.eyeWidth = cw;
    pass.eyeHeight = ch;
    pass.focus = focus;
    pass.focusWidth = fw;
    pass.focusHeight = fh;
    std::memcpy(pass.remap, rd.remapNow[eye], sizeof(pass.remap));
    pass.vectorsScene = ownVectors ? nullptr : rd.vec.Get();
    pass.jitterGiven = jitter_for(eye, pass.eyeJitter, pass.focusJitter, rd.remapNow[eye], cw, ch, fw, fh);
    if (!pass.jitterGiven) {  // none to hand: DLSS told there was none (it then only smooths over time)
        pass.jitterGiven = true;
        pass.eyeJitter[0] = pass.eyeJitter[1] = pass.focusJitter[0] = pass.focusJitter[1] = 0;
    }
    simqvfr::dlss_after_resolve(g.context.Get(), scene, rd.depthDsv.Get(), pass);
    mark_written(scene);
    ++rd.chainsDlss;
    if (!rd.firstRunSaid) {
        rd.firstRunSaid = true;
        simqvfr::logf("scs dlss: frame %llu: DLSS RUNNING: the %s eye's chain through it (corner %ux%u%s)",
                      static_cast<unsigned long long>(rd.frame), eye ? "right" : "left", cw, ch, focus ? ", focus view beside" : "");
    }
    return true;
}

bool hotkey(int i, int key) {
    const bool down = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_MENU) & 0x8000) &&
                      (GetAsyncKeyState(key) & 0x8000);
    const bool pressed = down && !rd.keys[i];
    rd.keys[i] = down;
    return pressed;
}

const char* jitter_name(int j) { return j == 0 ? "the game's, measured" : j == 1 ? "ours alone" : "none"; }
const char* vectors_name(int v) {
    return v == 0 ? "the TAA's reprojection" : v == 1 ? "the TAA's without its row 8 offset" : v == 2 ? "the engine's own (OpenXR)" : "zero";
}

void summary() {
    char eyes[600];
    std::snprintf(eyes, sizeof(eyes),
                  "the anti-aliasing stretch on the GPU: chain A with DLSS %s, the game's SMAA+TAA %s; chain B with DLSS %s, "
                  "the game's %s",
                  rd.aaDlss[0].line("ms").c_str(), rd.aaGame[0].line("ms").c_str(), rd.aaDlss[1].line("ms").c_str(),
                  rd.aaGame[1].line("ms").c_str());
    simqvfr::logf("scs dlss: frame %llu: chains through DLSS %llu, left to the game %llu (waiting for the jitter's lock %llu); "
                  "frames without the game's TAA %llu; DLSS evaluations %llu; jitter %s (game's: left eye locked %d, %llu checks, "
                  "%llu misses, worst %.3f px; right %d, %llu, %llu, %.3f px), vectors %s, flip %d; %s",
                  static_cast<unsigned long long>(rd.frame), static_cast<unsigned long long>(rd.chainsDlss),
                  static_cast<unsigned long long>(rd.chainsGame), static_cast<unsigned long long>(rd.waitsJitter),
                  static_cast<unsigned long long>(rd.framesWithoutTaa),
                  static_cast<unsigned long long>(simqvfr::dlss_evaluations_total()), jitter_name(rd.jitter),
                  rd.jt[0].locked() ? 1 : 0, static_cast<unsigned long long>(rd.jt[0].checks()),
                  static_cast<unsigned long long>(rd.jt[0].misses()), rd.jt[0].worst_px(), rd.jt[1].locked() ? 1 : 0,
                  static_cast<unsigned long long>(rd.jt[1].checks()), static_cast<unsigned long long>(rd.jt[1].misses()),
                  rd.jt[1].worst_px(), vectors_name(rd.vectors), rd.flip, eyes);
    std::string whys;
    for (const auto& [why, n] : rd.whys)
        whys += " " + why + ": " + std::to_string(n) + ";";
    if (!whys.empty())
        simqvfr::logf("scs dlss: frame %llu: chains left to the game, by reason:%s", static_cast<unsigned long long>(rd.frame),
                      whys.c_str());
    for (int e = 0; e < 2; ++e) {
        rd.jt[e].reset_stats();
        rd.aaDlss[e] = rd.aaGame[e] = pm::Series{};
    }
}

}  // namespace

// ---- The corner's calls (detail) ----

namespace detail {

void dlss_targets(UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!configured.load(std::memory_order_acquire))
        return;
    PassTracker::Bind b;
    b.depth = dsv != nullptr;
    for (UINT i = 0; i < count && rtvs; ++i)
        b.targets += rtvs[i] ? 1 : 0;
    b.first = count && rtvs ? rtvs[0] : nullptr;
    if (count && rtvs && rtvs[0]) {
        size_of(rtvs[0], b.width, b.height);
    }
    const int before = rd.tracker.segment();
    rd.tracker.bind(b, 0);
    const int after = rd.tracker.segment();
    if (after == before)
        return;
    if (before == 0 && rd.on && !rd.hotOff && simqvfr::dlss_wanted() && rd.passDepth[0]) {
        // The first eye's pass ended: its depth copied now (the second eye's pass clears the shared target).
        if (depth_copy_of(rd.passDepth[0].Get()))
            rd.depthHolds = 0;
    }
    if (after == 0 || after == 1) {
        rd.drawInPass = 0;
        rd.tracked = false;
        rd.passDepth[after].Reset();
        if (dsv) {
            ComPtr<ID3D11Resource> r;
            dsv->GetResource(&r);
            r.As(&rd.passDepth[after]);
        }
        if (after == 0) {  // the views this frame was drawn with: the first located after the last submitted frame
            std::lock_guard lock(xs.mutex);
            const Located* best = nullptr;
            const Located* newest = nullptr;
            for (const Located& l : xs.ring) {
                if (!l.valid)
                    continue;
                if (!newest || l.time > newest->time)
                    newest = &l;
                if (l.time > xs.submitted && (!best || l.time < best->time))
                    best = &l;
            }
            if (best || newest)
                rd.loc = best ? *best : *newest;
        }
    }
}

bool dlss_draw(ch::Entry entry, UINT count) {
    if (!configured.load(std::memory_order_acquire) || GetCurrentThreadId() != g.thread)
        return false;
    if (rd.endPending) {  // the draw after a chain's copy back: its stretch ends here
        rd.endPending = false;
        stamp_end(rd.endChain);
        if (rd.probeFinal) {  // the texel check's last stage: the copy back's decoded image
            texel_probe(2, rd.probeFinal.Get());
            rd.probeFinal.Reset();
        }
    }
    const int seg = rd.tracker.segment();
    const bool indexed = entry == ch::kDrawIndexed || entry == ch::kDrawIndexedInstanced;
    if (indexed) {
        if (seg == 0 || seg == 1) {
            ++rd.drawInPass;
            track_scene_draw(seg);
        }
        return false;
    }
    if ((entry != ch::kDraw && entry != ch::kDrawInstanced) || count != 3)
        return false;
    ID3D11PixelShader* psObj = nullptr;
    g.context->PSGetShader(&psObj, nullptr, nullptr);
    const uint64_t id = pixel_id(psObj);
    if (psObj)
        psObj->Release();
    const dc::Role role = dc::role_of(id);
    switch (role) {
        case dc::Role::closestDepth: {
            const int k = rd.closest++;
            if (k < 2) {
                ID3D11ShaderResourceView* v = nullptr;
                g.context->PSGetShaderResources(12, 1, &v);
                rd.gbufferDepth[k].Attach(v);
            }
            return false;
        }
        case dc::Role::copyIn: {
            const int k = rd.copies++;
            if (k > 1)
                return false;
            const char* why = nullptr;
            rd.active[k] = can_run(k, why);
            if (!rd.active[k]) {
                ++rd.chainsGame;
                note_why(why);
            }
            stamp_begin(k, rd.active[k]);  // the anti-aliasing stretch, from the copy in (with or without SMAA)
            return false;
        }
        case dc::Role::smaaEdges: {
            const int k = rd.edges++;
            return k < 2 && rd.active[k];
        }
        case dc::Role::smaaWeights: {
            const int k = rd.weights++;
            return k < 2 && rd.active[k];
        }
        case dc::Role::smaaBlend: {
            const int k = rd.blends++;
            if (k > 1 || !rd.active[k])
                return false;
            // C (its input) into S' (its target) over the corner and the focus region, in the blend's place.
            ID3D11ShaderResourceView* in = nullptr;
            g.context->PSGetShaderResources(0, 1, &in);
            ID3D11RenderTargetView* out = nullptr;
            g.context->OMGetRenderTargets(1, &out, nullptr);
            ID3D11Resource* src = resource_of(in);
            ID3D11Resource* dst = resource_of(out);
            bool ok = src && dst && src != dst;
            if (ok) {
                const D3D11_RECT f = focus_rect();
                const UINT w = std::max<UINT>(corner_w(), focus_on() ? static_cast<UINT>(f.right) : 0);
                const UINT h = std::max<UINT>(corner_h(), focus_on() ? static_cast<UINT>(f.bottom) : 0);
                const D3D11_BOX box{0, 0, 0, w, h, 1};
                g.context->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &box);
                mark_written(dst);
            }
            if (in)
                in->Release();
            if (out)
                out->Release();
            if (!ok)  // unexpected: the game's blend runs (and its TAA after it)
                rd.active[k] = false;
            return ok;
        }
        case dc::Role::taa: {
            const int k = rd.taas++;
            if (k == 0 && !rd.probePending && rd.frame >= rd.nextProbe) {  // the texel check, either way
                ID3D11ShaderResourceView* v = nullptr;
                g.context->PSGetShaderResources(1, 1, &v);
                if (ID3D11Resource* r = resource_of(v)) {
                    rd.probePending = true;
                    rd.probeDlss = rd.active[0];
                    rd.probeFrame = rd.frame;
                    rd.probeTaken[0] = rd.probeTaken[1] = rd.probeTaken[2] = false;
                    texel_probe(0, r);  // the scene as the copy in made it
                }
                if (v)
                    v->Release();
            }
            if (k > 1 || !rd.active[k])
                return false;
            ID3D11ShaderResourceView* in = nullptr;
            g.context->PSGetShaderResources(1, 1, &in);
            ID3D11Resource* scene = resource_of(in);
            // The TAA's output T: what the game's copy back reads. The scene here is the copy in's: exposed and
            // compressed (c e / (1 + c e)); the copy back sharpens it and undoes that into the target the tonemapping
            // reads. So DLSS's output goes into T and the copy back runs as the game's (the run of 2026-11-30 14:00
            // skipped it: the tonemapping read the compressed image, nearly black but for the bloom).
            ID3D11RenderTargetView* outView = nullptr;
            g.context->OMGetRenderTargets(1, &outView, nullptr);
            ID3D11Resource* out = resource_of(outView);
            if (!rd.gbufferDepth[k])
                note_why("the eye's G-buffer depth not seen before its TAA");
            const bool probe = k == 0 && rd.probePending && rd.probeFrame == rd.frame;
            const bool done = scene && out && scene != out && rd.gbufferDepth[k] && run_dlss(k, scene);
            if (done) {
                const D3D11_RECT f = focus_rect();
                const UINT w = std::max<UINT>(corner_w(), focus_on() ? static_cast<UINT>(f.right) : 0);
                const UINT h = std::max<UINT>(corner_h(), focus_on() ? static_cast<UINT>(f.bottom) : 0);
                const D3D11_BOX box{0, 0, 0, w, h, 1};
                g.context->CopySubresourceRegion(out, 0, 0, 0, 0, scene, 0, &box);
                mark_written(out);
                if (probe)
                    texel_probe(1, out);  // DLSS's output, in the TAA's place
            }
            if (in)
                in->Release();
            if (outView)
                outView->Release();
            if (!done)  // the game's TAA runs on the copied scene
                rd.active[k] = false;
            return done;
        }
        case dc::Role::copyBack: {
            const int k = rd.backs++;
            if (k > 1)
                return false;
            rd.endPending = true;
            rd.endChain = k;
            if (k == 0 && rd.probePending && rd.probeFrame == rd.frame && !rd.probeFinal) {
                if (!rd.probeTaken[1]) {  // the game's TAA ran: its output, as the copy back reads it
                    ID3D11ShaderResourceView* t = nullptr;
                    g.context->PSGetShaderResources(1, 1, &t);
                    if (ID3D11Resource* r = resource_of(t))
                        texel_probe(1, r);
                    if (t)
                        t->Release();
                }
                // Its target, read at the next draw: what the tonemapping reads.
                ID3D11RenderTargetView* v = nullptr;
                g.context->OMGetRenderTargets(1, &v, nullptr);
                if (v) {
                    ComPtr<ID3D11Resource> r;
                    v->GetResource(&r);
                    rd.probeFinal = r;
                    v->Release();
                }
            }
            return false;  // runs as the game's: it decodes the TAA's output (DLSS's, with DLSS on)
        }
        default: return false;
    }
}

void dlss_frame() {
    if (!configured.load(std::memory_order_acquire) || !g.context)
        return;
    const PassTracker::Frame f = rd.tracker.end_frame(0);
    if (rd.endPending) {
        rd.endPending = false;
        stamp_end(rd.endChain);
    }
    stamps_frame();
    // The game's TAA in this frame (its chain): DLSS needs it.
    const bool stereo = f.passes >= 2;
    rd.taaLastFrame = rd.taas > 0;
    if (stereo && !rd.taaLastFrame) {
        ++rd.framesWithoutTaa;
        if (!rd.taaMissingSaid) {
            rd.taaMissingSaid = true;
            simqvfr::logf("scs dlss: frame %llu: no TAA pass in the game's chain (in-game anti-aliasing not TAA?): DLSS "
                          "waits, the game's frames as they are",
                          static_cast<unsigned long long>(rd.frame));
        }
    } else if (stereo && rd.taaMissingSaid) {
        rd.taaMissingSaid = false;
        simqvfr::logf("scs dlss: frame %llu: the game's TAA pass is back (%llu frames without it so far)",
                      static_cast<unsigned long long>(rd.frame), static_cast<unsigned long long>(rd.framesWithoutTaa));
    }
    ++rd.frame;
    read_tracks();
    read_probe();
    simqvfr::dlss_frame_end(rd.frame);
    // This frame's boxes (the corner set them at its start, just before) and the frame before's.
    for (int e = 0; e < 2; ++e) {
        std::memcpy(rd.remapPrev[e], rd.remapNow[e], sizeof(rd.remapPrev[e]));
        box_remap(g.box[e], rd.remapNow[e]);
    }
    rd.prevLoc = rd.loc;
    rd.closest = rd.copies = rd.edges = rd.weights = rd.blends = rd.taas = rd.backs = 0;
    rd.active[0] = rd.active[1] = false;
    rd.gbufferDepth[0].Reset();
    rd.gbufferDepth[1].Reset();
    rd.passDepth[0].Reset();
    rd.passDepth[1].Reset();
    rd.depthHolds = -1;
    {  // the player's settings, live
        std::lock_guard lock(xs.mutex);
        if (xs.livePending) {
            xs.livePending = false;
            rd.on = xs.live.on;
            simqvfr::dlss_live(xs.live);
        }
    }
    if constexpr (simqvfr::kDevBuild) {  // the run's A/Bs
        if (hotkey(0, 'L')) {
            rd.hotOff = !rd.hotOff;
            simqvfr::logf("scs dlss: Ctrl+Alt+L: frame %llu: DLSS %s", static_cast<unsigned long long>(rd.frame),
                          rd.hotOff ? "OFF (the game's SMAA+TAA)" : "on");
        }
        if (hotkey(1, 'U')) {
            rd.jitter = (rd.jitter + 1) % 3;
            simqvfr::logf("scs dlss: Ctrl+Alt+U: frame %llu: the jitter handed to DLSS: %s",
                          static_cast<unsigned long long>(rd.frame), jitter_name(rd.jitter));
        }
        if (hotkey(2, 'Y')) {
            rd.vectors = (rd.vectors + 1) % 4;
            simqvfr::logf("scs dlss: Ctrl+Alt+Y: frame %llu: the vectors: %s", static_cast<unsigned long long>(rd.frame),
                          vectors_name(rd.vectors));
        }
        if (hotkey(3, 'O')) {
            rd.flip = (rd.flip + 1) % 4;
            simqvfr::logf("scs dlss: Ctrl+Alt+O: frame %llu: the jitter handed to DLSS negated on %s",
                          static_cast<unsigned long long>(rd.frame),
                          rd.flip == 0 ? "neither axis" : rd.flip == 1 ? "x" : rd.flip == 2 ? "y" : "both axes");
        }
    }
    if (rd.frame % 900 == 0)
        summary();
}

void dlss_release() {
    if (!configured.load(std::memory_order_acquire))
        return;
    if (rd.frame)
        summary();
    simqvfr::dlss_shutdown();  // its features and NGX belong to the session's device
    for (Track& t : rd.tracks)
        t = Track{};
    for (Stamps& s : rd.stamps)
        s = Stamps{};
    rd.stampAt = 0;
    rd.vec.Reset();
    rd.vecRtv.Reset();
    rd.vecW = rd.vecH = 0;
    rd.vs.Reset();
    rd.ps.Reset();
    rd.ours.Reset();
    rd.taaRows.Reset();
    rd.shadersFailed = false;
    rd.depthCopy.Reset();
    rd.depthDsv.Reset();
    rd.depthDesc = {};
    rd.gbufferDepth[0].Reset();
    rd.gbufferDepth[1].Reset();
    rd.passDepth[0].Reset();
    rd.passDepth[1].Reset();
    rd.tracker = PassTracker{};
    rd.jt[0].clear();
    rd.jt[1].clear();
    rd.lockSaid[0] = rd.lockSaid[1] = false;
    for (auto& stage : rd.probeTex)
        for (auto& t : stage)
            t.Reset();
    rd.probeFinal.Reset();
    rd.probePending = false;
}

}  // namespace detail

// ---- The adapter's calls ----

void corner_dlss_configure(const CornerDlss& c) {
    cfg = c;
    rd.on = c.run.views > 0;
    rd.jitter = c.jitter;
    rd.vectors = c.vectors;
    rd.flip = c.flip;
    ourJitterNow.store(c.ourJitter || c.jitter == 1, std::memory_order_relaxed);
    simqvfr::DlssRun run = c.run;
    run.jitter = c.ourJitter || c.jitter == 1;  // the engine moves the FOV only for ours
    run.flipX = run.flipY = false;               // flipped here (CornerDlss::flip, live)
    run.car = false;                             // the cab is ours (the vectors' shader)
    run.focusScale = 100;                        // DLAA on the focus view: the corner draws it at its size
    run.textureSharpening = 0;                   // the pixel shaders' twins are LMU's
    run.depthReversed = true;                    // the game's depth: 1 near, 0 far
    run.fsrWhereNoDlss = true;
    run.ldrInput = true;                         // the TAA's compressed image (0..1): no HDR flag, no auto exposure
    run.lightGlow = 0;                           // (an HDR exposure scale: not for that image)
    simqvfr::dlss_set_matrices(&engine_matrices);
    simqvfr::dlss_start(run);
    configured.store(true, std::memory_order_release);
    simqvfr::logf("scs dlss: %s at launch; in the game's anti-aliasing chain (SMAA and TAA skipped, DLSS on the corner "
                  "and the focus view); jitter %s%s, vectors %s, flip %d, the cab's box %s (%.1f %.1f %.1f %.1f %.1f %.1f m)%s",
                  rd.on ? "ON" : "off", jitter_name(c.jitter), c.ourJitter ? " (and ours through the located FOV)" : "",
                  vectors_name(c.vectors), c.flip, c.cab ? "on" : "off", c.cabBox[0], c.cabBox[1], c.cabBox[2], c.cabBox[3],
                  c.cabBox[4], c.cabBox[5],
                  simqvfr::kDevBuild ? "; Ctrl+Alt+L DLSS off/on, U the jitter, Y the vectors, O the jitter's signs" : "");
}

void corner_dlss_live(bool on, int eyePreset, int focusPreset, int upscaler, int lightGlow) {
    if (!configured.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(xs.mutex);
    simqvfr::DlssLive l;
    l.on = on;
    l.focusScale = 100;
    l.preset = focusPreset;
    l.eyePreset = eyePreset;
    l.textureSharpening = 0;
    l.upscaler = upscaler;
    l.lightGlow = 0;  // (the image DLSS takes is in 0..1: no exposure scale)
    (void)lightGlow;
    xs.live = l;
    xs.livePending = true;
}

void corner_dlss_located(const XrViewLocateInfo* info, XrView* views, uint32_t count) {
    if (!configured.load(std::memory_order_acquire) || !info || !views || count < 2)
        return;
    Located l;
    l.time = info->displayTime;
    for (int e = 0; e < 2; ++e) {
        l.pose[e] = views[e].pose;
        l.tan[e][0] = std::tan(views[e].fov.angleLeft);
        l.tan[e][1] = std::tan(views[e].fov.angleRight);
        l.tan[e][2] = std::tan(views[e].fov.angleDown);
        l.tan[e][3] = std::tan(views[e].fov.angleUp);
    }
    l.valid = true;
    if (ourJitterNow.load(std::memory_order_relaxed)) {  // the engine's jitter into the FOV; its clip shift kept
        simqvfr::dlss_jitter_views(views, count);
        for (int e = 0; e < 2; ++e) {
            const double t[4] = {std::tan(views[e].fov.angleLeft), std::tan(views[e].fov.angleRight),
                                 std::tan(views[e].fov.angleDown), std::tan(views[e].fov.angleUp)};
            // The off-centre terms' change: -(r + l) / (r - l) after, less before.
            l.ourShift[e][0] = -(t[1] + t[0]) / (t[1] - t[0]) + (static_cast<double>(l.tan[e][1]) + l.tan[e][0]) / (l.tan[e][1] - l.tan[e][0]);
            l.ourShift[e][1] = -(t[3] + t[2]) / (t[3] - t[2]) + (static_cast<double>(l.tan[e][3]) + l.tan[e][2]) / (l.tan[e][3] - l.tan[e][2]);
        }
    }
    std::lock_guard lock(xs.mutex);
    for (Located& r : xs.ring)  // one entry per display time (a second locate of a frame: the same views)
        if (r.valid && r.time == l.time) {
            r = l;
            return;
        }
    xs.ring[xs.next] = l;
    xs.next = (xs.next + 1) % Shared::kRing;
}

void corner_dlss_submitted(XrTime displayTime) {
    if (!configured.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(xs.mutex);
    xs.submitted = std::max(xs.submitted, displayTime);
}

}  // namespace scs
