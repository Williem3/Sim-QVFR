// ACC's API route: the per-eye passes' resamples (depth, reflections, traces, bloom).

#include "games/acc/api_focus/eye_resample.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>

#include "engine/d3d11_copy_guard.h"
#include "engine/d3d11_state_guard.h"
#include "log.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus/eye_census.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/rt_exact.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// The eye whose rectangle (full or half size) `vp` is, or -1.
// A size halved `level` times as UE halves its (each time rounded up).
double halved(double v, int level) {
    for (int k = 0; k < level; ++k)
        v = std::ceil(v / 2);
    return v;
}

// The eye whose rectangle `vp` is at full size or halved `level` times (1 to 3), or -1.
int eye_of_viewport_level(const D3D11_VIEWPORT& vp, int& level) {
    level = 0;
    if (std::fabs(vp.TopLeftY) > 0.5f)
        return -1;
    // acc_rt_trims: ACC's output-pair rule asked once a call (it reads ACC's last DLSS evaluation), when first needed
    int pairRule = -1;
    const auto pair_rule = [&] {
        if (!rtTrimsOn)
            return acc_output_eye_size() || fixToneNoGap.load(std::memory_order_relaxed);
        if (pairRule < 0)
            pairRule = acc_output_eye_size() || fixToneNoGap.load(std::memory_order_relaxed) ? 1 : 0;
        return pairRule == 1;
    };
    for (int e = 0; e < 2; ++e) {
        const EyeFocus& ef = eyes[e];
        if (!ef.valid)
            continue;
        for (int k = 0; k <= 3; ++k) {
            // The right eye at its View's place, or (periphery DLAA: ACC's output-pair targets) right after the left.
            // (acc_tone_no_gap_target: the same without periphery DLAA, ACC's final image at two eyes' width)
            const bool at = std::fabs(vp.TopLeftX - halved(ef.eyeRectMin[0], k)) < 0.5f ||
                            (e == 1 && pair_rule() && std::fabs(vp.TopLeftX - halved(ef.eyeSize[0], k)) < 0.5f);
            if (at && std::fabs(vp.Width - halved(ef.eyeSize[0], k)) < 0.5f && std::fabs(vp.Height - halved(ef.eyeSize[1], k)) < 0.5f) {
                level = k;
                return e;
            }
        }
    }
    return -1;
}

int eye_of_viewport(const D3D11_VIEWPORT& vp, bool& half) {
    int level = 0;
    const int e = eye_of_viewport_level(vp, level);
    half = level > 0;
    return e;
}

float map_pixel(float v) {
    double m;
    return v == 0 ? 0.0f : map_value(valueMap.pixels, v, m, 1e-6) ? static_cast<float>(m) : -1.0f;
}

// Stage constant buffers swapped for their focus versions; counts the rewritten parameter buffers.
int focus_cbs(ID3D11Buffer* const (&in)[kSlots], ID3D11Buffer* (&out)[kSlots], int eye, bool eyeLayout,
              bool eyeParameters) {
    int rewritten = 0;
    for (int i = 0; i < kSlots; ++i) {
        bool r = false;
        out[i] = focus_cb(in[i], r, eye, eyeLayout, eyeParameters);
        rewritten += r ? 1 : 0;
    }
    return rewritten;
}

void release_buffers(ID3D11Buffer* const* b, int n) {
    for (int i = 0; i < n; ++i)
        if (b[i])
            b[i]->Release();
}

// On a gate frame: an eye-size target (other than scene colour, the light gate's) a per-eye pass drawn again wrote.
void note_stage_target(ID3D11View* game, ID3D11View* twin, const char* kind, UINT a, UINT b) {
    if (!fs.gateDue || fs.lightDone || !game || !twin)
        return;
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return;
    D3D11_TEXTURE2D_DESC d{};
    gt->GetDesc(&d);
    if (*size_class(d.Width, d.Height) != 'E' || gt == eyeTargets[0])
        return;
    auto it = std::find_if(stageTargets.begin(), stageTargets.end(), [&](const StageTarget& s) { return s.eye == gt; });
    if (it == stageTargets.end()) {
        if (stageTargets.size() >= 12)
            return;
        stageTargets.push_back({gt, tt});
        it = std::prev(stageTargets.end());
    }
    it->twin = tt;
    ++it->writes;
    std::snprintf(it->last, sizeof(it->last), "%s %u %u", kind, a, b);
}

