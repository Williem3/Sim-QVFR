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
#include "../../engine/fsr_upscale.h"
#include "../../i18n.h"
#include "../../log.h"
#include "../../engine/multi_view_shaders_abi.h"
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
    float4 flags;      // x: the TAA's row 8 offset added, y: the cab's box, z: the focus view on, w: jitter taken out (0
                       // none, 1 this frame's, 2 this frame's and the frame before's)
    row_major float4x4 toTracking;          // the eye's view space (x right, y up, -z forward) -> the tracking space
    row_major float4x4 trackingToPrevClip;  // the tracking space -> the frame before's clip (its pose and FOV)
    float4 head;       // the head in the tracking space
    float4 boxMin;     // the cab's box about it (x right, y up, z back)
    float4 boxMax;
    float4 jit;        // the jitter handed to DLSS in the eye's NDC (y up): this frame's xy, the frame before's zw
};
cbuffer T : register(b1) { float4 taa[14]; };  // the TAA's own constants as bound for its draw
Texture2D<float4> gbuffer : register(t0);     // the G-buffer target whose w is the view's -z (the sky: >= 0)
Texture2D<uint4> gflags : register(t1);       // the G-buffer's flags (the TAA's t15): history dropped where set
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
    float z = gbuffer.Load(int3(p, 0)).w;  // its alpha (the closest-depth pass reads t12.w: ld ... t12.wxyz)
    return z >= 0 ? 65504.0 : -z;
}
float2 juv(float2 n) { return n * float2(0.5, -0.5); }  // a jitter in NDC as a move in uv
struct Out {
    float2 motion : SV_Target0;
    float mask : SV_Target1;  // 1 where the game's TAA would drop its history
};
Out ps(float4 pos : SV_Position) {
    int2 p = int2(pos.xy);
    Out o;
    o.motion = float2(0, 0);
    uint2 fl = gflags.Load(int3(p, 0)).xy;
    o.mask = ((fl.y >> 13) & 1) ? 1.0 : 0.0;
    float2 cur = flags.w >= 1 ? juv(jit.xy) : float2(0, 0), prev = flags.w >= 2 ? juv(jit.zw) : float2(0, 0);
    if (p.x < (int)sizes.x && p.y < (int)sizes.y) {  // the eye
        float2 uv = (float2(p) + 0.5) / sizes.xy;
        float2 was;
        if (before(uv, depth_at(p), was))
            o.motion = ((was - prev) - (uv - cur)) * sizes.xy;
        return o;
    }
    int2 q = p - int2((int)sizes.x, 0);
    if (flags.z <= 0 || q.x < 0 || q.x >= (int)sizes.z || q.y >= (int)sizes.w) {
        o.mask = 0;
        return o;
    }
    float2 fu = (float2(q) + 0.5) / sizes.zw;
    float2 fn = float2(fu.x * 2 - 1, 1 - fu.y * 2);
    float2 en = float2((fn.x - remapNow.y) / remapNow.x, (fn.y - remapNow.w) / remapNow.z);
    float2 eu = float2(en.x * 0.5 + 0.5, 0.5 - en.y * 0.5);
    float2 was;
    if (!before(eu, depth_at(p), was))
        return o;
    // This frame's point without its jitter, through this frame's remap; the frame before's through its own.
    float2 un = (eu - cur) * float2(2, -2) + float2(-1, 1);
    float2 fun = float2(remapNow.x * un.x + remapNow.y, remapNow.z * un.y + remapNow.w);
    float2 wn = (was - prev) * float2(2, -2) + float2(-1, 1);
    float2 pn = float2(remapPrev.x * wn.x + remapPrev.y, remapPrev.z * wn.y + remapPrev.w);
    o.motion = ((pn - fun) * float2(0.5, -0.5)) * sizes.zw;
    return o;
}
)";

