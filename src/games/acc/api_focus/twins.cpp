// ACC's API route: focus-size twins of UE's eye-size textures, with views made like the game's.

#include "games/acc/api_focus/twins.h"

#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <cstdint>

#include "log.h"
#include "games/acc/periphery_dlaa.h"
#include "games/acc/api_focus/batch.h"
#include "games/acc/api_focus/cut_bindings.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"
#include "games/acc/api_focus/tone.h"

namespace acc {

namespace api_focus_impl {

// ---- Twins of UE's eye-size textures, and views made like the game's ----------------------------------------------

// The eye pair's target size (the Views' BufferSize): the largest side-by-side pair seen. ACC also draws two-eye at
// half size (3464x1392 targets, 1731x1391 per eye), and a half-size View taken for the left eye made its focus box
// half size in some frames (2026-11-15 08:56).
float eyeBuffer[2] = {0, 0};

int cut_buffer_dim(int axis) { return static_cast<int>(eyeBuffer[axis] + 0.5f); }

// ACC's DLSS writes an image no taller than the eyes' targets (periphery DLAA): its post chain runs at the eyes' size.
bool acc_output_eye_size() {
    const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
    return ev.sequence && ev.outputSize[1] && eyeBuffer[1] > 0 && ev.outputSize[1] <= eyeBuffer[1] + 0.5f;
}

std::unordered_map<ID3D11Resource*, TwinTexture> twinTextures;

// UE's HZB (one 2048x2048 R16F chain of 11 mips per eye, built by compute from the eye depth between the prepass and
// the base pass, read by AO and SSR; 2026-11-15 10:39 census): game textures a per-eye dispatch with no View wrote,
// twinned at their own size and mips (the focus view's HZB in their top-left, at the eye's 2:1 scale), with the eye
// they belong to.
PtrMap<ID3D11Resource*, int> mipTwinEye;

UINT hzbSize[2] = {0, 0};  // the HZB's size (its UV factors: view size / (2 x size))

// The twin of game texture `r`, made at the pair's size if `r` is a texture of the eye pair's size (or at its own size
// and mips: an HZB). Null: not one.
ID3D11Texture2D* twin_texture(ID3D11Resource* r) {
    if (!r || !focusW || !(eyeBuffer[0] > 0))
        return nullptr;
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return nullptr;
    D3D11_TEXTURE2D_DESC d{};
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    bool full = std::fabs(static_cast<float>(d.Width) - eyeBuffer[0]) < 0.5f &&
                std::fabs(static_cast<float>(d.Height) - eyeBuffer[1]) < 0.5f;
    // At periphery DLAA ACC's post chain also draws into output-pair targets, two eyes side by side with no gap
    // (3114x1250 for 1557x1250 eyes in 3120x1252 eye targets, 2026-11-24 11:26 census): the eye pair's twin too.
    if (!full && acc_output_eye_size()) {
        const PeripheryDlaaEval ev = periphery_dlaa_last_eval();
        full = ev.eyeOutput[0] && d.Width == 2 * ev.eyeOutput[0] && d.Height == ev.eyeOutput[1];
    }
    // Without periphery DLAA too (acc_tone_no_gap_target): ACC's final image at two eyes' width with no gap (AA at TAA:
    // 6186x2484 for 3093x2484 eyes in 6192x2484 targets, 2026-12-02 accset2 capture 20327), from the eyes' own size.
    if (!full && fixToneNoGap.load(std::memory_order_relaxed) && eyes[0].valid)
        full = pc::no_gap_pair(d.Width, d.Height, eyes[0].eyeSize[0], eyes[0].eyeSize[1]);
    // UE's half-size targets (3464x1392 of 6928x2784) and the quarter and eighth ones (1732x696: ACC's AO works a
    // level lower in the pits and the garage, 2026-11-15 13:14): the per-eye passes' lower-resolution work.
    int level = 0;
    for (int k = 1; k <= 3 && config.eyePasses && !level; ++k)
        if (std::fabs(static_cast<float>(d.Width << k) - eyeBuffer[0]) < 0.5f &&
            std::fabs(static_cast<float>(d.Height << k) - eyeBuffer[1]) < 0.5f)
            level = k;
    const bool half = level > 0;
    const bool same = !full && !half && mipTwinEye.count(r) != 0;
    if ((!full && !half && !same) || d.SampleDesc.Count != 1)
        return nullptr;
    TwinTexture& t = twinTextures[r];
    if (t.texture && std::memcmp(&t.game, &d, sizeof(d)) == 0)
        return t.texture.Get();
    t = TwinTexture{};
    t.game = d;
    D3D11_TEXTURE2D_DESC td = d;
    if (!same) {
        td.Width = static_cast<UINT>((pair_buffer_width() + (1 << level) - 1) >> level);
        td.Height = static_cast<UINT>((pair_buffer_height() + (1 << level) - 1) >> level);
        td.MipLevels = 1;
    }
    td.MiscFlags &= ~static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                       D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GENERATE_MIPS);
    if (FAILED(device->CreateTexture2D(&td, nullptr, &t.texture))) {
        twinTextures.erase(r);
        return nullptr;
    }
    ++totals.twinTextures;
    if (const auto pc = pendingClears.find(r); pc != pendingClears.end()) {
        if (pc->second.frame == frame.load(std::memory_order_relaxed) && (td.BindFlags & D3D11_BIND_RENDER_TARGET)) {
            D3D11_RENDER_TARGET_VIEW_DESC vd = pc->second.view;
            vd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipSlice = 0;
            ComPtr<ID3D11RenderTargetView> v;
            if (SUCCEEDED(device->CreateRenderTargetView(t.texture.Get(), &vd, &v))) {
                context1->ClearRenderTargetView(v.Get(), pc->second.color);
                ++noteClearsReplayed;
                static unsigned clearLogged = 0;
                if (clearLogged++ < 8)
                    simqvfr::logf("acc api focus: frame %llu: a twin made after ACC cleared its texture (format %d): "
                                  "cleared now to %g %g %g %g",
                                  static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<int>(vd.Format),
                                  pc->second.color[0], pc->second.color[1], pc->second.color[2], pc->second.color[3]);
            }
        }
        pendingClears.erase(pc);
    }
    simqvfr::logf("acc api focus: a twin %ux%u (format %d, bind 0x%x) of UE's %ux%u", td.Width, td.Height,
                  static_cast<int>(td.Format), td.BindFlags, d.Width, d.Height);
    return t.texture.Get();
}

bool has_twin(ID3D11Resource* r) {
    const auto it = twinTextures.find(r);
    return it != twinTextures.end() && it->second.texture;
}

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
    // A view found with no twin is looked at again once ACC's output-pair targets are twinned (periphery DLAA): the right
    // eye's tone pass target was first seen before ACC's first DLSS evaluation and kept no twin (2026-11-24 11:48).
    // (also with acc_tone_no_gap_target as it is now: the fixes' A/B takes a no-gap target's twin away and back)
    const bool pairs = acc_output_eye_size() || fixToneNoGap.load(std::memory_order_relaxed);
    if (const auto it = map.find(view); it != map.end() && it->second.game == r.Get() &&
                                        (!it->second.twinOf || has_twin(r.Get())) && it->second.outputPair == pairs)
        return it->second.twin.Get();
    ID3D11Texture2D* twinTex = twin_texture(r.Get());
    auto& t = map[view];
    t.outputPair = pairs;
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
        if (SUCCEEDED(device->CreateDepthStencilView(tex, &d, &out)) && !(d.Flags & D3D11_DSV_READ_ONLY_DEPTH)) {
            simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuClear);
            context1->ClearDepthStencilView(out.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);  // reversed Z
        }
    });
}