// A tracing pass's image for eye `e`'s focus view (config.traceUpscale): the eye's own, just drawn into `game`, resampled
// smoothly into the focus view's region of `twin` through the two views' tangents. False: not done (the pass is then
// drawn again as before).
simqvfr::D3D11ViewResample traceResample;

bool traceResampleTried = false;

unsigned traceResampleLogged = 0, aoResampleLogged = 0, traceComputeLogged = 0;

std::unordered_set<ID3D11Resource*> tracedTextures;  // the game's tracing targets resampled this frame (compared only)

// The eye's image of a screen-space effect into its focus view's, by depth: the eye is the low-resolution periphery, so
// its image laid smoothly over a focus view several times denser has edges an eye texel wide that sit beside the focus
// view's own sharp edges (AO: an outline of a beam next to the beam, moving as the eye's texel grid moves over it).
// Here each focus pixel takes the four eye texels around it weighted by bilinear weight and by how close each one's
// depth is to the focus pixel's own, so an effect stays on the surface it belongs to.
ComPtr<ID3D11ComputeShader> depthResampleCs;

ComPtr<ID3D11Buffer> depthResampleParams;

bool depthResampleTried = false;

std::unordered_map<ID3D11Texture2D*, DepthResampleView> depthResampleViews;

void clear_resample_views() { depthResampleViews.clear(); }

DepthResampleView* depth_resample_view(ID3D11Texture2D* t, bool write) {
    if (depthResampleViews.size() > 48)
        depthResampleViews.clear();
    DepthResampleView& v = depthResampleViews[t];
    if (v.texture.Get() != t)
        v = DepthResampleView{};
    v.texture = t;
    D3D11_TEXTURE2D_DESC d{};
    t->GetDesc(&d);
    if (d.SampleDesc.Count != 1)
        return nullptr;
    if (write && !v.uav) {
        if (!(d.BindFlags & D3D11_BIND_UNORDERED_ACCESS) || FAILED(device->CreateUnorderedAccessView(t, nullptr, &v.uav)))
            return nullptr;
    }
    if (!write && !v.srv) {
        if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE))
            return nullptr;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        const DXGI_FORMAT depthFormat = depth_srv_format(d.Format);
        sd.Format = depthFormat != DXGI_FORMAT_UNKNOWN ? depthFormat : d.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(t, &sd, &v.srv)))
            return nullptr;
    }
    return &v;
}

// The hybrid reflection image's grain: eye `e`'s focus region of `from` blurred into `to`, across then down, each texel
// weighted by a Gaussian and by how far its depth lies off the plane through the centre texel (device depth, near /
// distance, is linear across the screen on a flat surface). False: not done (the caller copies).
ComPtr<ID3D11ComputeShader> reflectionBlurCs;

ComPtr<ID3D11Buffer> reflectionBlurParams;

ComPtr<ID3D11Texture2D> reflectionBlurScratch;

bool reflectionBlurTried = false;

DepthResampleView* depth_resample_view(ID3D11Texture2D* t, bool write);

