// Assetto Corsa's mod: W2's compare results, census and verdict, and W3's measure, its reads and its tally (mod_w2.cpp
// has the frame). Built with the SDK alone.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_w2_internal.h"

namespace acmod {

using namespace w2_impl;

namespace {

// W3's measure (mod_w3_logic.h W3Cell): each grid cell, kW3Cell x kW3Cell eye pixels, A the eye's picture averaged there,
// B the focus picture's over the same part of the screen (bilinear taps, `taps` a side), each as displayed (8-bit
// pictures as stored; HDR scene colour tone mapped x / (1 + x) and sRGB-encoded after the average); A at x, B at gw + x.
constexpr char kW3Shaders[] = R"(
cbuffer M : register(b0) {
    int4 grid;     // the grid's origin on the eye (pixels), its width and height in cells
    int4 amap;     // A's texel = eye pixel + amap.xy; amap.z the cell's size; amap.w 1: tone map (HDR)
    int4 abounds;  // A valid over eye pixels x0, y0, x1, y1
    float4 f;      // the focus rectangle on the eye: x, y, width, height
    float4 taps;   // x: B's taps a side; yz: B's uv shift (0.9.13: the scene compare's jitter difference)
};
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
SamplerState lin : register(s0);
RWTexture2D<float4> outGrid : register(u0);
// Each tap in linear light (0.9.0): an 8-bit picture's stored values decoded (sRGB), the HDR scene colour as it is;
// averaged; then encoded for the cell (the 8-bit pictures sRGB again; the HDR x / (1 + x), sRGB).
float3 Dec(float3 c) {
    if (amap.w != 0) return c;
    c = saturate(c);
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
float3 Enc(float3 c) {
    c = max(c, 0);
    if (amap.w != 0) c = c / (1 + c);
    c = saturate(c);
    return saturate(c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055);
}
[numthreads(8, 8, 1)]
void Measure(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.z || id.y >= (uint)grid.w) return;
    int L = amap.z;
    int2 p0 = grid.xy + int2(id.xy) * L;
    bool av = all(p0 >= abounds.xy) && all(p0 + L <= abounds.zw);
    float3 a = 0;
    if (av) {
        for (int y = 0; y < L; ++y)
            for (int x = 0; x < L; ++x)
                a += Dec(A.Load(int3(p0 + int2(x, y) + amap.xy, 0)).rgb);
        a = Enc(a / (L * L));
    }
    float2 e0 = p0, e1 = p0 + L;
    bool bv = all(e0 >= f.xy - 1e-3) && all(e1 <= f.xy + f.zw + 1e-3);
    float3 b = 0;
    if (bv) {
        int n = (int)taps.x;
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                float2 e = e0 + (float2(i, j) + 0.5) / n * L;
                b += Dec(B.SampleLevel(lin, (e - f.xy) / f.zw + taps.yz, 0).rgb);
            }
        b = Enc(b / (n * n));
    }
    outGrid[id.xy] = float4(a, av ? 1 : 0);
    outGrid[uint2(id.x + grid.z, id.y)] = float4(b, bv ? 1 : 0);
}
)";

struct W3K {
    int32_t grid[4];
    int32_t amap[4];
    int32_t abounds[4];
    float f[4];
    float taps[4];
};
static_assert(sizeof(W3K) == 80, "five rows");

uint64_t w2_service_count(const SqvfrHost* h, int32_t what) {
    return h && h->size >= offsetof(SqvfrHost, multi_view_shaders_count) + sizeof(void*) && h->multi_view_shaders_count
               ? h->multi_view_shaders_count(what)
               : 0;
}

}  // namespace

// ---- The compares' results, the census, the verdict ----