ID3D11ShaderResourceView* fog_twin(ID3D11Resource* game);

ID3D11ShaderResourceView* twin_srv_2d(ID3D11ShaderResourceView* v);

// The twin of an eye-size texture's view, or of a fog volume's (filled for this frame on its first use).
ID3D11ShaderResourceView* twin_srv(ID3D11ShaderResourceView* v) {
    ID3D11ShaderResourceView* t = twin_srv_2d(v);
    if (t || fogVolumes.empty() || !v)
        return t;
    const auto it = srvTwins.find(v);  // twin_srv_2d noted the view's texture
    return it != srvTwins.end() && fogVolumes.count(it->second.game) ? fog_twin(it->second.game) : nullptr;
}

ID3D11ShaderResourceView* twin_srv_2d(ID3D11ShaderResourceView* v) {
    return twin_view_of(v, srvTwins, [](ID3D11ShaderResourceView* g, ID3D11Texture2D* tex, ComPtr<ID3D11ShaderResourceView>& out) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
            return;
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        if (td.MipLevels == 1) {  // an eye-size twin: one mip; an HZB twin keeps the view's mip range
            d.Texture2D.MostDetailedMip = 0;
            d.Texture2D.MipLevels = 1;
        }
        device->CreateShaderResourceView(tex, &d, &out);
    });
}