bool blur_reflections(int e, ID3D11Texture2D* from, ID3D11Texture2D* to) {
    if (!config.reflectionBlur || !twinDepth || (e != 0 && e != 1) || from == to)
        return false;
    if (!reflectionBlurTried) {
        reflectionBlurTried = true;
        static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float4> Target : register(u0);
cbuffer P : register(b0) { int4 Rect; int4 Step; };  // x0, y0, width, height; step x, step y, radius
float depth_at(int2 p) { return Depth.Load(int3(clamp(p, Rect.xy, Rect.xy + Rect.zw - 1), 0)); }
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if ((int)id.x >= Rect.z || (int)id.y >= Rect.w)
        return;
    int2 p = Rect.xy + (int2)id.xy;
    float own = depth_at(p);
    float ahead = depth_at(p + Step.xy) - own, behind = own - depth_at(p - Step.xy);
    float slope = abs(ahead) < abs(behind) ? ahead : behind;  // the side that stays on the surface
    float allowed = 0.01 * own + 1e-7;
    float sigma = max(1.0, Step.z * 0.5);
    float4 sum = 0;
    float weights = 0;
    for (int i = -Step.z; i <= Step.z; ++i) {
        int2 q = clamp(p + Step.xy * i, Rect.xy, Rect.xy + Rect.zw - 1);
        float off = (Depth.Load(int3(q, 0)) - (own + slope * i)) / allowed;
        float w = exp(-0.5 * (i * i) / (sigma * sigma)) * exp(-0.5 * off * off);
        sum += Source.Load(int3(q, 0)) * w;
        weights += w;
    }
    Target[p] = weights > 1e-6 ? sum / weights : Source.Load(int3(p, 0));
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC pd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_reflection_blur", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &reflectionBlurCs)) ||
            FAILED(device->CreateBuffer(&pd, nullptr, &reflectionBlurParams))) {
            reflectionBlurCs.Reset();
            simqvfr::log_line("acc api focus: the reflections' blur couldn't be made: the hybrid image is used as traced");
        }
    }
    if (!reflectionBlurCs)
        return false;
    D3D11_TEXTURE2D_DESC td{}, sd{};
    to->GetDesc(&td);
    if (td.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && td.Format != DXGI_FORMAT_R11G11B10_FLOAT)
        return false;
    if (reflectionBlurScratch)
        reflectionBlurScratch->GetDesc(&sd);
    if (!reflectionBlurScratch || sd.Width != td.Width || sd.Height != td.Height || sd.Format != td.Format) {
        D3D11_TEXTURE2D_DESC nd = td;
        nd.MipLevels = nd.ArraySize = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        nd.CPUAccessFlags = nd.MiscFlags = 0;
        reflectionBlurScratch.Reset();
        if (FAILED(device->CreateTexture2D(&nd, nullptr, &reflectionBlurScratch)))
            return false;
    }
    ID3D11Texture2D* const blurMid = reflectionBlurScratch.Get();
    if (!depth_resample_view(from, false) || !depth_resample_view(twinDepth.Get(), false) || !depth_resample_view(blurMid, false) ||
        !depth_resample_view(blurMid, true) || !depth_resample_view(to, true))
        return false;
    ID3D11ShaderResourceView* const source = depthResampleViews[from].srv.Get();
    ID3D11ShaderResourceView* const depth = depthResampleViews[twinDepth.Get()].srv.Get();
    ID3D11ShaderResourceView* const mid = depthResampleViews[blurMid].srv.Get();
    ID3D11UnorderedAccessView* const midOut = depthResampleViews[blurMid].uav.Get();
    ID3D11UnorderedAccessView* const out = depthResampleViews[to].uav.Get();
    if (!source || !depth || !mid || !midOut || !out)
        return false;
    simqvfr::StateGuard guard(context1.Get());  // the game's state back, its targets and compute outputs included
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11ShaderResourceView* noIn[2] = {};
    ID3D11Buffer* cb = reflectionBlurParams.Get();
    context1->OMSetRenderTargets(0, nullptr, nullptr);
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(reflectionBlurCs.Get(), nullptr, 0);
    context1->CSSetConstantBuffers(0, 1, &cb);
    const UINT gx = (static_cast<UINT>(focusW) + 7) / 8, gy = (static_cast<UINT>(focusH) + 7) / 8;
    const int radius = static_cast<int>(std::min(config.reflectionBlur, 16u));
    for (int pass = 0; pass < 2; ++pass) {
        const int prm[8] = {focus_x0(e), 0, focusW, focusH, pass == 0 ? 1 : 0, pass == 0 ? 0 : 1, radius, 0};
        context1->UpdateSubresource(reflectionBlurParams.Get(), 0, nullptr, prm, 0, 0);
        ID3D11ShaderResourceView* in[2] = {pass == 0 ? source : mid, depth};
        ID3D11UnorderedAccessView* target = pass == 0 ? midOut : out;
        context1->CSSetShaderResources(0, 2, noIn);
        context1->CSSetUnorderedAccessViews(0, 1, none, nullptr);
        context1->CSSetShaderResources(0, 2, in);
        context1->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
        context1->Dispatch(gx, gy, 1);
    }
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShaderResources(0, 2, noIn);
    ++totals.reflectionBlurs;
    return true;
}