void W0::w2_collect(ID3D11DeviceContext* context) {
    for (int i = 0; i < 2; ++i)
        for (int kind = 0; kind < 2; ++kind) {
            const char* tag = kind ? kSceneTag[i] : kFocusTag[i];
            SqvfrCompareResult r;
            while (sqvfr::compare_result(host_, context, tag, r)) {
                const bool focus = kind == 0;
                const bool ok = w2_compare_pass(focus, r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy);
                (focus ? w2Focus_ : w2Scene_).add(r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy, ok);
                log(printf_string("W2 compare result (%s %d, %s): B / A: brightness %.5f, cell median %.5f, differing "
                                  "%.2f%% of the cells, best alignment %d,%d; luminance means A %.4f / B %.4f -> %s",
                                  focus ? "view" : "eye", i,
                                  focus ? "the focus picture vs the eye's final" : "the room vs the eye's scene colour",
                                  r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy, r.meanA, r.meanB,
                                  ok ? (focus ? "PASS (the focus picture looks like the eye's final there)"
                                              : "PASS (the focus camera shows the eye's scene there)")
                                     : (focus ? "FAIL (the focus picture's look is off the eye's final)"
                                              : "FAIL (the focus camera isn't showing the eye's scene there)")) +
                    (w3Settings_.on ? " [W2's rule: for reference only with W3; W3's own compare decides]" : ""));
            }
        }
}

// The census of the draws outside the doubled scene parts (what the transfer has to stand in for), by pass.
void W0::w2_census_draw() {
    if (w2Settings_.on && w2Pass_.open)
        ++w2Pass_.draws;
}

void W0::w2_pass_start() {
    if (!w2Settings_.on)
        return;
    w2_pass_done();
    w2Pass_.frame = current_;
    w2Pass_.eye = tracker_.eye();
    w2Pass_.phase = tracker_.phase();
    w2Pass_.kind = boundKind_;
    w2Pass_.format = boundFormat_;
    w2Pass_.w = boundW_;
    w2Pass_.h = boundH_;
    w2Pass_.draws = 0;
    w2Pass_.open = true;
}

void W0::w2_pass_done() {
    if (!w2Pass_.open)
        return;
    w2Pass_.open = false;
    const W2Pass& p = w2Pass_;
    W2Census* cs[2] = {&w2Census_, &w2CensusSince_};
    const bool scene = p.phase == Phase::Scene && (p.kind == BindKind::Scene || p.kind == BindKind::SceneLike);
    for (W2Census* c : cs) {
        if (p.eye < 0) {
            c->outsideDraws += p.draws;
            ++c->outsidePasses;
        } else if (scene) {
            c->sceneDraws += p.draws;
        } else if (p.phase == Phase::Scene) {
            c->sideDraws += p.draws;
            ++c->sidePasses;
        } else {
            c->postDraws += p.draws;
            ++c->postPasses;
            if (p.draws > 1)
                c->postMultiDraws += p.draws;
            if (p.kind == BindKind::Final8)
                ++c->final8Passes;
        }
    }
    if (p.eye >= 0 && !scene && p.draws > 1 && w2PassesSaid_.size() < 12) {
        const std::string id = printf_string("%s eye %d: %llu draws into %s %ux%u%s", p.phase == Phase::Post ? "post" : "side",
                                             p.eye, static_cast<unsigned long long>(p.draws),
                                             format_name(p.format).c_str(), p.w, p.h,
                                             p.kind == BindKind::Final8 ? " (the eye's 8-bit final)" : "");
        const std::string key = printf_string("%d/%u/%u/%u/%d", static_cast<int>(p.phase), p.format, p.w, p.h, p.eye);
        if (std::find(w2PassesSaid_.begin(), w2PassesSaid_.end(), key) == w2PassesSaid_.end()) {
            w2PassesSaid_.push_back(key);
            log(printf_string("W2 census (session %u, frame %llu): a pass outside the doubled scene part with more than one "
                              "draw: %s (in the eye only: not in the focus picture unless the transfer carries it)",
                              sessions_, static_cast<unsigned long long>(p.frame), id.c_str()));
        }
    }
}

std::string W0::w2_census_text(const W2Census& c, uint64_t frames, const char* over) const {
    const double f = frames ? static_cast<double>(frames) : 1.0;
    return printf_string(
        "W2 census (%s, %llu frames): draws a frame: the doubled scene parts %.1f (drawn into the focus view too); OUTSIDE "
        "them, in the eye only: side passes %.1f draws in %.1f passes, the posts %.1f draws in %.1f passes (%.1f draws in "
        "passes of more than one draw; %.2f eye-size 8-bit passes), outside the eyes %.1f draws in %.1f passes (shadows, "
        "the mirror, the cube map, the UI's own targets: shared, or composited into the eye by a post pass)",
        over, static_cast<unsigned long long>(frames), static_cast<double>(c.sceneDraws) / f,
        static_cast<double>(c.sideDraws) / f, static_cast<double>(c.sidePasses) / f, static_cast<double>(c.postDraws) / f,
        static_cast<double>(c.postPasses) / f, static_cast<double>(c.postMultiDraws) / f,
        static_cast<double>(c.final8Passes) / f, static_cast<double>(c.outsideDraws) / f,
        static_cast<double>(c.outsidePasses) / f);
}