std::unordered_map<ID3D11UnorderedAccessView*, ViewTwin<ID3D11UnorderedAccessView>> uavTwins;

ID3D11UnorderedAccessView* twin_uav(ID3D11UnorderedAccessView* v) {
    return twin_view_of(v, uavTwins, [](ID3D11UnorderedAccessView* g, ID3D11Texture2D* tex, ComPtr<ID3D11UnorderedAccessView>& out) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        g->GetDesc(&d);
        if (d.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D)
            return;
        D3D11_TEXTURE2D_DESC td{};
        tex->GetDesc(&td);
        if (td.MipLevels == 1)  // an HZB twin keeps the view's mip (UE writes its chain mip by mip)
            d.Texture2D.MipSlice = 0;
        device->CreateUnorderedAccessView(tex, &d, &out);
    });
}

ComPtr<ID3D11ComputeShader> fogResample;

ComPtr<ID3D11Buffer> fogResampleParams;

ComPtr<ID3D11SamplerState> fogSampler;

// A 3D texture a per-eye compute pass wrote (its View among the constant buffers): that eye's fog volume.
void note_fog_volume(ID3D11UnorderedAccessView* uav, int eye) {
    if (!uav || (eye != 0 && eye != 1))
        return;
    ComPtr<ID3D11Resource> r;
    uav->GetResource(&r);
    D3D11_RESOURCE_DIMENSION dim{};
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE3D)
        return;
    D3D11_TEXTURE3D_DESC d{};
    static_cast<ID3D11Texture3D*>(r.Get())->GetDesc(&d);
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        return;
    const bool first = fogVolumes.empty();
    if (!fogVolumes.count(r.Get()))
        ++fogVolumesSerial;
    FogVolume& f = fogVolumes[r.Get()];
    if (f.twin && std::memcmp(&f.game, &d, sizeof(d)) != 0)
        f = FogVolume{};
    f.eye = eye;
    f.game = d;
    if (!cutPhase) {  // ACC's grid (the value map's fog pairs; the cut's are set by cut_fog)
        fogGrid[0] = d.Width;
        fogGrid[1] = d.Height;
    }
    if (first)
        simqvfr::logf("acc api focus: fog volumes %ux%ux%u (format %d): each focus view's a twin resampled from its eye's",
                      d.Width, d.Height, d.Depth, static_cast<int>(d.Format));
}