// Eye `e`'s region of `game` into its focus view's region of `twin`, by depth. False: not done (no depth this frame, a
// texture that can't be read or written this way): the caller resamples plainly.
bool depth_resample(int e, ID3D11Texture2D* game, ID3D11Texture2D* twin) {
    if (!config.upscaleByDepth || !eyeDepth || !twinDepth || (e != 0 && e != 1) || game == eyeDepth.Get())
        return false;
    if (!depthResampleTried) {
        depthResampleTried = true;
        static const char kCs[] = R"(
Texture2D<float4> Source : register(t0);
Texture2D<float> EyeDepth : register(t1);
Texture2D<float> FocusDepth : register(t2);
RWTexture2D<float4> Target : register(u0);
cbuffer P : register(b0) { float4 Map; float4 EyeRect; float4 FocusRect; };  // eye UV = focus UV x Map.xy + Map.zw
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)FocusRect.z || id.y >= (uint)FocusRect.w)
        return;
    float2 uv = (float2(id.xy) + 0.5) / FocusRect.zw;
    float2 at = (uv * Map.xy + Map.zw) * EyeRect.zw - 0.5;  // in eye texels, centres on whole numbers
    float2 f = frac(at);
    int2 base = (int2)floor(at);
    int2 focusTexel = (int2)FocusRect.xy + (int2)id.xy;
    float own = FocusDepth.Load(int3(focusTexel, 0));
    float4 sum = 0, plain = 0;
    float weights = 0;
    for (int i = 0; i < 4; ++i) {
        int2 o = int2(i & 1, i >> 1);
        int2 q = clamp(base + o, int2(0, 0), (int2)EyeRect.zw - 1) + (int2)EyeRect.xy;
        float bilinear = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y);
        float theirs = EyeDepth.Load(int3(q, 0));
        float apart = abs(theirs - own) / max(max(theirs, own), 1e-9);  // device depth is near / distance: relative
        float w = bilinear / (0.01 + apart);
        float4 c = Source.Load(int3(q, 0));
        sum += c * w;
        plain += c * bilinear;
        weights += w;
    }
    Target[focusTexel] = weights > 1e-6 ? sum / weights : plain;
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC pd = {48, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_depth_resample", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &depthResampleCs)) ||
            FAILED(device->CreateBuffer(&pd, nullptr, &depthResampleParams))) {
            depthResampleCs.Reset();
            simqvfr::log_line("acc api focus: the resample by depth couldn't be made: the plain one is used");
        }
    }
    if (!depthResampleCs)
        return false;
    D3D11_TEXTURE2D_DESC gd{};
    game->GetDesc(&gd);
    switch (gd.Format) {  // formats read and written as they are
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R8G8B8A8_UNORM: break;
        default: return false;
    }
    // Views of the depths first: the map's entries don't move while no other is added (all four exist after the first).
    if (!depth_resample_view(game, false) || !depth_resample_view(eyeDepth.Get(), false) ||
        !depth_resample_view(twinDepth.Get(), false) || !depth_resample_view(twin, true))
        return false;
    ID3D11ShaderResourceView* in[3] = {depthResampleViews[game].srv.Get(), depthResampleViews[eyeDepth.Get()].srv.Get(),
                                       depthResampleViews[twinDepth.Get()].srv.Get()};
    ID3D11UnorderedAccessView* out = depthResampleViews[twin].uav.Get();
    if (!in[0] || !in[1] || !in[2] || !out)
        return false;
    double sx, sy, bx, by;
    focus_to_eye_uv(e, sx, sy, bx, by);
    float dmin[2], dsize[2];
    drawn_eye(e, dmin, dsize);  // (R2's cut: the eye's corner)
    const float prm[12] = {static_cast<float>(sx), static_cast<float>(sy), static_cast<float>(bx), static_cast<float>(by),
                           dmin[0], dmin[1], dsize[0], dsize[1],
                           static_cast<float>(focus_x0(e)), 0, static_cast<float>(focusW), static_cast<float>(focusH)};
    context1->UpdateSubresource(depthResampleParams.Get(), 0, nullptr, prm, 0, 0);
    simqvfr::StateGuard guard(context1.Get());  // the game's state back, its targets and compute outputs included
    ID3D11UnorderedAccessView* none[8] = {};
    ID3D11ShaderResourceView* noIn[3] = {};
    ID3D11Buffer* cb = depthResampleParams.Get();
    context1->OMSetRenderTargets(0, nullptr, nullptr);  // the game's image is bound for writing: read as unbound otherwise
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(depthResampleCs.Get(), nullptr, 0);
    context1->CSSetConstantBuffers(0, 1, &cb);
    context1->CSSetShaderResources(0, 3, in);
    context1->CSSetUnorderedAccessViews(0, 1, &out, nullptr);
    context1->Dispatch((static_cast<UINT>(focusW) + 7) / 8, (static_cast<UINT>(focusH) + 7) / 8, 1);
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShaderResources(0, 3, noIn);
    ++totals.depthResamples;
    return true;
}