struct Ours {  // kVectorsShader's b0
    float sizes[4], remapNow[4], remapPrev[4], flags[4];
    float toTracking[16], trackingToPrevClip[16];
    float head[4], boxMin[4], boxMax[4], jit[4];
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
std::atomic<const wchar_t*> dlssWaiting{nullptr};  // corner_dlss_waiting (a static string, I18N-marked)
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

struct Stamps {  // one frame's anti-aliasing stretches on the GPU, per chain, and the eye passes to the frame's end
    ComPtr<ID3D11Query> disjoint, start[2], end[2], frameStart, frameEnd;
    // Inside a chain through DLSS (stamp_part): 0 before its depth copy, 1 after it, 2 after the vectors, 3 after DLSS;
    // and around the first eye's depth copy at its pass's end (early).
    ComPtr<ID3D11Query> part[2][4], early[2];
    bool open = false, pending = false, began[2] = {}, ended[2] = {}, dlss[2] = {};
    bool frameBegan = false, frameEnded = false, partDone[2][4] = {}, earlyDone = false;
    int mode = -1;  // what the frame ran (mode_key): its series by mode; -1 mixed, not counted by mode
    uint64_t frame = 0;
};

// The frame's mode for the GPU's series: 0 the game's anti-aliasing on both eyes, else our upscaler on both with the
// focus view drawn at this percent (100 DLAA, FSR's native AA) plus, under DLSS (`backend` 0), 1000 x the periphery's
// preset (NGX's number: K 11, F 6; 0 its default); under AMD FSR (`backend` 1) 100000 instead (FSR has no presets).
int mode_key(int dlssChains, int gameChains, double scale, int eyePreset, int backend) {
    if (gameChains == 2 && dlssChains == 0)
        return 0;
    if (dlssChains == 2 && gameChains == 0)
        return static_cast<int>(std::lround(scale * 100)) +
               (backend == 1 ? 100000 : 1000 * std::clamp(eyePreset, 0, 15));
    return -1;
}

std::string mode_label(int key) {
    if (key == 0)
        return "the game's TAA";
    if (key >= 100000) {
        const int scale = key % 1000;
        const std::string provider = simqvfr::fsr::provider_in_use();
        return "AMD FSR" + (provider.empty() ? std::string() : " (" + provider + ")") + ", focus view " +
               (scale >= 100 ? std::string("native AA") : std::string(simqvfr::dlss::focus_mode_name(scale)));
    }
    return std::string("DLSS, focus view ") + simqvfr::dlss::focus_mode_name(key % 1000) + ", periphery preset " +
           simqvfr::dlss::preset_name(key / 1000);
}

// The upscaler running the chains now, for the log: NVIDIA DLSS or AMD FSR (DlssRun::upscaler as the GPU allows).
const char* upscaler_now() { return simqvfr::dlss_upscaler_in_use() == 1 ? "AMD FSR" : "DLSS"; }

struct Render {
    bool on = false;          // the player's [dlss] on (live)
    bool hotOff = false;      // dev builds' Ctrl+Alt+L
    int jitter = 0, vectors = 0, flip = 0;
    bool cab = true, mask = true;  // the cab's box (Ctrl+Alt+X), the history mask (Ctrl+Alt+M)
    int poseLag = 0;               // the located views taken: 0 the first after the last submitted, -1 one before, +1 after
    bool keys[9] = {};
    // The jitter handed this frame and the frame before, per eye, in the eye's NDC (y up), as the projection carries it.
    double curJit[2][2] = {}, prevJit[2][2] = {};
    bool curJitOk[2] = {}, prevJitOk[2] = {};
    ComPtr<ID3D11Texture2D> maskTex;
    ComPtr<ID3D11RenderTargetView> maskRtv;
    // The one-shot capture (dev builds' Ctrl+Alt+Z): this frame's chains' inputs and outputs saved to logs\captures.
    bool captureArmed = false;
    uint64_t captureFrame = 0;
    int captures = 0;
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
    unsigned vecW = 0, vecH = 0;        // the part of them this chain draws
    unsigned vecTexW = 0, vecTexH = 0;  // their size (ensure_vectors: they only grow)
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
    // By mode over the session (mode_key): the eye passes to the frame's end, and both eyes' anti-aliasing stretches.
    std::map<int, pm::Series> modeFrame, modeAa;
    std::map<int, pm::Series> modeSteps[3];  // DLSS's steps (both eyes): depth copies, vectors, NGX's evaluation
    int eyePreset = 0;                       // the periphery's preset now (the modes' key: mode_key)
    int frameDlss = 0, frameGame = 0;  // this frame's chains each way
    // The focus view's draw scale per eye pass (DLSS super resolution: below 1 until its chain's DLSS), and the frame's.
    double drawScale[2] = {1, 1}, frameScale = 1;
    const char* frameWhy = nullptr;  // the first reason a chain of this frame was left to the game
    unsigned srSaidAt = 0;           // the focus view's drawn width last logged under super resolution
    int backendSaid = -1;            // the upscaler last logged running the chains (0 DLSS, 1 AMD FSR)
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
    if (!ps || FAILED(ps->GetPrivateData(simqvfr::mvs::kPixelIdGuid, &size, &id)) || size != sizeof(id))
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

// This frame's set, its disjoint query begun. Null: not timed (its results not read yet, or no queries).
Stamps* stamps_open() {
    Stamps& s = stamps_now();
    if (s.pending)
        return nullptr;  // its frame's results not read yet: this frame isn't timed
    if (!s.disjoint) {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t{D3D11_QUERY_TIMESTAMP, 0};
        bool ok = SUCCEEDED(detail::g.device->CreateQuery(&q, &s.disjoint)) &&
                  SUCCEEDED(detail::g.device->CreateQuery(&t, &s.frameStart)) &&
                  SUCCEEDED(detail::g.device->CreateQuery(&t, &s.frameEnd));
        for (int k = 0; k < 2 && ok; ++k) {
            ok = SUCCEEDED(detail::g.device->CreateQuery(&t, &s.start[k])) && SUCCEEDED(detail::g.device->CreateQuery(&t, &s.end[k])) &&
                 SUCCEEDED(detail::g.device->CreateQuery(&t, &s.early[k]));
            for (int i = 0; i < 4 && ok; ++i)
                ok = SUCCEEDED(detail::g.device->CreateQuery(&t, &s.part[k][i]));
        }
        if (!ok) {
            s.disjoint.Reset();
            return nullptr;
        }
    }
    if (!s.open) {
        detail::g.context->Begin(s.disjoint.Get());
        s.open = true;
        s.frame = rd.frame;
    }
    return &s;
}

void stamp_begin(int chain, bool dlss) {
    if (chain < 0 || chain > 1)
        return;
    Stamps* s = stamps_open();
    if (!s)
        return;
    detail::g.context->End(s->start[chain].Get());
    s->began[chain] = true;
    s->dlss[chain] = dlss;
}

// Chain k's DLSS work, step i (Stamps::part); `early` the first eye's depth copy at its pass's end (0 before, 1 after).
void stamp_part(int chain, int i) {
    Stamps* s = stamps_open();
    if (!s || chain < 0 || chain > 1 || i < 0 || i > 3)
        return;
    detail::g.context->End(s->part[chain][i].Get());
    s->partDone[chain][i] = true;
}

void stamp_early(int i) {
    Stamps* s = stamps_open();
    if (!s || i < 0 || i > 1)
        return;
    detail::g.context->End(s->early[i].Get());
    if (i == 1)
        s->earlyDone = true;
}

// The first eye pass's start: the frame's GPU time from here to its end (the scene, its post, DLSS or the game's TAA).
void stamp_frame_begin() {
    Stamps* s = stamps_open();
    if (!s || s->frameBegan)
        return;
    detail::g.context->End(s->frameStart.Get());
    s->frameBegan = true;
}

void stamp_end(int chain) {
    Stamps& s = stamps_now();
    if (chain < 0 || chain > 1 || !s.open || !s.began[chain] || s.ended[chain])
        return;
    detail::g.context->End(s.end[chain].Get());
    s.ended[chain] = true;
}

void stamps_frame(int mode) {
    Stamps& s = stamps_now();
    if (s.open) {
        if (s.frameBegan) {
            detail::g.context->End(s.frameEnd.Get());
            s.frameEnded = true;
        }
        s.mode = mode;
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
        UINT64 t[2][2] = {}, ft[2] = {};
        for (int k = 0; k < 2 && ready; ++k)
            if (p.began[k] && p.ended[k])
                ready = detail::g.context->GetData(p.start[k].Get(), &t[k][0], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                        detail::g.context->GetData(p.end[k].Get(), &t[k][1], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (ready && p.frameBegan && p.frameEnded)
            ready = detail::g.context->GetData(p.frameStart.Get(), &ft[0], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    detail::g.context->GetData(p.frameEnd.Get(), &ft[1], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        UINT64 pt[2][4] = {}, et[2] = {};
        const bool parts = p.partDone[0][3] && p.partDone[1][3] && p.partDone[0][0] && p.partDone[1][0];
        for (int k = 0; k < 2 && ready && parts; ++k)
            for (int i = 0; i < 4 && ready; ++i)
                ready = !p.partDone[k][i] ||
                        detail::g.context->GetData(p.part[k][i].Get(), &pt[k][i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        for (int i = 0; i < 2 && ready && p.earlyDone; ++i)
            ready = detail::g.context->GetData(p.early[i].Get(), &et[i], sizeof(UINT64), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
        if (!ready)
            continue;
        // DLSS's own work by step, both eyes summed: the depth copies, the vectors (and mask), NGX's evaluation (with
        // the engine's own copies around it).
        if (!dj.Disjoint && dj.Frequency && p.mode > 0 && parts) {
            double step[3] = {};
            bool whole = true;
            for (int k = 0; k < 2; ++k) {
                for (int i = 0; i < 4; ++i)
                    whole = whole && p.partDone[k][i];
                if (!whole)
                    break;
                step[0] += static_cast<double>(pt[k][1] - pt[k][0]);
                step[1] += static_cast<double>(pt[k][2] - pt[k][1]);
                step[2] += static_cast<double>(pt[k][3] - pt[k][2]);
            }
            if (p.earlyDone && et[1] >= et[0])
                step[0] += static_cast<double>(et[1] - et[0]);
            if (whole)
                for (int i = 0; i < 3; ++i)
                    rd.modeSteps[i][p.mode].add(step[i] * 1000.0 / dj.Frequency);
        }
        const auto ms = [&](UINT64 a, UINT64 b) { return static_cast<double>(b - a) * 1000.0 / dj.Frequency; };
        if (!dj.Disjoint && dj.Frequency) {
            double aa = 0;
            int timed = 0;
            for (int k = 0; k < 2; ++k)
                if (p.began[k] && p.ended[k] && t[k][1] >= t[k][0]) {
                    (p.dlss[k] ? rd.aaDlss[k] : rd.aaGame[k]).add(ms(t[k][0], t[k][1]));
                    aa += ms(t[k][0], t[k][1]);
                    ++timed;
                }
            if (p.mode >= 0 && timed == 2)
                rd.modeAa[p.mode].add(aa);
            if (p.mode >= 0 && p.frameBegan && p.frameEnded && ft[1] >= ft[0])
                rd.modeFrame[p.mode].add(ms(ft[0], ft[1]));
        }
        p.pending = false;
        p.began[0] = p.began[1] = p.ended[0] = p.ended[1] = false;
        p.frameBegan = p.frameEnded = p.earlyDone = false;
        for (auto& chain : p.partDone)
            for (bool& done : chain)
                done = false;
        p.mode = -1;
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
    rd.curJit[eye][0] = nx;
    rd.curJit[eye][1] = ny;
    rd.curJitOk[eye] = true;
    const double fx = rd.flip & 1 ? -1 : 1, fy = rd.flip & 2 ? -1 : 1;
    eyePx[0] = fx * nx * cw / 2;
    eyePx[1] = -fy * ny * ch / 2;
    focusPx[0] = fx * dc::focus_jitter_px(nx, remap[0], fw, false);  // fw x fh: the focus view as drawn
    focusPx[1] = fy * dc::focus_jitter_px(ny, remap[2], fh, true);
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

// ---- The one-shot capture (dev builds' Ctrl+Alt+Z) ----

unsigned bytes_per_texel(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return 8;
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM: return 4;
        case DXGI_FORMAT_R8_UNORM: return 1;
        default: return 0;
    }
}

std::wstring capture_path(int chain, const char* name, const wchar_t* ext) {
    wchar_t file[160];
    swprintf_s(file, L"\\scs-dlss-f%llu-c%d-%hs.%ls", static_cast<unsigned long long>(rd.captureFrame), chain, name, ext);
    return simqvfr::captures_directory() + file;
}

// `box` of `res` saved raw (rows packed, its format's texels) beside a line in the log. Waits for the GPU (a one-shot).
void save_texture(int chain, const char* name, ID3D11Resource* res, const D3D11_BOX& box) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    if (!res)
        return;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return;
    D3D11_TEXTURE2D_DESC d;
    static_cast<ID3D11Texture2D*>(res)->GetDesc(&d);
    const unsigned bpp = bytes_per_texel(d.Format);
    const UINT w = std::min(box.right, d.Width) - std::min(box.left, d.Width), h = std::min(box.bottom, d.Height) - std::min(box.top, d.Height);
    if (!bpp || !w || !h || d.SampleDesc.Count != 1) {
        simqvfr::logf("scs dlss: capture: %s not saved (format %d, %ux%u)", name, static_cast<int>(d.Format), w, h);
        return;
    }
    D3D11_TEXTURE2D_DESC s{};
    s.Width = w;
    s.Height = h;
    s.MipLevels = s.ArraySize = 1;
    s.Format = d.Format;
    s.SampleDesc.Count = 1;
    s.Usage = D3D11_USAGE_STAGING;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(detail::g.device->CreateTexture2D(&s, nullptr, &staging)))
        return;
    const D3D11_BOX b{box.left, box.top, 0, box.left + w, box.top + h, 1};
    detail::g.context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, res, 0, &b);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(detail::g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    const std::wstring path = capture_path(chain, name, L"raw");
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") == 0 && file) {
        for (UINT y = 0; y < h; ++y)
            fwrite(static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, bpp, w, file);
        fclose(file);
    }
    detail::g.context->Unmap(staging.Get(), 0);
    simqvfr::logf("scs dlss: capture: %s %ux%u format %d (%u bytes a texel) from %u,%u -> %ls", name, w, h,
                  static_cast<int>(d.Format), bpp, box.left, box.top, path.c_str());
}

void save_buffer(int chain, const char* name, ID3D11Buffer* buf, UINT bytes) {
    if (!buf)
        return;
    const D3D11_BUFFER_DESC sd = {bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> staging;
    if (FAILED(detail::g.device->CreateBuffer(&sd, nullptr, &staging)))
        return;
    const D3D11_BOX b{0, 0, 0, bytes, 1, 1};
    detail::g.context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, buf, 0, &b);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(detail::g.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return;
    const std::wstring path = capture_path(chain, name, L"raw");
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"wb") == 0 && file) {
        fwrite(m.pData, 1, bytes, file);
        fclose(file);
    }
    detail::g.context->Unmap(staging.Get(), 0);
}

// What the capture's files are: sizes, the jitter and the settings, the located views.
void save_json(int chain, int eye, bool dlss, unsigned cw, unsigned ch, unsigned fw, unsigned fh, bool focus,
               const simqvfr::DlssPass& pass) {
    const std::wstring path = capture_path(chain, "info", L"json");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") != 0 || !f)
        return;
    const auto pose = [&](const char* key, const Located& l, int e) {
        std::fprintf(f, "  \"%s\": {\"time\": %lld, \"position\": [%.6f, %.6f, %.6f], \"orientation\": [%.7f, %.7f, %.7f, %.7f], "
                        "\"tan\": [%.6f, %.6f, %.6f, %.6f]},\n",
                     key, static_cast<long long>(l.time), l.pose[e].position.x, l.pose[e].position.y, l.pose[e].position.z,
                     l.pose[e].orientation.x, l.pose[e].orientation.y, l.pose[e].orientation.z, l.pose[e].orientation.w,
                     l.tan[e][0], l.tan[e][1], l.tan[e][2], l.tan[e][3]);
    };
    std::fprintf(f, "{\n  \"frame\": %llu, \"chain\": %d, \"eye\": %d, \"dlss\": %s,\n",
                 static_cast<unsigned long long>(rd.captureFrame), chain, eye, dlss ? "true" : "false");
    std::fprintf(f, "  \"corner\": [%u, %u], \"focus\": %s, \"focusRect\": [%u, 0, %u, %u],\n", cw, ch, focus ? "true" : "false",
                 cw, fw, fh);
    std::fprintf(f, "  \"remapNow\": [%.7f, %.7f, %.7f, %.7f], \"remapPrev\": [%.7f, %.7f, %.7f, %.7f],\n",
                 rd.remapNow[eye][0], rd.remapNow[eye][1], rd.remapNow[eye][2], rd.remapNow[eye][3], rd.remapPrev[eye][0],
                 rd.remapPrev[eye][1], rd.remapPrev[eye][2], rd.remapPrev[eye][3]);
    std::fprintf(f, "  \"jitterNdc\": [%.8f, %.8f], \"jitterNdcBefore\": [%.8f, %.8f], \"jitterGiven\": %s,\n",
                 rd.curJitOk[eye] ? rd.curJit[eye][0] : 0.0, rd.curJitOk[eye] ? rd.curJit[eye][1] : 0.0,
                 rd.prevJitOk[eye] ? rd.prevJit[eye][0] : 0.0, rd.prevJitOk[eye] ? rd.prevJit[eye][1] : 0.0,
                 pass.jitterGiven ? "true" : "false");
    std::fprintf(f, "  \"eyeJitterPx\": [%.5f, %.5f], \"focusJitterPx\": [%.5f, %.5f],\n", pass.eyeJitter[0], pass.eyeJitter[1],
                 pass.focusJitter[0], pass.focusJitter[1]);
    std::fprintf(f, "  \"vectorsMode\": %d, \"flip\": %d, \"cab\": %s, \"mask\": %s, \"poseLag\": %d, \"jitterSource\": %d,\n",
                 rd.vectors, rd.flip, rd.cab ? "true" : "false", rd.mask ? "true" : "false", rd.poseLag, rd.jitter);
    std::fprintf(f, "  \"cabBox\": [%.2f, %.2f, %.2f, %.2f, %.2f, %.2f],\n", cfg.cabBox[0], cfg.cabBox[1], cfg.cabBox[2],
                 cfg.cabBox[3], cfg.cabBox[4], cfg.cabBox[5]);
    pose("located", rd.loc, eye);
    pose("locatedBefore", rd.prevLoc, eye);
    std::fprintf(f, "  \"files\": \"colour_in, colour_out (RGBA16F, the scene's corner and focus region: the TAA's compressed "
                    "0..1 image), depth (R32G8X24: float depth + stencil, reversed), vectors (RG16F, render pixels to the frame "
                    "before), mask (R8), taa_rows (14 float4: the TAA's constants), taa_out (the game's TAA output, DLSS off)\"\n}\n");
    std::fclose(f);
    simqvfr::logf("scs dlss: capture: chain %d (the %s eye), DLSS %s -> %ls", chain, eye ? "right" : "left", dlss ? "on" : "off",
                  path.c_str());
}

// ---- The chain ----

// Why a chain was left to the game: counted, each reason logged the first time (and in the summaries).
void note_why(const char* why) {
    if (!why)
        return;
    if (!rd.frameWhy)
        rd.frameWhy = why;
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

// The vectors' and the mask's textures hold at least w x h; vecW x vecH, the part this chain draws, is set either way.
// Made again only to grow: under super resolution the two chains can differ (one eye's focus view drawn small, the
// other's at its size while its jitter isn't locked), which made them again twice a frame (the ATS FSR run of
// 2026-12-01: 1526 times in 35 s).
void ensure_vectors(unsigned w, unsigned h) {
    if (rd.vec && w <= rd.vecTexW && h <= rd.vecTexH) {
        rd.vecW = w;
        rd.vecH = h;
        return;
    }
    w = std::max(w, rd.vec ? rd.vecTexW : 0u);
    h = std::max(h, rd.vec ? rd.vecTexH : 0u);
    rd.vec.Reset();
    rd.vecRtv.Reset();
    rd.maskTex.Reset();
    rd.maskRtv.Reset();
    if (!simqvfr::make_texture2d(detail::g.device.Get(), rd.vec, w, h, DXGI_FORMAT_R16G16_FLOAT,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(detail::g.device->CreateRenderTargetView(rd.vec.Get(), nullptr, &rd.vecRtv)) ||
        !simqvfr::make_texture2d(detail::g.device.Get(), rd.maskTex, w, h, DXGI_FORMAT_R8_UNORM,
                                 D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) ||
        FAILED(detail::g.device->CreateRenderTargetView(rd.maskTex.Get(), nullptr, &rd.maskRtv))) {
        rd.vec.Reset();
        rd.vecRtv.Reset();
        rd.maskTex.Reset();
        rd.maskRtv.Reset();
        return;
    }
    rd.vecW = rd.vecTexW = w;
    rd.vecH = rd.vecTexH = h;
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
    o.flags[1] = rd.cab ? 1.0f : 0.0f;
    o.flags[2] = focus ? 1.0f : 0.0f;
    o.flags[3] = rd.vectors == 2 ? 1.0f : rd.vectors == 3 ? 2.0f : 0.0f;
    for (int a = 0; a < 2; ++a) {
        o.jit[a] = rd.curJitOk[eye] ? static_cast<float>(rd.curJit[eye][a]) : 0.0f;
        o.jit[2 + a] = rd.prevJitOk[eye] ? static_cast<float>(rd.prevJit[eye][a]) : 0.0f;
    }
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
    if (rd.vectors == 5) {
        const float zero[4] = {};
        g.context->ClearRenderTargetView(rd.vecRtv.Get(), zero);
        g.context->ClearRenderTargetView(rd.maskRtv.Get(), zero);
        return true;
    }
    ID3D11ShaderResourceView* flagsSrv = nullptr;  // the TAA's t15: the G-buffer's flags
    g.context->PSGetShaderResources(15, 1, &flagsSrv);
    d3s::Spec spec;
    spec.parts = d3s::kAll;
    spec.psCb = {0, 2};
    spec.psSrv = {0, 2};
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
    ID3D11RenderTargetView* rtvs[2] = {rd.vecRtv.Get(), rd.maskRtv.Get()};
    g.context->OMSetRenderTargets(2, rtvs, nullptr);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(rd.vecW), static_cast<float>(rd.vecH), 0, 1};
    g.context->RSSetViewports(1, &vp);
    g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.context->VSSetShader(rd.vs.Get(), nullptr, 0);
    g.context->PSSetShader(rd.ps.Get(), nullptr, 0);
    ID3D11Buffer* cbs[2] = {rd.ours.Get(), rd.taaRows.Get()};
    g.context->PSSetConstantBuffers(0, 2, cbs);
    ID3D11ShaderResourceView* srvs[2] = {rd.gbufferDepth[k].Get(), flagsSrv};
    g.context->PSSetShaderResources(0, 2, srvs);
    g.context->Draw(3, 0);
    if (flagsSrv)
        flagsSrv->Release();
    return true;
}

// False: not done (the game's TAA runs instead, on the scene as copied).
// The focus region as chain k's pass drew it (smaller under super resolution) and its full size.
void focus_sizes(int k, unsigned& rw, unsigned& rh, unsigned& fw, unsigned& fh) {
    detail::State& g = detail::g;
    rw = rh = fw = fh = 0;
    if (!detail::focus_on())
        return;
    const float now = g.focusDrawScale;
    g.focusDrawScale = static_cast<float>(rd.drawScale[k & 1]);
    const D3D11_RECT drawn = detail::focus_rect();
    g.focusDrawScale = 1;
    const D3D11_RECT full = detail::focus_rect();
    g.focusDrawScale = now;
    rw = static_cast<unsigned>(drawn.right - drawn.left);
    rh = static_cast<unsigned>(drawn.bottom);
    fw = static_cast<unsigned>(full.right - full.left);
    fh = static_cast<unsigned>(full.bottom);
}

// A focus region chain k's pass drew smaller, left to the game: stretched to its full size in `scene` (soft, in place),
// so the game's own anti-aliasing and everything after it read the full region.
void stretch_left(int k, ID3D11Resource* scene) {
    if (rd.drawScale[k & 1] >= 1 || !scene)
        return;
    unsigned rw, rh, fw, fh;
    focus_sizes(k, rw, rh, fw, fh);
    if (rw && rh && (rw < fw || rh < fh)) {
        simqvfr::dlss_stretch_focus(detail::g.context.Get(), scene, corner_w(), rw, rh, fw, fh);
        mark_written(scene);
    }
    rd.drawScale[k & 1] = 1;
    detail::g.focusDrawScale = 1;
    detail::g.viewsDual = false;
}

bool run_dlss(int k, ID3D11Resource* scene) {
    detail::State& g = detail::g;
    const int eye = g.passEye[k] & 1;
    const unsigned cw = corner_w(), ch = corner_h();
    const bool focus = detail::focus_on();
    // The focus view's full size, and what its pass drew (smaller: DLSS super resolution upscales it in place).
    unsigned rw, rh, fw, fh;
    focus_sizes(k, rw, rh, fw, fh);
    // The eye's depth: the first eye's copied at its pass's end; the second's is still the game's target now.
    stamp_part(k, 0);
    if (rd.depthHolds != k) {
        if (k == 0 || !depth_copy_of(rd.passDepth[k].Get()))  // the first eye's is gone from the game's target by now
            return false;
        rd.depthHolds = k;
    }
    if (!rd.depthDsv)
        return false;
    stamp_part(k, 1);
    simqvfr::DlssPass pass;
    // The jitter first: the vectors' modes that take it out need it.
    pass.jitterGiven = jitter_for(eye, pass.eyeJitter, pass.focusJitter, rd.remapNow[eye], cw, ch, rw, rh);
    const bool ownVectors = rd.vectors == 4;
    if (!ownVectors && !draw_vectors(k, eye, cw, ch, rw, rh, focus))  // the vectors as drawn (render pixels)
        return false;
    stamp_part(k, 2);
    pass.eye = eye;
    pass.eyeWidth = cw;
    pass.eyeHeight = ch;
    pass.focus = focus;
    pass.focusWidth = fw;
    pass.focusHeight = fh;
    if (focus && (rw < fw || rh < fh)) {
        pass.focusRenderWidth = rw;
        pass.focusRenderHeight = rh;
    }
    std::memcpy(pass.remap, rd.remapNow[eye], sizeof(pass.remap));
    pass.vectorsScene = ownVectors ? nullptr : rd.vec.Get();
    pass.biasMaskScene = rd.mask && !ownVectors ? rd.maskTex.Get() : nullptr;
    if (!pass.jitterGiven) {  // none to hand: DLSS told there was none (it then only smooths over time)
        pass.jitterGiven = true;
        pass.eyeJitter[0] = pass.eyeJitter[1] = pass.focusJitter[0] = pass.focusJitter[1] = 0;
    }
    const bool capture = rd.captureArmed && rd.captureFrame == rd.frame;
    const D3D11_BOX box{0, 0, 0, cw + (focus ? fw : 0), std::max(ch, focus ? fh : 0u), 1};
    if (capture) {
        save_texture(k, "colour_in", scene, box);
        save_texture(k, "depth", rd.depthCopy.Get(), box);
        if (!ownVectors) {
            save_texture(k, "vectors", rd.vec.Get(), D3D11_BOX{0, 0, 0, rd.vecW, rd.vecH, 1});
            save_texture(k, "mask", rd.maskTex.Get(), D3D11_BOX{0, 0, 0, rd.vecW, rd.vecH, 1});
        }
        save_buffer(k, "taa_rows", rd.taaRows.Get(), 224);
    }
    simqvfr::dlss_after_resolve(g.context.Get(), scene, rd.depthDsv.Get(), pass);
    stamp_part(k, 3);
    if (capture) {
        save_texture(k, "colour_out", scene, box);
        save_json(k, eye, true, cw, ch, fw, fh, focus, pass);
    }
    mark_written(scene);
    ++rd.chainsDlss;
    if (!rd.firstRunSaid) {
        rd.firstRunSaid = true;
        simqvfr::logf("scs dlss: frame %llu: %s RUNNING: the %s eye's chain through it (corner %ux%u%s)",
                      static_cast<unsigned long long>(rd.frame), upscaler_now(), eye ? "right" : "left", cw, ch,
                      focus ? ", focus view beside" : "");
    }
    // Each new upscaler (a live switch between DLSS and FSR), once.
    if (const int backend = simqvfr::dlss_upscaler_in_use(); backend != rd.backendSaid) {
        if (rd.backendSaid >= 0)
            simqvfr::logf("scs dlss: frame %llu: the chains now through %s", static_cast<unsigned long long>(rd.frame),
                          upscaler_now());
        rd.backendSaid = backend;
        rd.srSaidAt = 0;
    }
    if (focus && rw && (rw < fw || rh < fh) && rd.srSaidAt != rw) {  // each new size of super resolution, once
        rd.srSaidAt = rw;
        simqvfr::logf("scs dlss: frame %llu: the focus view drawn at %ux%u, upscaled to %ux%u by %s (%s)",
                      static_cast<unsigned long long>(rd.frame), rw, rh, fw, fh, upscaler_now(),
                      simqvfr::dlss::focus_mode_name(static_cast<int>(std::lround(rd.drawScale[k & 1] * 100))));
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
    switch (v) {
        case 0: return "0: the TAA's reprojection as it does it (its row 8 offset added)";
        case 1: return "1: the TAA's without its row 8 offset";
        case 2: return "2: the TAA's without its offset, this frame's jitter taken out";
        case 3: return "3: the TAA's without its offset, this and the frame before's jitter taken out";
        case 4: return "4: the engine's own (OpenXR's poses: the world wrong while driving)";
        default: return "5: zero";
    }
}

void summary() {
    // The GPU by mode over the session (the A/B's numbers): the eye passes to the frame's end, and both eyes' anti-aliasing
    // stretches (DLSS with its vectors and depth copy, or the game's SMAA and TAA), each a frame's sum.
    // One line a mode (the log's lines hold 1.5 KB).
    for (const auto& [key, s] : rd.modeFrame) {
        const auto aa = rd.modeAa.find(key);
        std::string steps;
        static const char* const kSteps[3] = {"depth copies", "vectors", "the upscaler's evaluation"};
        for (int i = 0; i < 3; ++i)
            if (const auto st = rd.modeSteps[i].find(key); st != rd.modeSteps[i].end()) {
                char part[96];
                std::snprintf(part, sizeof(part), "%s %s %.3f ms", steps.empty() ? "; of it" : ",", kSteps[i], st->second.mean());
                steps += part;
            }
        simqvfr::logf("scs dlss: frame %llu: GPU by mode, this session: %s: the eye passes to the frame's end %s; both eyes' "
                      "anti-aliasing %s%s",
                      static_cast<unsigned long long>(rd.frame), mode_label(key).c_str(), s.line("ms").c_str(),
                      aa != rd.modeAa.end() ? aa->second.line("ms").c_str() : "no samples", steps.c_str());
    }
    std::string whys;
    for (const auto& [why, n] : rd.whys)
        whys += " " + why + ": " + std::to_string(n) + ";";
    if constexpr (!simqvfr::kDevBuild) {  // a release: the counts and the reasons alone
        simqvfr::logf("scs dlss: frame %llu: chains through DLSS %llu, left to the game %llu%s%s",
                      static_cast<unsigned long long>(rd.frame), static_cast<unsigned long long>(rd.chainsDlss),
                      static_cast<unsigned long long>(rd.chainsGame), whys.empty() ? "" : "; by reason:", whys.c_str());
    } else {  // dev builds: the jitter, the vectors and each chain's stretch too
        char eyes[600];
        std::snprintf(eyes, sizeof(eyes),
                      "the anti-aliasing stretch on the GPU: chain A with DLSS %s, the game's %s; chain B with DLSS %s, "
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
        if (!whys.empty())
            simqvfr::logf("scs dlss: frame %llu: chains left to the game, by reason:%s", static_cast<unsigned long long>(rd.frame),
                          whys.c_str());
    }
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
        stamp_early(0);
        const bool copied = depth_copy_of(rd.passDepth[0].Get());
        stamp_early(1);
        if (copied)
            rd.depthHolds = 0;
    }
    if (after == 0 || after == 1) {
        if (after == 0)
            stamp_frame_begin();
        // DLSS super resolution: this pass draws its focus view smaller, upscaled at its chain's DLSS (the engine's scale:
        // 1 until DLSS has run and while it can't upscale). Only where its chain should go through DLSS; one left to the
        // game after all is stretched back (stretch_left).
        const bool likely = rd.on && !rd.hotOff && simqvfr::dlss_wanted() && rd.taaLastFrame && focus_on() && g.active &&
                            !g.stock && !g.scaleMismatch && (rd.jitter != 0 || rd.jt[g.passEye[after] & 1].locked());
        rd.drawScale[after] = likely ? std::clamp(simqvfr::dlss_focus_scale(), 0.33, 1.0) : 1.0;
        if (g.focusDrawScale != static_cast<float>(rd.drawScale[after])) {
            g.focusDrawScale = static_cast<float>(rd.drawScale[after]);
            g.viewsDual = false;  // the focus viewport at the drawn size from the next scene draw
        }
        rd.drawInPass = 0;
        rd.tracked = false;
        rd.passDepth[after].Reset();
        if (dsv) {
            ComPtr<ID3D11Resource> r;
            dsv->GetResource(&r);
            r.As(&rd.passDepth[after]);
        }
        if (after == 0) {  // the views this frame was drawn with: the first located after the last submitted frame
            // (Ctrl+Alt+P: one before or after it: which the game drew with is the run's question.)
            std::lock_guard lock(xs.mutex);
            const Located* sorted[Shared::kRing];
            int located = 0;
            for (const Located& l : xs.ring)
                if (l.valid)
                    sorted[located++] = &l;
            std::sort(sorted, sorted + located, [](const Located* a, const Located* b) { return a->time < b->time; });
            int at = located - 1;  // the newest, where none is after the last submitted
            for (int i = 0; i < located; ++i)
                if (sorted[i]->time > xs.submitted) {
                    at = i;
                    break;
                }
            if (located > 0)
                rd.loc = *sorted[std::clamp(at + rd.poseLag, 0, located - 1)];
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
            // This chain's focus region as its pass drew it (the other eye's pass may have come between).
            if (g.focusDrawScale != static_cast<float>(rd.drawScale[k])) {
                g.focusDrawScale = static_cast<float>(rd.drawScale[k]);
                g.viewsDual = false;
            }
            if (!rd.active[k]) {
                ++rd.chainsGame;
                ++rd.frameGame;
                note_why(why);
                if (rd.drawScale[k] < 1) {  // drawn smaller for DLSS: the scene the copy in reads stretched back first
                    ID3D11ShaderResourceView* views[8] = {};
                    g.context->PSGetShaderResources(0, 8, views);
                    ID3D11Resource* scene = nullptr;
                    for (ID3D11ShaderResourceView* v : views) {
                        unsigned w = 0, h = 0;
                        size_of(v, w, h);
                        if (!scene && v && w == g.eyeW && h == g.eyeH)
                            scene = resource_of(v);
                    }
                    stretch_left(k, scene);
                    rd.drawScale[k] = 1;
                    g.focusDrawScale = 1;
                    for (ID3D11ShaderResourceView* v : views)
                        if (v)
                            v->Release();
                }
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
            if (simqvfr::kDevBuild && k == 0 && !rd.probePending && rd.frame >= rd.nextProbe) {  // the texel check (dev builds)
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
            if (k < 2 && !rd.active[k] && rd.captureArmed && rd.captureFrame == rd.frame) {  // the game's TAA: its input
                ID3D11ShaderResourceView* v = nullptr;
                g.context->PSGetShaderResources(1, 1, &v);
                const D3D11_RECT fr = focus_rect();
                const D3D11_BOX box{0, 0, 0, corner_w() + (focus_on() ? static_cast<UINT>(fr.right - fr.left) : 0),
                                    std::max<UINT>(corner_h(), focus_on() ? static_cast<UINT>(fr.bottom) : 0), 1};
                save_texture(k, "colour_in", resource_of(v), box);
                if (v)
                    v->Release();
            }
            if (k < 2 && !rd.active[k] && rd.drawScale[k] < 1) {  // left to the game after its copy in: stretched back
                ID3D11ShaderResourceView* v = nullptr;
                g.context->PSGetShaderResources(1, 1, &v);
                stretch_left(k, resource_of(v));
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
            if (!done)  // a focus region drawn smaller: stretched for the game's TAA
                stretch_left(k, scene);
            // From here on the focus region is its full size (DLSS upscaled it, or it was stretched).
            if (done)
                rd.frameScale = rd.drawScale[k];
            rd.drawScale[k] = 1;
            if (g.focusDrawScale != 1) {
                g.focusDrawScale = 1;
                g.viewsDual = false;
            }
            if (done) {
                ++rd.frameDlss;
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
            if (!done) {  // the game's TAA runs on the copied scene
                rd.active[k] = false;
                ++rd.frameGame;
            }
            return done;
        }
        case dc::Role::copyBack: {
            const int k = rd.backs++;
            if (k > 1)
                return false;
            rd.endPending = true;
            rd.endChain = k;
            if (!rd.active[k] && rd.captureArmed && rd.captureFrame == rd.frame) {  // the game's TAA's output
                ID3D11ShaderResourceView* v = nullptr;
                g.context->PSGetShaderResources(1, 1, &v);
                const D3D11_RECT fr = focus_rect();
                const D3D11_BOX box{0, 0, 0, corner_w() + (focus_on() ? static_cast<UINT>(fr.right - fr.left) : 0),
                                    std::max<UINT>(corner_h(), focus_on() ? static_cast<UINT>(fr.bottom) : 0), 1};
                save_texture(k, "taa_out", resource_of(v), box);
                if (v)
                    v->Release();
                simqvfr::DlssPass none;
                save_json(k, g.passEye[k] & 1, false, corner_w(), corner_h(), static_cast<unsigned>(fr.right - fr.left),
                          static_cast<unsigned>(fr.bottom), focus_on(), none);
            }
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
    stamps_frame(mode_key(rd.frameDlss, rd.frameGame, rd.frameScale, rd.eyePreset, simqvfr::dlss_upscaler_in_use()));
    // Why DLSS isn't running, for the headset menu: the game's TAA missing, or a reason of this frame's.
    {
        const wchar_t* waiting = nullptr;
        if (rd.on && !rd.hotOff && rd.frameDlss == 0 && f.passes >= 2) {
            if (rd.taas == 0)
                waiting = I18N(L"DLSS waits for the game's anti-aliasing: set it to TAA in the game's graphics options");
            else if (rd.frameWhy && std::strcmp(rd.frameWhy, "the game's jitter not locked") == 0)
                waiting = I18N(L"DLSS is starting: following the game's TAA");
            else if (rd.frameWhy && std::strcmp(rd.frameWhy, "off") != 0 && std::strcmp(rd.frameWhy, "not a cornered frame") != 0)
                waiting = I18N(L"DLSS isn't running now: the game's own anti-aliasing shows (the log says why)");
        }
        dlssWaiting.store(waiting, std::memory_order_relaxed);
    }
    rd.frameDlss = rd.frameGame = 0;
    rd.frameScale = 1;
    rd.frameWhy = nullptr;
    if (g.focusDrawScale != 1) {  // the composition and the next frame's first draws see the full region
        g.focusDrawScale = 1;
        g.viewsDual = false;
    }
    rd.drawScale[0] = rd.drawScale[1] = 1;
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
    if (rd.captureArmed && rd.captureFrame == rd.frame)  // its frame is through: the capture's done
        rd.captureArmed = false;
    for (int e = 0; e < 2; ++e) {  // the jitter handed: the frame before's for the next frame's vectors
        rd.prevJit[e][0] = rd.curJit[e][0];
        rd.prevJit[e][1] = rd.curJit[e][1];
        rd.prevJitOk[e] = rd.curJitOk[e];
        rd.curJitOk[e] = false;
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
            rd.eyePreset = xs.live.eyePreset;
            simqvfr::dlss_live(xs.live);
        }
    }
    if constexpr (simqvfr::kDevBuild) {  // the run's A/Bs
        if (hotkey(0, 'L')) {
            rd.hotOff = !rd.hotOff;
            simqvfr::logf("scs dlss: Ctrl+Alt+L: frame %llu: DLSS %s", static_cast<unsigned long long>(rd.frame),
                          rd.hotOff ? "OFF (the game's anti-aliasing)" : "on");
        }
        if (hotkey(1, 'U')) {
            rd.jitter = (rd.jitter + 1) % 3;
            simqvfr::logf("scs dlss: Ctrl+Alt+U: frame %llu: the jitter handed to DLSS: %s",
                          static_cast<unsigned long long>(rd.frame), jitter_name(rd.jitter));
        }
        if (hotkey(2, 'Y')) {
            rd.vectors = (rd.vectors + 1) % 6;
            simqvfr::logf("scs dlss: Ctrl+Alt+Y: frame %llu: the vectors: %s", static_cast<unsigned long long>(rd.frame),
                          vectors_name(rd.vectors));
        }
        if (hotkey(4, 'X')) {
            rd.cab = !rd.cab;
            simqvfr::logf("scs dlss: Ctrl+Alt+X: frame %llu: the cab's box %s", static_cast<unsigned long long>(rd.frame),
                          rd.cab ? "ON (the head's motion alone inside it)" : "OFF (the TAA's reprojection everywhere)");
        }
        if (hotkey(5, 'M')) {
            rd.mask = !rd.mask;
            simqvfr::logf("scs dlss: Ctrl+Alt+M: frame %llu: the history mask %s", static_cast<unsigned long long>(rd.frame),
                          rd.mask ? "ON (DLSS leans on the current image where the game's TAA drops its history)" : "OFF");
        }
        if (hotkey(6, 'P')) {
            rd.poseLag = rd.poseLag == 0 ? -1 : rd.poseLag == -1 ? 1 : 0;
            simqvfr::logf("scs dlss: Ctrl+Alt+P: frame %llu: the located views taken: %s",
                          static_cast<unsigned long long>(rd.frame),
                          rd.poseLag == 0 ? "the first after the last submitted frame" : rd.poseLag < 0 ? "one before that" : "one after that");
        }
        if (hotkey(7, 'Z')) {
            rd.captureArmed = true;
            rd.captureFrame = rd.frame;
            ++rd.captures;
            simqvfr::logf("scs dlss: Ctrl+Alt+Z: frame %llu: capturing this frame's chains (DLSS %s, vectors %s)",
                          static_cast<unsigned long long>(rd.frame), rd.hotOff ? "off" : "on", vectors_name(rd.vectors));
        }
        if (hotkey(3, 'O')) {
            rd.flip = (rd.flip + 1) % 4;
            simqvfr::logf("scs dlss: Ctrl+Alt+O: frame %llu: the jitter handed to DLSS negated on %s",
                          static_cast<unsigned long long>(rd.frame),
                          rd.flip == 0 ? "neither axis" : rd.flip == 1 ? "x" : rd.flip == 2 ? "y" : "both axes");
        }
    }
    if (rd.frame % (simqvfr::kDevBuild ? 900 : 2700) == 0)  // a release: every ~30 s at 90 Hz
        summary();
}

void dlss_release() {
    if (!configured.load(std::memory_order_acquire))
        return;
    if (rd.frame)
        summary();
    rd.modeFrame.clear();
    rd.modeAa.clear();
    for (auto& m : rd.modeSteps)
        m.clear();
    rd.drawScale[0] = rd.drawScale[1] = rd.frameScale = 1;
    rd.backendSaid = -1;
    g.focusDrawScale = 1;
    dlssWaiting.store(nullptr, std::memory_order_relaxed);
    simqvfr::dlss_shutdown();  // its features and NGX belong to the session's device
    for (Track& t : rd.tracks)
        t = Track{};
    for (Stamps& s : rd.stamps)
        s = Stamps{};
    rd.stampAt = 0;
    rd.vec.Reset();
    rd.vecRtv.Reset();
    rd.maskTex.Reset();
    rd.maskRtv.Reset();
    rd.vecW = rd.vecH = rd.vecTexW = rd.vecTexH = 0;
    rd.captureArmed = false;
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
    rd.cab = c.cab;
    rd.flip = c.flip;
    rd.eyePreset = c.run.eyePreset;
    ourJitterNow.store(c.ourJitter || c.jitter == 1, std::memory_order_relaxed);
    simqvfr::DlssRun run = c.run;
    run.jitter = c.ourJitter || c.jitter == 1;  // the engine moves the FOV only for ours
    run.flipX = run.flipY = false;               // flipped here (CornerDlss::flip, live)
    run.car = false;                             // the cab is ours (the vectors' shader)
    // run.focusScale: the player's (DLAA, or super resolution: the corner draws the focus view smaller, focus_sizes)
    run.textureSharpening = 0;                   // the pixel shaders' twins are LMU's
    run.depthReversed = true;                    // the game's depth: 1 near, 0 far
    run.fsrWhereNoDlss = true;
    run.ldrInput = true;                         // the TAA's compressed image (0..1): no HDR flag, no auto exposure
    run.lightGlow = 0;                           // (an HDR exposure scale: not for that image)
    simqvfr::dlss_set_matrices(&engine_matrices);
    simqvfr::dlss_start(run);
    configured.store(true, std::memory_order_release);
    simqvfr::logf("scs dlss: %s at launch, the upscaler asked for: %s; in the game's anti-aliasing chain (SMAA and TAA "
                  "skipped, the upscaler on the corner and the focus view, the focus view %s); jitter %s%s, vectors %s, "
                  "flip %d, the cab's box %s (%.1f %.1f %.1f %.1f %.1f %.1f m)%s",
                  rd.on ? "ON" : "off",
                  run.upscaler == 1 ? "AMD FSR" : "NVIDIA DLSS (AMD FSR where DLSS can't run)",
                  run.upscaler == 1 && run.focusScale >= 100 ? "native AA" : simqvfr::dlss::focus_mode_name(run.focusScale),
                  jitter_name(c.jitter),
                  c.ourJitter ? " (and ours through the located FOV)" : "",
                  vectors_name(c.vectors), c.flip, c.cab ? "on" : "off", c.cabBox[0], c.cabBox[1], c.cabBox[2], c.cabBox[3],
                  c.cabBox[4], c.cabBox[5],
                  simqvfr::kDevBuild ? "; Ctrl+Alt+L DLSS off/on, U the jitter, Y the vectors, O the jitter's signs, X the cab's box, M the history "
                                     "mask, P the located views, Z a capture" : "");
}

void corner_dlss_live(bool on, int eyePreset, int focusPreset, int upscaler, int focusScale, int fsrProvider) {
    if (!configured.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(xs.mutex);
    simqvfr::DlssLive l;
    l.on = on;
    l.focusScale = focusScale;
    l.preset = focusPreset;
    l.eyePreset = eyePreset;
    l.textureSharpening = 0;
    l.upscaler = upscaler;
    l.fsrProvider = fsrProvider;
    l.lightGlow = 0;  // (the image DLSS takes is in 0..1: no exposure scale)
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

const wchar_t* corner_dlss_waiting() { return dlssWaiting.load(std::memory_order_relaxed); }

void corner_dlss_submitted(XrTime displayTime) {
    if (!configured.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(xs.mutex);
    xs.submitted = std::max(xs.submitted, displayTime);
}

}  // namespace scs