W2Tally W0::w2_tally() const {
    W2Tally t;
    t.sceneFrames = counts_.sceneFrames;
    t.composed = w2c_.composed;
    t.notComposed = w2c_.notComposed;
    t.reused = w2c_.reused;
    t.eyeOrderSeen = w2OrderSeen_;
    t.eyeOrderAssumed = !w2OrderSeen_;
    t.fits = w2Fits_;
    t.focusW = w2Frame_[0].fw ? w2Frame_[0].fw : room_.focusW;
    t.focusH = w2Frame_[0].fh ? w2Frame_[0].fh : room_.focusH;
    t.roomW = room_.width;
    t.density = w2Frame_[0].valid && w2Frame_[0].f.w > 0 ? w2Frame_[0].fv.w / w2Frame_[0].f.w : 0;
    t.focus = w2Focus_;
    t.scene = w2Scene_;
    const double frames = w2c_.frames ? static_cast<double>(w2c_.frames) : 1.0;
    t.cpuMs = w2c_.cpuMs / frames;
    t.gpuTransferFrames = w2c_.gpuTransferFrames;
    t.gpuTransferMs = w2c_.gpuTransferFrames ? w2c_.gpuTransfer / static_cast<double>(w2c_.gpuTransferFrames) : 0;
    const W1Tally w1 = w1_tally();
    t.coverage = w1.sceneDraws ? 100.0 * static_cast<double>(w1.doubled) / static_cast<double>(w1.sceneDraws) : 0;
    t.gpuOn = w1.gpuOn;
    t.gpuOff = w1.gpuOff;
    t.gpuOnFrames = w1.gpuOnFrames;
    t.gpuOffFrames = w1.gpuOffFrames;
    t.positionNoTwin = w1.positionNoTwin;
    t.projection = w2ProjectionMatch_;
    return t;
}

void W0::w2_summary(uint64_t frames) {
    if (!w2Settings_.on)
        return;
    const W2Counts& s = w2Since_;
    const double f = frames ? static_cast<double>(frames) : 1.0;
    log(printf_string("summary frame %llu: W2: composed %llu frames (%llu with the frame before's focus picture), refused "
                      "%llu; draws with another viewport than the eye's (their own remap) %llu; W2's own CPU time %.3f ms a "
                      "frame; the snapshots and the transfer on the GPU %s; compares so far: %s, %s",
                      static_cast<unsigned long long>(current_), static_cast<unsigned long long>(s.composed),
                      static_cast<unsigned long long>(s.reused), static_cast<unsigned long long>(s.notComposed),
                      static_cast<unsigned long long>(w2c_.otherViewportDraws), s.cpuMs / f,
                      s.gpuTransferFrames
                          ? printf_string("%.3f ms a frame (%llu timed)", s.gpuTransfer / static_cast<double>(s.gpuTransferFrames),
                                          static_cast<unsigned long long>(s.gpuTransferFrames))
                                .c_str()
                          : "not timed yet",
                      w2Focus_.text("focus picture").c_str(), w2Scene_.text("room vs eye").c_str()));
    log(printf_string(
        "summary frame %llu: W2: the atlas's eyes read from the game's own images %llu times (direct %llu, "
        "held copy %llu), from the swapchain images %llu (ac_w2_eye_source %u)",
        static_cast<unsigned long long>(current_), static_cast<unsigned long long>(s.eyeReads[1] + s.eyeReads[2]),
        static_cast<unsigned long long>(s.eyeReads[1]), static_cast<unsigned long long>(s.eyeReads[2]),
        static_cast<unsigned long long>(s.eyeReads[0]), w2Settings_.eyeSource));
    log(w2_census_text(w2CensusSince_, frames, "since the last summary"));
    w4_summary(frames);
    if (w3Settings_.on)
        log(printf_string("summary frame %llu: W3: the focus view %ux%u, %llu frames following (%llu from a gaze sample), "
                          "largest move in a frame %.2f deg, stale %llu, late %llu, live size changes %llu, clamped frames "
                          "%llu, record checks %llu (%llu mismatched); %s; %s",
                          static_cast<unsigned long long>(current_), w3LastW_, w3LastH_,
                          static_cast<unsigned long long>(w3c_.followFrames), static_cast<unsigned long long>(w3c_.gazeFrames),
                          w3c_.maxMoveDeg, static_cast<unsigned long long>(w3c_.staleGaze),
                          static_cast<unsigned long long>(w3c_.lateGaze), static_cast<unsigned long long>(w3c_.sizeChanges),
                          static_cast<unsigned long long>(w3c_.clamps), static_cast<unsigned long long>(w3c_.recordChecks),
                          static_cast<unsigned long long>(w3c_.recordMismatch),
                          w3FocusC_.text("W3 focus picture", true).c_str(), w3SceneC_.text("W3 scene colour", false).c_str()));
    if (w3Settings_.on)
        log(printf_string("summary frame %llu: W3: %s", static_cast<unsigned long long>(current_),
                          w3_latency_text(w3Latency_).c_str()));
    w2Since_ = W2Counts();
    w2CensusSince_ = W2Census();
}