// Eye `e`'s region of the game's targets, its focus view's of the twins, and the two views' tangents.
bool trace_mapping(int e, simqvfr::ViewMapping& m, simqvfr::ViewRegion& src, simqvfr::ViewRegion& dst) {
    if (!traceResampleTried) {
        traceResampleTried = true;
        if (!traceResample.initialize(device.Get()))
            simqvfr::log_line("acc api focus: the reflection resample couldn't be made: tracing passes drawn again as before");
    }
    if (!traceResample.ready())
        return false;
    const EyeFocus& ef = eyes[e];
    const simqvfr::ClipRemap& r = ef.now;
    const double xx = ef.proj[0], yy = ef.proj[5], zx = ef.proj[8], zy = ef.proj[9];
    if (!(xx > 0) || !(yy > 0) || !(r.a > 0) || !(r.c > 0))
        return false;
    m = simqvfr::ViewMapping{};
    const double eyeNdc[4] = {-1, 1, 1, -1};  // left, right, up, down
    for (int i = 0; i < 4; ++i) {
        const bool x = i < 2;
        m.eyeTan[i] = static_cast<float>(x ? (eyeNdc[i] - zx) / xx : (eyeNdc[i] - zy) / yy);
        m.focusTan[i] = static_cast<float>(x ? ((eyeNdc[i] - r.b) / r.a - zx) / xx : ((eyeNdc[i] - r.d) / r.c - zy) / yy);
    }
    m.rotation[0] = m.rotation[4] = m.rotation[8] = 1;
    float dmin[2], dsize[2];
    drawn_eye(e, dmin, dsize);  // (R2's cut: the eye's corner)
    src = {static_cast<int>(dmin[0]), static_cast<int>(dmin[1]), static_cast<int>(dsize[0]), static_cast<int>(dsize[1])};
    dst = {focus_x0(e), 0, focusW, focusH};
    return true;
}

PendingFilter pendingFilter;

unsigned long long pendingFilterFailed = 0;

bool trace_mapping(int e, simqvfr::ViewMapping& m, simqvfr::ViewRegion& src, simqvfr::ViewRegion& dst);

bool trace_ready_for(int e) {
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    return traceResample.ready() && trace_mapping(e, m, src, dst);
}