// The focus view's fog volume for game volume `game`, filled from it once a frame: the eye's froxels over the
// focus box, the same depth slices. Null: not makeable (the eye's own volume stays bound).
ID3D11ShaderResourceView* fog_twin(ID3D11Resource* game) {
    if (!fogVolumes.count(game))
        ++fogVolumesSerial;
    FogVolume& f = fogVolumes[game];
    const EyeFocus& ef = eyes[f.eye];
    if (!ef.valid || !focusW)
        return nullptr;
    if (!fogResample) {
        static const char kCs[] = R"(
Texture3D<float4> Source : register(t0);
RWTexture3D<float4> Target : register(u0);
SamplerState Linear : register(s0);
cbuffer Box : register(b0) { float4 UvScaleBias; float4 SizeAndInvSize; };  // eye volume UV = focus UV x scale + bias
[numthreads(4, 4, 4)] void main(uint3 id : SV_DispatchThreadID) {
    if (any(id >= (uint3)SizeAndInvSize.xyz))
        return;
    float3 uvw = (id + 0.5) / SizeAndInvSize.xyz;
    Target[id] = Source.SampleLevel(Linear, float3(uvw.xy * UvScaleBias.xy + UvScaleBias.zw, uvw.z), 0);
}
)";
        ComPtr<ID3DBlob> code, errors;
        const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, "acc_fog_resample", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &errors)) ||
            FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &fogResample)) ||
            FAILED(device->CreateBuffer(&bd, nullptr, &fogResampleParams)) || FAILED(device->CreateSamplerState(&sd, &fogSampler))) {
            fogResample.Reset();
            return nullptr;
        }
    }
    const UINT tw = static_cast<UINT>((focusW + 7) / 8), th = static_cast<UINT>((focusH + 7) / 8);
    // Made again when the focus size it was made for isn't this phase's: made at the shown size (the post set swapped
    // in on a level's first frame) and filled at the drawn size, the froxels beyond were never written and the fog
    // draw read them: the orange (left) and black (right) block on first load (dump 4053, 2026-11-25 analysis).
    if (f.twin) {
        D3D11_TEXTURE3D_DESC cur{};
        f.twin->GetDesc(&cur);
        if (cur.Width != tw || cur.Height != th) {
            // [experiment] acc_rt_fog_twin_keep: the twin at the other size kept, swapped back in and filled again below
            // exactly as a new one would be (the same dispatch over every froxel, the same parameters, from the same
            // source volume): it holds what the old way's new twin would. Filled again on the immediate context only
            // when no recorded two-eye list still to run can read it: those lists hold this frame's draws only (each
            // frame's first hook runs the last frame's), and a twin is bound only in a frame it was filled in (the fill
            // comes first at each frame's first use), so one last filled before this frame, or no list open, is unread.
            const bool keep = rt_fog_keep();
            bool swapped = false;
            if (keep && f.alt) {
                D3D11_TEXTURE3D_DESC ad{};
                f.alt->GetDesc(&ad);
                const bool unread = !batch_open() || f.altFilled == ~0ull || f.altFilled < hook_frame();
                if (ad.Width == tw && ad.Height == th && unread) {
                    std::swap(f.twin, f.alt);
                    std::swap(f.twinSrv, f.altSrv);
                    std::swap(f.twinUav, f.altUav);
                    std::swap(f.twinFilled, f.altFilled);
                    swapped = true;
                    ++rtw.fogKept;
                    phase5_use(5);
                }
            }
            if (!swapped) {
                // (2026-12-03: 6583 of these lines in one run, the size alternating twice per eye a frame: the first
                // few, then the count in "acc rt fog twins:")
                static unsigned remakesLogged = 0;
                if (remakesLogged < 8) {
                    ++remakesLogged;
                    simqvfr::logf("acc api focus: eye %d's fog twin %ux%u made again at %ux%u (focus %dx%d%s)%s", f.eye,
                                  cur.Width, cur.Height, tw, th, focusW, focusH, postPhase ? ", post set in" : "",
                                  remakesLogged == 8 ? "; from here on counted only (\"acc rt fog twins:\")" : "");
                }
                if (keep) {  // the one at this size kept for when the size comes back
                    f.alt = std::move(f.twin);
                    f.altSrv = std::move(f.twinSrv);
                    f.altUav = std::move(f.twinUav);
                    f.altFilled = f.twinFilled;
                } else {
                    f.alt.Reset();
                    f.altSrv.Reset();
                    f.altUav.Reset();
                    f.altFilled = ~0ull;
                }
                f.twin.Reset();
                f.twinSrv.Reset();
                f.twinUav.Reset();
                f.twinFilled = ~0ull;
            }
            f.resampled = ~0ull;  // (filled again below, kept or new)
        }
    }
    if (!f.twin) {
        D3D11_TEXTURE3D_DESC td = f.game;
        td.Width = tw;
        td.Height = th;
        td.MipLevels = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        td.CPUAccessFlags = 0;
        td.MiscFlags = 0;
        if (FAILED(device->CreateTexture3D(&td, nullptr, &f.twin)) ||
            FAILED(device->CreateShaderResourceView(f.twin.Get(), nullptr, &f.twinSrv)) ||
            FAILED(device->CreateUnorderedAccessView(f.twin.Get(), nullptr, &f.twinUav)) ||
            FAILED(device->CreateShaderResourceView(game, nullptr, &f.gameSrv))) {
            f.twin.Reset();
            return nullptr;
        }
        ++totals.fogTwins;
        ++rtw.fogMade;
    }
    const uint64_t now = frame.load(std::memory_order_relaxed);
    if (f.resampled == now)
        return f.twinSrv.Get();
    f.resampled = now;
    f.twinFilled = now;
    // Focus UV (0-1 over the focus view) to the eye's: the clip remap backwards; then onto the eye's volume, whose
    // froxels cover (froxels x 8) pixels, a little more than the view.
    // (R2's cut: the cut Views' fog factors are 1 / the cut's size, so the eye's volume spans the cut eye: 1 each way)
    // (d5619f6 leaves the fog whole under the cut: its volume follows the full eye again)
    // (2026-11-26: with the fog following the cut, ACC's volume isn't written: the cut's volume is the eye's fog, over the
    // cut eye's pixels at its own grid)
    const bool cutFog = f.cut && f.cutWritten == frame.load(std::memory_order_relaxed);
    const double ex = cutFog ? cutW_() / (cutFogGrid[0] * 8.0) : ef.eyeSize[0] / (f.game.Width * 8.0),
                 ey = cutFog ? cutH_() / (cutFogGrid[1] * 8.0) : ef.eyeSize[1] / (f.game.Height * 8.0);
    const float params[8] = {static_cast<float>(ex / ef.now.a), static_cast<float>(ey / ef.now.c),
                             static_cast<float>(ex * (0.5 - (1 + ef.now.b) / (2 * ef.now.a))),
                             static_cast<float>(ey * (0.5 - (1 - ef.now.d) / (2 * ef.now.c))),
                             static_cast<float>(tw), static_cast<float>(th), static_cast<float>(f.game.Depth), 0};
    if (!ab_no_uploads())
        context1->UpdateSubresource(fogResampleParams.Get(), 0, nullptr, params, 0, 0);
    // The game's compute state off around it (its volume may still be bound for writing there) and back after.
    ComPtr<ID3D11ComputeShader> oldCs;
    ID3D11ClassInstance* oldInstances[256] = {};
    UINT oldInstanceCount = 256;
    context1->CSGetShader(&oldCs, oldInstances, &oldInstanceCount);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    ID3D11UnorderedAccessView* oldUavs[8] = {};
    ID3D11Buffer* oldCb = nullptr;
    ID3D11SamplerState* oldSampler = nullptr;
    context1->CSGetShaderResources(0, 1, &oldSrv);
    context1->CSGetUnorderedAccessViews(0, 8, oldUavs);
    context1->CSGetConstantBuffers(0, 1, &oldCb);
    context1->CSGetSamplers(0, 1, &oldSampler);
    ID3D11UnorderedAccessView* uavs[8] = {f.twinUav.Get()};
    ID3D11ShaderResourceView* s0 = cutFog ? f.cutSrv.Get() : f.gameSrv.Get();
    ID3D11Buffer* b0 = fogResampleParams.Get();
    ID3D11SamplerState* sm = fogSampler.Get();
    context1->CSSetShader(fogResample.Get(), nullptr, 0);
    context1->CSSetUnorderedAccessViews(0, 8, uavs, nullptr);
    context1->CSSetShaderResources(0, 1, &s0);
    context1->CSSetConstantBuffers(0, 1, &b0);
    context1->CSSetSamplers(0, 1, &sm);
    {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuFog);
        context1->Dispatch((tw + 3) / 4, (th + 3) / 4, (f.game.Depth + 3) / 4);
    }
    ID3D11UnorderedAccessView* none[8] = {};
    context1->CSSetUnorderedAccessViews(0, 8, none, nullptr);
    context1->CSSetShader(oldCs.Get(), oldInstances, oldInstanceCount);
    context1->CSSetShaderResources(0, 1, &oldSrv);
    const UINT keep[8] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    context1->CSSetUnorderedAccessViews(0, 8, oldUavs, keep);
    context1->CSSetConstantBuffers(0, 1, &oldCb);
    context1->CSSetSamplers(0, 1, &oldSampler);
    for (UINT i = 0; i < oldInstanceCount; ++i)
        if (oldInstances[i])
            oldInstances[i]->Release();
    if (oldSrv)
        oldSrv->Release();
    for (ID3D11UnorderedAccessView* u : oldUavs)
        if (u)
            u->Release();
    if (oldCb)
        oldCb->Release();
    if (oldSampler)
        oldSampler->Release();
    ++totals.fogResamples;
    return f.twinSrv.Get();
}