void W0::w2_verdict_now() {
    if (!w2Settings_.on || w2VerdictSaid_ || !settings_.checks)
        return;
    w2VerdictSaid_ = true;
    log(w2_census_text(w2Census_, w2c_.frames, "the session so far"));
    bool pass = false;
    log(w3Settings_.on ? w3_verdict(w3_tally(), pass) : w2_verdict(w2_tally(), pass));
    if (w4Settings_.on) {
        bool w4Pass = false;
        log(w4_verdict(w4_tally(), w4Pass));
    }
    if (w5Settings_.on && w1Settings_.on) {
        bool w5Pass = false;
        log(w5_verdict(w5_tally(), w5Pass));
    }
}

// ---- W3: the measure, its reads, the tally ----

bool W0::w3_tools() {
    if (w3ToolsTried_)
        return w3ToolsOk_;
    w3ToolsTried_ = true;
    ID3DBlob *cs = nullptr, *errors = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kW3Shaders, sizeof(kW3Shaders) - 1, "ac_w3", nullptr, nullptr, "Measure", "cs_5_0", 0, 0,
                                   &cs, &errors)) &&
              cs && device_ &&
              SUCCEEDED(device_->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &w3MeasureCs_));
    drop(cs);
    drop(errors);
    D3D11_BUFFER_DESC kd = {sizeof(W3K), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ok = ok && SUCCEEDED(device_->CreateBuffer(&kd, nullptr, &w3K_));
    w3ToolsOk_ = ok && w2Sampler_;
    if (!w3ToolsOk_)
        log("W3: its measure's shader or buffer couldn't be made: W3's compares not measured");
    return w3ToolsOk_;
}