bool resample_traced_compute(int e, ID3D11UnorderedAccessView* const* game, ID3D11UnorderedAccessView* const* twin, int n,
                             ID3D11Texture2D* unfiltered) {
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    if (!trace_mapping(e, m, src, dst))
        return false;
    int done = 0;
    for (int i = 0; i < n; ++i) {
        if (!game[i])
            continue;
        ComPtr<ID3D11Resource> gr, tr;
        game[i]->GetResource(&gr);
        if (twin[i])
            twin[i]->GetResource(&tr);
        ComPtr<ID3D11Texture2D> gt, tt;
        if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
            return false;
        D3D11_TEXTURE2D_DESC gd{};
        gt->GetDesc(&gd);
        if (*size_class(gd.Width, gd.Height) != 'E' || !(gd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || gd.SampleDesc.Count != 1 ||
            gt == eyeTargets[0])
            return false;
        // The eye's filtered image, or (config.filterFromTrace) the tracing pass's own image of this frame, when it is of
        // the same format: the filter keeps a history, and what a history holds trails behind a moving head.
        if (config.traceHybrid && unfiltered) {
            const auto traceTwin = twinTextures.find(unfiltered);
            D3D11_TEXTURE2D_DESC a{}, b{};
            if (traceTwin != twinTextures.end() && traceTwin->second.texture) {
                traceTwin->second.texture->GetDesc(&a);
                tt->GetDesc(&b);
                if (a.Format == b.Format && a.Width == b.Width && a.Height == b.Height && traceTwin->second.texture != tt) {
                    const D3D11_BOX region = {static_cast<UINT>(focus_x0(e)), 0, 0, static_cast<UINT>(focus_x0(e) + focusW),
                                              static_cast<UINT>(focusH), 1};
                    if (!blur_reflections(e, traceTwin->second.texture.Get(), tt.Get())) {
                        simqvfr::copy_region(context1, tt.Get(), 0, region.left, 0, 0, traceTwin->second.texture.Get(), 0, &region, "api_focus.cpp:5198");
                        ++totals.filterCopies;
                    }
                    ++done;
                    continue;
                }
            }
        }
        ID3D11Texture2D* from = gt.Get();
        if (config.filterFromTrace && unfiltered) {
            D3D11_TEXTURE2D_DESC ud{};
            unfiltered->GetDesc(&ud);
            if (ud.Format == gd.Format && ud.Width == gd.Width && ud.Height == gd.Height) {
                from = unfiltered;
                ++totals.filterFromTrace;
            }
        }
        if (!depth_resample(e, from, tt.Get()) && !traceResample.resample(from, src, tt.Get(), dst, m))
            return false;
        ++done;
    }
    totals.traceComputeResamples += done ? 1 : 0;
    return done > 0;
}

bool resample_trace(int e, ID3D11RenderTargetView* game, ID3D11RenderTargetView* twin, bool ambient) {
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return false;
    D3D11_TEXTURE2D_DESC gd{};
    gt->GetDesc(&gd);
    if (!(gd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || gd.SampleDesc.Count != 1)
        return false;
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    if (!trace_mapping(e, m, src, dst) ||
        (!depth_resample(e, gt.Get(), tt.Get()) && !traceResample.resample_target(gt.Get(), src, tt.Get(), dst, m)))
        return false;
    if (ambient) {
        ++totals.aoResamples;
        if (aoResampleLogged < 2) {
            ++aoResampleLogged;
            simqvfr::logf("acc api focus: eye %d: the ambient occlusion pass not drawn again: the eye's image %dx%d resampled "
                          "into the focus view's %dx%d", e, src.width, src.height, dst.width, dst.height);
        }
        return true;
    }
    tracedTextures.insert(gr.Get());
    ++totals.traceResamples;
    if (traceResampleLogged < 2) {
        ++traceResampleLogged;
        simqvfr::logf("acc api focus: eye %d: a tracing pass (reflections) not traced again: the eye's image %dx%d resampled "
                      "into the focus view's %dx%d (tangents %.4f..%.4f x %.4f..%.4f of the eye's %.4f..%.4f x %.4f..%.4f)",
                      e, src.width, src.height, dst.width, dst.height, m.focusTan[0], m.focusTan[1], m.focusTan[3],
                      m.focusTan[2], m.eyeTan[0], m.eyeTan[1], m.eyeTan[3], m.eyeTan[2]);
    }
    return true;
}

// Colour x coverage over what is there: source + destination x (1 - source alpha).
ComPtr<ID3D11BlendState> overBlend;

ID3D11BlendState* over_blend() {
    if (!overBlend) {
        D3D11_BLEND_DESC d{};
        d.RenderTarget[0].BlendEnable = TRUE;
        d.RenderTarget[0].SrcBlend = d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlend = d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        d.RenderTarget[0].BlendOp = d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        d.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device->CreateBlendState(&d, &overBlend)))
            return nullptr;
    }
    return overBlend.Get();
}