void on_clear_depth(ID3D11DeviceContext*, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil) {
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    new_frame_if_needed();
    sticky_flush(kStickyClear);
    state_put_back(kSoClear);
    if (room_census_now())
        room_census_cleared(dsv);
    struct BeginAtEnd {
        ID3D11DepthStencilView* v;
        ~BeginAtEnd() {
            if (config.gpuGame && gpuTimer.sampling())
                begin_game_piece(context1.Get(), kGpuGameClear, "depth " + target_label(v));
        }
    } beginAtEnd{dsv};
    flush_batch(2);
    if (frame_ab_off())
        return;
    ComPtr<ID3D11Resource> r;
    dsv->GetResource(&r);
    if (!has_twin(r.Get()))
        return;
    if (ID3D11DepthStencilView* t = twin_dsv(dsv)) {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuClear);
        context1->ClearDepthStencilView(t, flags, depth, stencil);
    }
}

void on_clear_target(ID3D11DeviceContext*, ID3D11RenderTargetView* rtv, const FLOAT* color) {
    std::lock_guard guard(mutex);
    ObserverClock clock(windowObserverMs);
    new_frame_if_needed();
    sticky_flush(kStickyClear);
    state_put_back(kSoClear);
    if (room_census_now())
        room_census_cleared(rtv);
    struct BeginAtEnd {
        ID3D11RenderTargetView* v;
        ~BeginAtEnd() {
            if (config.gpuGame && gpuTimer.sampling())
                begin_game_piece(context1.Get(), kGpuGameClear, "colour " + target_label(v));
        }
    } beginAtEnd{rtv};
    flush_batch(2);
    if (frame_ab_off())
        return;
    ComPtr<ID3D11Resource> r;
    rtv->GetResource(&r);
    if (!has_twin(r.Get())) {
        PendingClear& pc = pendingClears[r.Get()];
        pc.frame = frame.load(std::memory_order_relaxed);
        std::memcpy(pc.color, color, sizeof(pc.color));
        rtv->GetDesc(&pc.view);
        ++noteClearsNoTwin;
        if (pendingClears.size() > 256)
            pendingClears.clear();
        return;
    }
    if (ID3D11RenderTargetView* t = twin_rtv(rtv)) {
        simqvfr::D3D11SectionTimer::Scope timed(gpuTimer, context1.Get(), kGpuClear);
        context1->ClearRenderTargetView(t, color);
    }
}

}  // namespace api_focus_impl

}  // namespace acc