W0::W3Read* W0::w3_measure(ID3D11DeviceContext* d, bool focus, int view, ID3D11ShaderResourceView* a,
                           const int32_t (&aShift)[2], const int32_t (&aBounds)[4], ID3D11ShaderResourceView* b,
                           const W2Eye& g, const int32_t (&region)[4], int kind, const float* bShift) {
    // (0.9.14: W4's pass checks, kind 3, have their own room: two eyes' chains, so the compares keep theirs)
    const bool passCheck = kind == 3;
    const auto inFlight =
        std::count_if(w3Reads_.begin(), w3Reads_.end(), [&](const W3Read& q) { return (q.kind == 3) == passCheck; });
    if (!a || !b || !w3_tools() || inFlight >= (passCheck ? 2 * (kW4Roles + kW4MaxExtra) : 8) || region[2] < 16 ||
        region[3] < 16)
        return nullptr;
    const uint32_t gw = static_cast<uint32_t>(region[2]) / kW3Cell, gh = static_cast<uint32_t>(region[3]) / kW3Cell;
    W3Read r;
    r.gw = gw;
    r.gh = gh;
    r.frame = current_;
    r.focus = focus;
    r.view = view;
    r.kind = kind >= 0 ? kind : focus ? 1 : 0;
    // 0.9.5: where the grid lies, and the room's compares (the scene colour, the focus picture) over the shape alone
    // while the mask was drawn for this view this frame (or the one before: the atlas comes at the frame's end).
    r.origin[0] = region[0];
    r.origin[1] = region[1];
    r.f[0] = g.f.x;
    r.f[1] = g.f.y;
    r.f[2] = g.f.w;
    r.f[3] = g.f.h;
    r.fw = g.fw;
    r.fh = g.fh;
    if (r.kind != 2 && view >= 0 && view <= 1 && maskDrawnView_[view] != UINT64_MAX && maskDrawnView_[view] + 1 >= current_)
        r.maskOutside = maskOutside_;
    D3D11_TEXTURE2D_DESC td = {2 * gw, gh, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    ID3D11UnorderedAccessView* uav = nullptr;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &r.out)) ||
        FAILED(device_->CreateUnorderedAccessView(r.out, nullptr, &uav))) {
        drop(r.out);
        return nullptr;
    }
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &r.staging))) {
        drop(uav);
        drop(r.out);
        return nullptr;
    }
    // B's taps a side: one per focus texel of the cell (0.9.0: each tap decoded to linear light before the average, so a
    // tap blending texels in stored values stays small), 2 to 16.
    const float sx = g.f.w > 0 ? static_cast<float>(g.fw) / g.f.w : 1.0f;
    const int taps = std::clamp(static_cast<int>(std::ceil(kW3Cell * sx)), 2, 16);
    W3K k = {};
    k.grid[0] = region[0];
    k.grid[1] = region[1];
    k.grid[2] = static_cast<int32_t>(gw);
    k.grid[3] = static_cast<int32_t>(gh);
    k.amap[0] = aShift[0];
    k.amap[1] = aShift[1];
    k.amap[2] = static_cast<int32_t>(kW3Cell);
    k.amap[3] = focus ? 0 : 1;
    std::memcpy(k.abounds, aBounds, sizeof(k.abounds));
    k.f[0] = g.f.x;
    k.f[1] = g.f.y;
    k.f[2] = g.f.w;
    k.f[3] = g.f.h;
    k.taps[0] = static_cast<float>(taps);
    if (bShift) {
        k.taps[1] = r.bShift[0] = bShift[0];
        k.taps[2] = r.bShift[1] = bShift[1];
    }
    d->UpdateSubresource(w3K_, 0, nullptr, &k, 0, 0);
    d->CSSetShader(w3MeasureCs_, nullptr, 0);
    d->CSSetConstantBuffers(0, 1, &w3K_);
    ID3D11ShaderResourceView* in[2] = {a, b};
    d->CSSetShaderResources(0, 2, in);
    d->CSSetSamplers(0, 1, &w2Sampler_);
    d->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
    d->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);
    ID3D11UnorderedAccessView* noUav = nullptr;
    ID3D11ShaderResourceView* none[2] = {};
    d->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    d->CSSetShaderResources(0, 2, none);
    d->CSSetShader(nullptr, nullptr, 0);
    d->CopyResource(r.staging, r.out);
    drop(uav);
    // W4 with ac_save: the pair this measure compares (A over its region, B whole), kept until its result, saved if it
    // fails (kW4SaveFailMax a session).
    if (w4Settings_.on && settings_.save && (r.kind == 1 || r.kind == 2) && w4SavedFails_ < 3)
        w3_keep_pair(d, r, a, aShift, aBounds, b, region);
    w3Reads_.push_back(r);
    return &w3Reads_.back();
}