// Eye `e`'s half-size bloom image (`game`, a float image half the eye pair's size) into its focus view's half-size
// region of the twin, smoothly. Other inputs are left alone.
unsigned bloomLogged = 0;

void resample_bloom(int e, ID3D11ShaderResourceView* game, ID3D11ShaderResourceView* twin) {
    ComPtr<ID3D11Resource> gr, tr;
    game->GetResource(&gr);
    twin->GetResource(&tr);
    ComPtr<ID3D11Texture2D> gt, tt;
    if (!gr || !tr || FAILED(gr.As(&gt)) || FAILED(tr.As(&tt)))
        return;
    D3D11_TEXTURE2D_DESC gd{}, td{};
    gt->GetDesc(&gd);
    tt->GetDesc(&td);
    if (*size_class(gd.Width, gd.Height) != 'H' || gd.Format != DXGI_FORMAT_R11G11B10_FLOAT || gd.SampleDesc.Count != 1 ||
        !(td.BindFlags & D3D11_BIND_RENDER_TARGET))
        return;
    simqvfr::ViewMapping m{};
    simqvfr::ViewRegion src, dst;
    if (!trace_mapping(e, m, src, dst))
        return;
    const EyeFocus& ef = eyes[e];
    // At periphery DLAA ACC's post chain works per eye in textures of its own, the right eye's at the corner too
    // (2026-11-24 12:36 dump: the right eye's bloom at 0 of its 1560x626 texture, and its tone pass reading the twin's
    // left slot): then the right eye's bloom is read and written at the corner.
    // Told apart by the textures themselves (with or without ACC's DLSS): the right eye's bloom in another texture than
    // the left's this frame is at its corner (DLSS off 12:40: the extra lights back in the right eye).
    static ID3D11Resource* leftBloom = nullptr;
    static uint64_t leftBloomFrame = ~0ull;
    if (e == 0) {
        leftBloom = gr.Get();
        leftBloomFrame = fs.frame;
    }
    // With ACC's DLSS on, the right eye's bloom reuses the left's pooled texture, at its corner as well (bb2d0cd held, and
    // baefe7e's texture test alone lost it, 12:49): per-eye DLSS outputs say the same.
    PeripheryDlaaEval two[2];
    periphery_dlaa_last_two(two);
    const bool perEyeDlss = acc_output_eye_size() && accDlssRunning && two[0].sequence && two[0].output != two[1].output;
    const bool corner = e == 1 && (perEyeDlss || (leftBloomFrame == fs.frame && leftBloom && leftBloom != gr.Get()));
    src = {corner ? 0 : static_cast<int>(halved(ef.eyeRectMin[0], 1)), 0, static_cast<int>(halved(ef.eyeSize[0], 1)),
           static_cast<int>(halved(ef.eyeSize[1], 1))};
    dst = {corner ? 0 : static_cast<int>(halved(focus_x0(e), 1)), 0, static_cast<int>(halved(focusW, 1)),
           static_cast<int>(halved(focusH, 1))};
    if (!traceResample.resample_target(gt.Get(), src, tt.Get(), dst, m))
        return;
    ++totals.bloomResamples;
    if (bloomLogged < 2) {
        ++bloomLogged;
        simqvfr::logf("acc api focus: eye %d: the tone mapping pass's bloom for the focus view from the eye's bloom image "
                      "(%dx%d at %d of a %ux%u texture) resampled into %dx%d", e, src.width, src.height, src.x, gd.Width, gd.Height,
                      dst.width, dst.height);
    }
}

}  // namespace api_focus_impl

}  // namespace acc