void W0::w3_keep_pair(ID3D11DeviceContext* d, W3Read& r, ID3D11ShaderResourceView* a, const int32_t (&aShift)[2],
                      const int32_t (&aBounds)[4], ID3D11ShaderResourceView* b, const int32_t (&region)[4]) {
    const auto copy_of = [&](ID3D11ShaderResourceView* v, const int32_t (&box)[4], ID3D11Texture2D*& out) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        v->GetDesc(&sd);
        ID3D11Resource* res = nullptr;
        v->GetResource(&res);
        const bool ok8 = sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM || sd.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        if (res && ok8 && box[2] > 0 && box[3] > 0) {
            D3D11_TEXTURE2D_DESC td = {static_cast<UINT>(box[2]), static_cast<UINT>(box[3]), 1, 1, sd.Format, {1, 0},
                                       D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
            if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &out))) {
                const D3D11_BOX bx = {static_cast<UINT>(box[0]), static_cast<UINT>(box[1]), 0,
                                      static_cast<UINT>(box[0] + box[2]), static_cast<UINT>(box[1] + box[3]), 1};
                d->CopySubresourceRegion(out, 0, 0, 0, 0, res, 0, &bx);
            }
        }
        drop(res);
    };
    // A: the region (eye pixels) inside A's bounds, at its texels (+ the shift).
    const int32_t x0 = std::max(region[0], aBounds[0]), y0 = std::max(region[1], aBounds[1]);
    const int32_t x1 = std::min(region[0] + region[2], aBounds[2]), y1 = std::min(region[1] + region[3], aBounds[3]);
    const int32_t abox[4] = {x0 + aShift[0], y0 + aShift[1], x1 - x0, y1 - y0};
    copy_of(a, abox, r.saveA);
    r.saveARect[0] = r.saveARect[1] = 0;
    r.saveARect[2] = abox[2];
    r.saveARect[3] = abox[3];
    ID3D11Resource* bres = nullptr;
    b->GetResource(&bres);
    ID3D11Texture2D* bt = nullptr;
    if (bres && SUCCEEDED(bres->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bt))) && bt) {
        D3D11_TEXTURE2D_DESC bd = {};
        bt->GetDesc(&bd);
        const int32_t bbox[4] = {0, 0, static_cast<int32_t>(bd.Width), static_cast<int32_t>(bd.Height)};
        copy_of(b, bbox, r.saveB);
        r.saveBRect[2] = bbox[2];
        r.saveBRect[3] = bbox[3];
        bt->Release();
    }
    drop(bres);
}

// The measures that came back (never waiting on the GPU; `all` false): their numbers, the verdict on each, a line.
void W0::w3_read(ID3D11DeviceContext* context, bool all) {
    for (auto it = w3Reads_.begin(); it != w3Reads_.end();) {
        W3Read& r = *it;
        if (!all && current_ < r.frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(r.staging, 0, D3D11_MAP_READ, all ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < r.frame + 300) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            std::vector<W3Cell> cells(static_cast<size_t>(r.gw) * r.gh);
            for (uint32_t y = 0; y < r.gh; ++y) {
                const auto* row = reinterpret_cast<const float*>(static_cast<const uint8_t*>(m.pData) + y * m.RowPitch);
                for (uint32_t x = 0; x < r.gw; ++x) {
                    W3Cell& c = cells[static_cast<size_t>(y) * r.gw + x];
                    std::memcpy(c.a, row + 4 * x, 3 * sizeof(float));
                    c.av = row[4 * x + 3];
                    std::memcpy(c.b, row + 4 * (r.gw + x), 3 * sizeof(float));
                    c.bv = row[4 * (r.gw + x) + 3];
                }
            }
            context->Unmap(r.staging, 0);
            const uint64_t cut = r.maskOutside ? mask_restrict_cells(cells.data(), r.gw, r.gh, r.origin, kW3Cell, r.f,
                                                                     *r.maskOutside)
                                               : 0;
            const W3Measure ms = acmod::w3_measure(cells.data(), r.gw, r.gh, r.focus);
            std::string why;
            if (r.kind == 3) {  // 0.9.14: W4's pass check (log only)
                const std::string pass = r.passSlot < kW4Roles
                                             ? std::string(w4_role_name(static_cast<W4Role>(r.passSlot)))
                                             : printf_string("extra %d", r.passSlot - kW4Roles + 1);
                log(printf_string(
                    "W4 pass check (session %u, frame %llu, view %d, chain %016llx): %s %s (pixel shader, "
                    "%s): mean %.2f, 95th percentile %.2f, worst %.1f 8-bit steps (%s); pass %d of %d, the "
                    "game's output at its draw vs the replay check's, %zu cells, the game's eye %d",
                    sessions_, static_cast<unsigned long long>(r.frame), r.view, static_cast<unsigned long long>(r.sig),
                    pass.c_str(), w4_name_of(r.passHash).c_str(), w4_by_name(r.passBy), ms.mean, ms.p95, ms.worst,
                    r.passHdr ? "tone mapped" : "as stored", r.passIndex, r.passOf, ms.cells, r.eye));
            } else if (r.kind == 2) {  // W4's replay check: its own rule
                const bool ok = w4_check_pass(ms, &why, r.extras);
                w4Check_.add(ms, ok);
                w4_prove(r.sig, r.known, ok, ms, r.frame);
                log(printf_string(
                    "W4 replay check (frame %llu, view %d = the game's eye %d, the post replayed on the eye's "
                    "own scene%s over the focus rectangle vs the eye's final): %s -> %s",
                    static_cast<unsigned long long>(r.frame), r.view, r.eye,
                    r.upEye ? " as its post read it (upscaled in place)" : "", w3_measure_text(true, ms).c_str(),
                    ok ? "PASS" : ("FAIL (" + why + ")").c_str()));
                w4_result(r, ms, ok);
                if (!ok)
                    w3_save_pair(context, r, "W4-replay-check");
            } else {
            const bool ok = w3_measure_pass(r.focus, ms, &why);
            (r.focus ? w3FocusC_ : w3SceneC_).add(ms, ok);
            w5_compare(r.frame, ok);  // (W5: per backend)
            gateSweep_.compare(r.fw, r.fh, ok);  // (0.9.5: per live size)
            if (r.maskOutside)
                (ok ? maskT_.comparesPass : maskT_.comparesFail) += 1;
            log(printf_string("W3 compare (frame %llu, %s %d, %s%s%s): %s -> %s",
                              static_cast<unsigned long long>(r.frame), r.focus ? "view" : "eye", r.view,
                              r.focus ? "the focus picture vs the eye's final, as displayed"
                                      : "the room vs the eye's scene colour, tone mapped",
                              !r.focus && (r.bShift[0] != 0 || r.bShift[1] != 0)
                                  ? printf_string(", the views' jitter difference taken out (the room read %+.5f,%+.5f "
                                                  "of the box)",
                                                  r.bShift[0], r.bShift[1])
                                        .c_str()
                                  : "",
                              r.maskOutside
                                  ? printf_string(", masked: the shape's cells only, %llu outside it left out",
                                                  static_cast<unsigned long long>(cut))
                                        .c_str()
                                  : "",
                              w3_measure_text(r.focus, ms).c_str(), ok ? "PASS" : ("FAIL (" + why + ")").c_str()));
            w4_result(r, ms, ok);
            if (!ok && r.focus)
                w3_save_pair(context, r, "focus-picture");
            }
        } else {
            log(printf_string("W3 compare (frame %llu): couldn't be read back", static_cast<unsigned long long>(r.frame)));
        }
        drop(r.staging);
        drop(r.out);
        drop(r.saveA);
        drop(r.saveB);
        const bool passCheck = r.kind == 3;
        it = w3Reads_.erase(it);
        // (the pass checks' copies kept only while a measure may still read them)
        if (passCheck && std::none_of(w3Reads_.begin(), w3Reads_.end(), [](const W3Read& q) { return q.kind == 3; }))
            w4_drop_snaps();
    }
}

W3Tally W0::w3_tally() const {
    W3Tally t;
    t.w2 = w2_tally();
    t.room = w3Room_;
    t.follow = w3Follow_;
    t.followFrames = w3c_.followFrames;
    t.gazeFrames = w3c_.gazeFrames;
    t.maxMoveDeg = w3c_.maxMoveDeg;
    t.staleGaze = w3c_.staleGaze;
    t.lateGaze = w3c_.lateGaze;
    t.sizeChanges = w3c_.sizeChanges;
    t.clamps = w3c_.clamps;
    t.focusW = t.w2.focusW;
    t.focusH = t.w2.focusH;
    t.recordChecks = w3c_.recordChecks;
    t.drawnRecordMismatch = w3c_.recordMismatch;
    t.focus = w3FocusC_;
    t.scene = w3SceneC_;
    t.vramMiB = static_cast<double>(w2_service_count(host_, SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES)) / 1048576.0;
    return t;
}

}  // namespace acmod
