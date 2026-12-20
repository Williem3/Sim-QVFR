// Assetto Corsa's mod, 0.9.13: the look probe (mod_look_logic.h says what it measures; ac_look_probe, ini only, off by
// default: nothing here runs, nothing is made or asked without it). Built with the SDK alone: the pictures saved through
// SqvfrHost::save_region, the dispatches seen through the core's dispatch observer.
//
// Its GPU work, on its own deferred context (the game's state put back by ExecuteCommandList): one compute dispatch a
// grid (kLookGridW x kLookGridH points, Load at each point's centre; sample 0 of a multisampled texture) into a small
// float texture, copied to a staging texture read back frames later without waiting. A final without a shader-resource
// bind is copied whole into a texture of the mod's first.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

constexpr char kLookShaders[] = R"(
cbuffer C : register(b0) {
    int4 rect;  // x, y, w, h of the texture
    int4 grid;  // points across, down; x: 1 sRGB-encode (an sRGB view decoded the stored values)
};
Texture2D<float4> flat : register(t0);
Texture2DMS<float4> ms : register(t1);
RWTexture2D<float4> outGrid : register(u0);
float3 Enc(float3 c) {
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055;
}
int2 At(uint2 id) { return rect.xy + int2((float2(id) + 0.5) * float2(rect.zw) / float2(grid.xy)); }
[numthreads(8, 8, 1)]
void Flat(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.x || id.y >= (uint)grid.y) return;
    float4 c = flat.Load(int3(At(id.xy), 0));
    if (grid.z != 0) c.rgb = Enc(c.rgb);
    outGrid[id.xy] = c;
}
[numthreads(8, 8, 1)]
void Ms(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)grid.x || id.y >= (uint)grid.y) return;
    outGrid[id.xy] = ms.Load(At(id.xy), 0);
}
)";

enum LookKind { kLookFinal = 0, kLookScene = 1, kLookWhole = 2, kLookSmall = 3, kLookBright = 4 };
// The session's spreads (lookS_[eye][k]).
enum LookNum {
    kNFinalMean,
    kNFinalMedian,
    kNFinalP95,
    kNFinalP99,
    kNClipped,
    kNCrushed,
    kNSaturation,
    kNTopMean,
    kNTopClipped,
    kNBottomMean,
    kNSceneMean,
    kNSceneMedian,
    kNSceneP99,
    kNSceneMax,
    kNFinalOverScene,
    kNWholeOverEye,
    kNCount
};
const char* const kNumName[kNCount] = {
    "final mean",        "final median",      "final p95",     "final p99",
    "clipped share",     "crushed share",     "saturation",    "top third mean",
    "top third clipped", "bottom third mean", "scene mean",    "scene median",
    "scene p99",         "scene max",         "final / scene", "whole target / eye's part"};

template <class T>
void let_go(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// The shader-readable format of a colour texture (`rtv` the format the game drew it with, for a typeless one) and
// whether the values read are sRGB-decoded (the grid encodes them back: the stored codes).
DXGI_FORMAT look_view_format(DXGI_FORMAT tex, DXGI_FORMAT rtv, bool& srgb) {
    srgb = false;
    switch (tex) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
            return tex;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            srgb = true;
            return tex;
        case DXGI_FORMAT_R32_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
            return DXGI_FORMAT_R16_FLOAT;
        default:
            (void)rtv;
            return DXGI_FORMAT_UNKNOWN;
    }
}

std::string look_hash(bool identified, uint64_t hash) {
    if (!identified) return "<unknown>";
    char name[17];
    sqvfr::multi_view_shader_name(hash, name);
    return name;
}

}  // namespace

bool W0::look_tools() {
    if (lookTried_) return lookToolsOk_;
    lookTried_ = true;
    const auto make = [&](const char* entry, ID3D11ComputeShader** cs) {
        ID3DBlob *code = nullptr, *errors = nullptr;
        const bool ok =
            SUCCEEDED(D3DCompile(kLookShaders, sizeof(kLookShaders) - 1, "ac_look", nullptr, nullptr, entry, "cs_5_0",
                                 0, 0, &code, &errors)) &&
            code &&
            SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, cs));
        let_go(code);
        let_go(errors);
        return ok;
    };
    const D3D11_BUFFER_DESC cb = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    lookToolsOk_ = device_ && make("Flat", &lookCsFlat_) && make("Ms", &lookCsMs_) &&
                   SUCCEEDED(device_->CreateBuffer(&cb, nullptr, &lookCb_)) &&
                   SUCCEEDED(device_->CreateDeferredContext(0, &lookDeferred_));
    if (!lookToolsOk_)
        log("ac look: the probe's shaders or deferred context couldn't be made: no look numbers this session");
    return lookToolsOk_;
}

void W0::look_session_start() {
    lookT_ = LookTally();
    lookT_.on = lookSettings_.on;
    lookT_.stock = stock_.load();
    for (auto& eye : lookS_)
        for (LookSpread& s : eye) s = LookSpread();
    lookSamples_.clear();
    lookWinFinal_.assign(kLookFlickerFrames, std::numeric_limits<double>::quiet_NaN());
    lookWinScene_ = lookWinFinal_;
    lookWindowStart_ = 0;
    lookWindows_ = lookWindowsIncomplete_ = 0;
    lookWinFinalSd_ = lookWinSceneSd_ = lookWinFinalAlt_ = lookWinSceneAlt_ = lookWinFinalStep_ = lookWinSceneStep_ =
        LookSpread();
    lookFinal_[0] = lookFinal_[1] = nullptr;
    lookSampleFrame_ = lookFlickerFrame_ = lookSmallPending_ = lookBrightPending_ = false;
    lookCamFrame_[0] = lookCamFrame_[1] = lookCamPrevFrame_ = UINT64_MAX;
    lookCamTaken_ = false;
    lookSaveAt_ = kLookStillAfter;
    lookSaveNow_ = lookSaveStill_ = false;
    lookSaves_ = 0;
    lookFocusSaveFrame_ = UINT64_MAX;
    lookWidenedCache_.clear();
    lookDerived_.clear();
    lookDispatches_ = lookDispatchesWidened_ = lookSmallWidened_ = 0;
    lookReaders_.clear();
    lookReaderCounts_.clear();
    if (!lookSettings_.on) return;
    log(printf_string(
        "ac look: on (ac_look_probe 1, session %u, %s): per eye every %llu scene frames, a %ux%u grid of its final (as "
        "stored) and of its scene colour before the post (sample 0 of the multisampled scene over the eye's part%s), "
        "the post's small float targets and W4's brightness target when named; eye 0's final and scene means every "
        "frame of a %llu-frame window every %llu frames (the flicker); eye 0's final, scene%s saved at the first still "
        "moment after scene frame %llu and %llu frames later; the dispatches and draws reading the widened targets "
        "counted. Its cost a sample: one compute dispatch and a %u KB read-back a grid (never waited for)",
        sessions_,
        stock_.load() ? "the stock launch: QVFR not started, the game at its own size"
                      : printf_string("QVFR, the eye offered %ux%u", offeredW_.load(), offeredH_.load()).c_str(),
        static_cast<unsigned long long>(kLookEvery), kLookGridW, kLookGridH,
        stock_.load() ? "" : "; and over the whole widened target", static_cast<unsigned long long>(kLookFlickerFrames),
        static_cast<unsigned long long>(kLookFlickerEvery), stock_.load() ? "" : " and focus picture",
        static_cast<unsigned long long>(kLookStillAfter), static_cast<unsigned long long>(kLookSecondSave),
        kLookGridW * kLookGridH * 16 / 1024));
}

void W0::look_session_end() {
    if (!lookSettings_.on) return;
    // (reads still waiting are dropped: no D3D11 call here but releases)
    lookT_.dropped += lookReads_.size();
    for (LookRead& r : lookReads_) lookFree_.push_back(r.slot);
    lookReads_.clear();
    if (lookWindowStart_) {  // (a window the session ended in, or whose reads never all came back)
        ++lookWindowsIncomplete_;
        log(
            printf_string("ac look flicker (session %u, scene frames %llu..%llu): the session ended before its frames "
                          "were all read back: not judged",
                          sessions_, static_cast<unsigned long long>(lookWindowStart_),
                          static_cast<unsigned long long>(lookWindowStart_ + kLookFlickerFrames - 1)));
        lookWindowStart_ = 0;
    }
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    for (int e = 0; e < 2; ++e) {
        std::string text;
        for (int k = 0; k < kNCount; ++k) {
            const LookSpread& s = lookS_[e][k];
            if (!s.n) continue;
            text += printf_string("%s%s %s", text.empty() ? "" : "; ", kNumName[k], s.text("%.4g").c_str());
        }
        log(printf_string("ac look summary (session %u, eye %d, %s, %llu samples): %s", sessions_, e,
                          lookT_.stock ? "stock" : "QVFR", u(lookS_[e][kNFinalMean].n),
                          text.empty() ? "no sample came back" : text.c_str()));
    }
    log(printf_string(
        "ac look flicker summary (session %u, eye 0, %llu windows of %llu frames, %llu incomplete): the "
        "final's mean: largest change %s, sd %s, alternations %s; the scene's mean: largest change %s, sd "
        "%s, alternations %s (a still view: the final flickering while the scene doesn't points at the "
        "post; both, at something before it)",
        sessions_, u(lookWindows_), u(kLookFlickerFrames), u(lookWindowsIncomplete_),
        lookWinFinalStep_.text("%.3g").c_str(), lookWinFinalSd_.text("%.3g").c_str(),
        lookWinFinalAlt_.text("%.3g").c_str(), lookWinSceneStep_.text("%.3g").c_str(),
        lookWinSceneSd_.text("%.3g").c_str(), lookWinSceneAlt_.text("%.3g").c_str()));
    std::string readers;
    for (size_t i = 0; i < lookReaders_.size(); ++i)
        readers += printf_string("%s%s x%llu", i ? "; " : "", lookReaders_[i].c_str(), u(lookReaderCounts_[i]));
    log(printf_string(
        "ac look readers (session %u): compute dispatches %llu, %llu with a widened texture (or one made "
        "from it this frame) bound as a shader resource or UAV; draws into a target under %u wide reading "
        "a widened texture or one made from it this frame %llu; GenerateMips: not observable (the SDK has "
        "no observer for it: not counted); the first distinct ones: %s",
        sessions_, u(lookDispatches_), u(lookDispatchesWidened_), kLookSmallW, u(lookSmallWidened_),
        readers.empty() ? "none" : readers.c_str()));
    lookT_.windows = lookWindows_;
    bool pass = false;
    log(look_gate(lookT_, pass) + printf_string(" [session %u]", sessions_));
    log(look_gate_control(pass));
    for (LookSlot& s : lookFree_) {
        let_go(s.uav);
        let_go(s.out);
        let_go(s.staging);
    }
    lookFree_.clear();
    lookSamples_.clear();
    let_go(lookCsFlat_);
    let_go(lookCsMs_);
    let_go(lookCb_);
    let_go(lookDeferred_);
    let_go(lookCopy_);
    let_go(lookCamCopy_[0]);
    let_go(lookCamCopy_[1]);
    lookTried_ = lookToolsOk_ = false;
}

bool W0::look_widened(void* resource) {
    if (!resource) return false;
    if (const auto it = lookWidenedCache_.find(resource); it != lookWidenedCache_.end()) return it->second;
    const bool w = widened_of(resource).widened ||
                   std::find(lookDerived_.begin(), lookDerived_.end(), resource) != lookDerived_.end();
    lookWidenedCache_[resource] = w;
    return w;
}

void W0::look_reader(const std::string& key) {
    for (size_t i = 0; i < lookReaders_.size(); ++i)
        if (lookReaders_[i] == key) {
            ++lookReaderCounts_[i];
            return;
        }
    if (lookReaders_.size() < 8) {
        lookReaders_.push_back(key);
        lookReaderCounts_.push_back(1);
    }
}

void W0::look_frame_begin(ID3D11DeviceContext* context) {
    if (!lookSettings_.on) return;
    lookWidenedCache_.clear();
    lookDerived_.clear();
    lookSmallThisFrame_ = 0;
    lookSmallPending_ = lookBrightPending_ = false;
    lookCamTaken_ = false;
    lookFinal_[0] = lookFinal_[1] = nullptr;
    lookSceneFrame_ = counts_.sceneFrames + 1;
    lookSampleFrame_ = lookSceneFrame_ % kLookEvery == 0;
    // (the windows from frame 601 on: never a sample frame, whose grid is finer, inside one)
    const uint64_t inWindow = (lookSceneFrame_ - 1) % kLookFlickerEvery;
    lookFlickerFrame_ = lookSceneFrame_ > kLookFlickerEvery && inWindow < kLookFlickerFrames;
    if (lookFlickerFrame_ && inWindow == 0) {
        lookWindowStart_ = lookSceneFrame_;
        std::fill(lookWinFinal_.begin(), lookWinFinal_.end(), std::numeric_limits<double>::quiet_NaN());
        std::fill(lookWinScene_.begin(), lookWinScene_.end(), std::numeric_limits<double>::quiet_NaN());
    }
    look_collect(context, false);
    // The focus picture of the frame before's save moment (the atlas's: W2's focus picture of eye 0's view).
    if (lookFocusSaveFrame_ != UINT64_MAX && current_ > lookFocusSaveFrame_) {
        lookFocusSaveFrame_ = UINT64_MAX;
        const int v = w2ViewOfEye_[0] & 1;
        if (w2FocusFinal_[v].tex && w2c_.composed) {
            const int32_t rect[4] = {0, 0, static_cast<int32_t>(w2FocusFinal_[v].w),
                                     static_cast<int32_t>(w2FocusFinal_[v].h)};
            const std::string tag = printf_string("ac-look-s%u-%d-focus-picture-view%d", sessions_, lookSaves_, v);
            const bool ok = sqvfr::save_region(host_, context, w2FocusFinal_[v].tex, rect, tag.c_str());
            log(
                printf_string("ac look save (session %u): the focus picture of view %d (%ux%u, what the compositor "
                              "shows in the box) %s as %s-<n>.png in %ls (the core's \"save %s\" line names the file); "
                              "the composed picture isn't the mod's to read (no public entry hands it over)",
                              sessions_, v, w2FocusFinal_[v].w, w2FocusFinal_[v].h, ok ? "queued" : "NOT queued",
                              tag.c_str(), host_ && host_->captures_dir ? host_->captures_dir() : L"?", tag.c_str()));
        }
    }
    // Stillness: the two cbCamera copies of consecutive frames read back (never waited for).
    if (lookSaveAt_ && lookSceneFrame_ >= lookSaveAt_ && !lookSaveNow_) {
        for (int k = 0; k < 2; ++k) {
            if (lookCamFrame_[k] == UINT64_MAX || current_ < lookCamFrame_[k] + 2 || !lookCamCopy_[k]) continue;
            D3D11_MAPPED_SUBRESOURCE m = {};
            const HRESULT hr = context->Map(lookCamCopy_[k], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr != S_OK || !m.pData) continue;
            float cam[52];
            std::memcpy(cam, m.pData, sizeof(cam));
            context->Unmap(lookCamCopy_[k], 0);
            if (lookCamPrevFrame_ != UINT64_MAX && lookCamFrame_[k] == lookCamPrevFrame_ + 1 &&
                look_camera_still(lookCamPrev_, cam)) {
                lookSaveNow_ = true;
                lookSaveStill_ = true;
            }
            std::memcpy(lookCamPrev_, cam, sizeof(cam));
            lookCamPrevFrame_ = lookCamFrame_[k];
            lookCamFrame_[k] = UINT64_MAX;
        }
        if (!lookSaveNow_ && lookSceneFrame_ >= lookSaveAt_ + kLookStillGiveUp) {
            lookSaveNow_ = true;  // (none still: saved anyway, said so)
            lookSaveStill_ = false;
        }
    }
}

void W0::look_targets(BindKind kind, DXGI_FORMAT rtvFormat) {
    if (!lookSettings_.on) return;
    const int e = tracker_.eye();
    if (tracker_.phase() == Phase::Post && kind == BindKind::Final8 && e >= 0 && e <= 1) {
        lookFinal_[e] = boundResource_;
        lookFinalFormat_[e] = rtvFormat;
        lookFinalW_[e] = boundW_;
        lookFinalH_[e] = boundH_;
    }
}

void W0::look_draw(ID3D11DeviceContext* context) {
    if (!lookSettings_.on) return;
    const int e = tracker_.eye();
    // cbCamera at eye 0's first scene draw, for stillness (from the save's frame on, until saved).
    if (boundKind_ == BindKind::Scene && e == 0 && !lookCamTaken_ && lookSaveAt_ &&
        lookSceneFrame_ + 2 >= lookSaveAt_ && !lookSaveNow_) {
        lookCamTaken_ = true;
        const int k = static_cast<int>(current_ & 1);
        ID3D11Buffer* cb = nullptr;
        context->VSGetConstantBuffers(0, 1, &cb);
        D3D11_BUFFER_DESC d = {};
        if (cb) cb->GetDesc(&d);
        if (cb && d.ByteWidth >= 52 * sizeof(float) && lookCamFrame_[k] == UINT64_MAX) {
            if (!lookCamCopy_[k]) {
                const D3D11_BUFFER_DESC sd = {52 * sizeof(float), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
                if (FAILED(device_->CreateBuffer(&sd, nullptr, &lookCamCopy_[k]))) lookCamCopy_[k] = nullptr;
            }
            if (lookCamCopy_[k]) {
                const D3D11_BOX box = {0, 0, 0, 52 * sizeof(float), 1, 1};
                context->CopySubresourceRegion(lookCamCopy_[k], 0, 0, 0, 0, cb, 0, &box);
                lookCamFrame_[k] = current_;
            }
        }
        let_go(cb);
    }
    if (boundKind_ == BindKind::Scene || !boundResource_) return;
    // The draw's reads: a widened texture (or one made from it this frame) makes its target one made from it.
    ID3D11ShaderResourceView* srvs[16] = {};
    context->PSGetShaderResources(0, 16, srvs);
    void* source = nullptr;
    for (ID3D11ShaderResourceView*& s : srvs) {
        if (s && !source) {
            ID3D11Resource* r = nullptr;
            s->GetResource(&r);
            if (look_widened(r)) source = r;
            let_go(r);  // (compared only)
        }
        let_go(s);
    }
    if (source) {
        if (std::find(lookDerived_.begin(), lookDerived_.end(), boundResource_) == lookDerived_.end()) {
            lookDerived_.push_back(boundResource_);
            lookWidenedCache_[boundResource_] = true;
        }
        if (boundW_ < kLookSmallW && boundW_ * 2 <= tracker_.width()) {  // (not an eye-size pass)
            ++lookSmallWidened_;
            ID3D11PixelShader* ps = nullptr;
            context->PSGetShader(&ps, nullptr, nullptr);
            const PsInfo* pi = ps ? &ps_info(ps) : nullptr;
            const Widened w = widened_of(source);
            look_reader(printf_string(
                "a draw (PS %s) into %ux%u %s reading %s", pi ? look_hash(pi->identified, pi->hash).c_str() : "none",
                boundW_, boundH_, format_name(boundFormat_).c_str(),
                w.widened ? printf_string("a widened %ux%u (asked %ux%u)", w.w, w.h, w.askedW, w.askedH).c_str()
                          : "a texture made from a widened one this frame"));
            let_go(ps);
        }
    }
    // Eye 0's post on a sample frame: a small float target written (an exposure or luminance measure), read after.
    lookSmallPending_ = lookSampleFrame_ && e == 0 && tracker_.phase() == Phase::Post && boundW_ < 64 && boundW_ &&
                        lookSmallThisFrame_ < 4 && boundSamples_ <= 1 && boundFormat_ != DXGI_FORMAT_R8G8B8A8_UNORM &&
                        boundFormat_ != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && boundFormat_ != DXGI_FORMAT_B8G8R8A8_UNORM;
    lookBrightPending_ = lookSampleFrame_ && e == 0 && tracker_.phase() == Phase::Post &&
                         w4Pass_[static_cast<int>(W4Role::Brightness)].seen &&
                         boundResource_ == w4Pass_[static_cast<int>(W4Role::Brightness)].target;
}

void W0::look_draw_after(ID3D11DeviceContext* context) {
    if (!lookSettings_.on || (!lookSmallPending_ && !lookBrightPending_)) return;
    const bool bright = lookBrightPending_;
    lookSmallPending_ = lookBrightPending_ = false;
    auto* res = static_cast<ID3D11Resource*>(boundResource_);
    if (!res) return;
    bool srgb = false;
    const DXGI_FORMAT vf = look_view_format(static_cast<DXGI_FORMAT>(boundFormat_), DXGI_FORMAT_UNKNOWN, srgb);
    const uint32_t rect[4] = {0, 0, boundW_, boundH_};
    const uint32_t gw = std::min<uint32_t>(16, boundW_), gh = std::min<uint32_t>(16, boundH_);
    if (look_grid(context, res, vf, rect, gw, gh, bright ? kLookBright : kLookSmall, 0,
                  printf_string("%ux%u %s", boundW_, boundH_, format_name(boundFormat_).c_str())) &&
        !bright)
        ++lookSmallThisFrame_;
}

// Eye e's scene is complete (its post's first draw): its scene colour before the post, the eye's part and the whole.
void W0::look_scene_end(ID3D11DeviceContext* context, int e) {
    if (!lookSettings_.on || e < 0 || e > 1 || !sceneResource_) return;
    const bool sample = lookSampleFrame_, flicker = lookFlickerFrame_ && e == 0;
    if (!sample && !flicker) return;
    auto* res = static_cast<ID3D11Resource*>(sceneResource_);
    ID3D11Texture2D* t = nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t) return;
    t->GetDesc(&d);
    t->Release();
    bool srgb = false;
    const DXGI_FORMAT vf = look_view_format(d.Format, DXGI_FORMAT_UNKNOWN, srgb);
    if (sceneWide_.widened) {  // (GetDesc answers the asked size for a widened texture: its real one is the core's)
        d.Width = sceneWide_.w;
        d.Height = sceneWide_.h;
    }
    const uint32_t eyeW = sceneWide_.widened ? sceneWide_.askedW : d.Width,
                   eyeH = sceneWide_.widened ? sceneWide_.askedH : d.Height;
    const uint32_t eyeRect[4] = {0, 0, std::min(eyeW, d.Width), std::min(eyeH, d.Height)};
    const uint32_t gw = sample ? kLookGridW : kLookGridW / 2, gh = sample ? kLookGridH : kLookGridH / 2;
    look_grid(context, res, vf, eyeRect, gw, gh, kLookScene, e,
              printf_string("%ux%u of %ux%u %s x%u", eyeRect[2], eyeRect[3], d.Width, d.Height,
                            format_name(d.Format).c_str(), d.SampleDesc.Count));
    if (sample && sceneWide_.widened) {
        const uint32_t whole[4] = {0, 0, d.Width, d.Height};
        look_grid(context, res, vf, whole, kLookGridW, kLookGridH, kLookWhole, e,
                  printf_string("%ux%u (the eye's part %ux%u)", d.Width, d.Height, eyeRect[2], eyeRect[3]));
        if (!lookReads_.empty()) {
            LookRead& r = lookReads_.back();
            std::memcpy(r.eyeRect, eyeRect, sizeof(eyeRect));
        }
    }
    if (sample) {
        LookSample s;
        s.sceneFrame = lookSceneFrame_;
        s.eye = e;
        s.wantWhole = sceneWide_.widened;
        s.sceneW = d.Width;
        s.sceneH = d.Height;
        s.eyeW = eyeRect[2];
        s.eyeH = eyeRect[3];
        lookSamples_.push_back(s);
    }
}

// Eye e's post is over (the next eye's start, the frame's end): its final read; the saves at their moment.
void W0::look_eye_end(ID3D11DeviceContext* context, int e) {
    if (!lookSettings_.on || e < 0 || e > 1 || !lookFinal_[e]) return;
    auto* res = static_cast<ID3D11Resource*>(lookFinal_[e]);
    const bool sample = lookSampleFrame_, flicker = lookFlickerFrame_ && e == 0;
    if (sample || flicker) {
        ID3D11Texture2D* t = nullptr;
        D3D11_TEXTURE2D_DESC d = {};
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            t->GetDesc(&d);
            t->Release();
            bool srgb = false;
            const DXGI_FORMAT vf = look_view_format(d.Format, lookFinalFormat_[e], srgb);
            const DXGI_FORMAT read =
                d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS || d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? vf : vf;
            const uint32_t rect[4] = {0, 0, d.Width, d.Height};
            const uint32_t gw = sample ? kLookGridW : kLookGridW / 2, gh = sample ? kLookGridH : kLookGridH / 2;
            look_grid(context, res, read, rect, gw, gh, kLookFinal, e,
                      printf_string("%ux%u %s", d.Width, d.Height, format_name(d.Format).c_str()));
        }
    }
    if (e != 0 || !lookSaveNow_ || lookSaves_ >= kLookSavesMax) return;
    lookSaveNow_ = false;
    ++lookSaves_;
    ++lookT_.saved;
    lookSaveAt_ = lookSaves_ < kLookSavesMax ? lookSceneFrame_ + kLookSecondSave : 0;
    const wchar_t* dir = host_ && host_->captures_dir ? host_->captures_dir() : L"?";
    const int32_t frect[4] = {0, 0, static_cast<int32_t>(lookFinalW_[0]), static_cast<int32_t>(lookFinalH_[0])};
    const std::string ftag = printf_string("ac-look-s%u-%d-final-eye0", sessions_, lookSaves_);
    const bool fok = sqvfr::save_region(host_, context, lookFinal_[0], frect, ftag.c_str());
    std::string sceneText = "no scene colour seen";
    bool sok = false;
    std::string stag;
    if (sceneResource_) {
        const uint32_t eyeW = sceneWide_.widened ? sceneWide_.askedW : tracker_.width(),
                       eyeH = sceneWide_.widened ? sceneWide_.askedH : tracker_.height();
        const int32_t srect[4] = {0, 0, static_cast<int32_t>(eyeW), static_cast<int32_t>(eyeH)};
        stag = printf_string("ac-look-s%u-%d-scene-eye0", sessions_, lookSaves_);
        sok = sqvfr::save_region(host_, context, sceneResource_, srect, stag.c_str());
        sceneText = printf_string(
            "its scene colour before the post over the eye's %ux%u (resolved, tone-mapped x / (1 "
            "+ x) per channel, sRGB-encoded: the core's simple mapping, not the game's) %s as "
            "%s-<n>.png",
            eyeW, eyeH, sok ? "queued" : "NOT queued", stag.c_str());
    }
    if (!stock_.load() && w2Settings_.on) lookFocusSaveFrame_ = current_;
    log(printf_string(
        "ac look save %d (session %u, scene frame %llu, %s): eye 0's final (%ux%u, as stored) %s as "
        "%s-<n>.png; %s; in %ls, at most 1024 pixels on the longer side (the core's \"save <tag>: "
        "written <path>\" line names each file)",
        lookSaves_, sessions_, static_cast<unsigned long long>(lookSceneFrame_),
        lookSaveStill_ ? "a still moment: cbCamera unchanged between two frames"
                       : printf_string("NOT still: no two frames' cbCamera alike in %llu frames, saved anyway",
                                       static_cast<unsigned long long>(kLookStillGiveUp))
                             .c_str(),
        lookFinalW_[0], lookFinalH_[0], fok ? "queued" : "NOT queued", ftag.c_str(), sceneText.c_str(), dir));
    lookCamPrevFrame_ = UINT64_MAX;
}

bool W0::look_grid(ID3D11DeviceContext* context, ID3D11Resource* res, DXGI_FORMAT viewFormat, const uint32_t (&rect)[4],
                   uint32_t gw, uint32_t gh, int kind, int eye, const std::string& what) {
    if (!res || viewFormat == DXGI_FORMAT_UNKNOWN || !gw || !gh || !rect[2] || !rect[3] || lookReads_.size() >= 192 ||
        !look_tools())
        return false;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) || !tex) return false;
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    const bool ms = d.SampleDesc.Count > 1;
    ID3D11Resource* src = res;
    if (!(d.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        if (ms) {
            tex->Release();
            return false;
        }
        // (a final OpenComposite only copies: copied whole into the mod's own first)
        D3D11_TEXTURE2D_DESC cd = d;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags = 0;
        cd.CPUAccessFlags = 0;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.MipLevels = 1;
        cd.ArraySize = 1;
        if (!lookCopy_ || std::memcmp(&cd, &lookCopyDesc_, sizeof(cd)) != 0) {
            let_go(lookCopy_);
            if (FAILED(device_->CreateTexture2D(&cd, nullptr, &lookCopy_))) lookCopy_ = nullptr;
            lookCopyDesc_ = cd;
        }
        if (!lookCopy_) {
            tex->Release();
            return false;
        }
        context->CopySubresourceRegion(lookCopy_, 0, 0, 0, 0, res, 0, nullptr);
        src = lookCopy_;
    }
    tex->Release();
    bool srgb = false;
    look_view_format(viewFormat, DXGI_FORMAT_UNKNOWN, srgb);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = viewFormat;
    sd.ViewDimension = ms ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    if (FAILED(device_->CreateShaderResourceView(src, &sd, &srv)) || !srv) return false;
    LookSlot slot;
    for (auto it = lookFree_.begin(); it != lookFree_.end(); ++it)
        if (it->gw == gw && it->gh == gh) {
            slot = *it;
            lookFree_.erase(it);
            break;
        }
    if (!slot.out) {
        D3D11_TEXTURE2D_DESC od = {
            gw, gh, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS,
            0,  0};
        bool ok = SUCCEEDED(device_->CreateTexture2D(&od, nullptr, &slot.out)) &&
                  SUCCEEDED(device_->CreateUnorderedAccessView(slot.out, nullptr, &slot.uav));
        od.Usage = D3D11_USAGE_STAGING;
        od.BindFlags = 0;
        od.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ok = ok && SUCCEEDED(device_->CreateTexture2D(&od, nullptr, &slot.staging));
        slot.gw = gw;
        slot.gh = gh;
        if (!ok) {
            let_go(slot.uav);
            let_go(slot.out);
            let_go(slot.staging);
            let_go(srv);
            return false;
        }
    }
    const int32_t k[8] = {static_cast<int32_t>(rect[0]),
                          static_cast<int32_t>(rect[1]),
                          static_cast<int32_t>(rect[2]),
                          static_cast<int32_t>(rect[3]),
                          static_cast<int32_t>(gw),
                          static_cast<int32_t>(gh),
                          srgb ? 1 : 0,
                          0};
    ID3D11DeviceContext* dc = lookDeferred_;
    dc->UpdateSubresource(lookCb_, 0, nullptr, k, 0, 0);
    dc->CSSetShader(ms ? lookCsMs_ : lookCsFlat_, nullptr, 0);
    dc->CSSetConstantBuffers(0, 1, &lookCb_);
    ID3D11ShaderResourceView* in[2] = {ms ? nullptr : srv, ms ? srv : nullptr};
    dc->CSSetShaderResources(0, 2, in);
    dc->CSSetUnorderedAccessViews(0, 1, &slot.uav, nullptr);
    dc->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);
    ID3D11ShaderResourceView* none[2] = {};
    ID3D11UnorderedAccessView* noUav = nullptr;
    dc->CSSetShaderResources(0, 2, none);
    dc->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
    dc->CopyResource(slot.staging, slot.out);
    ID3D11CommandList* list = nullptr;
    const bool done = SUCCEEDED(dc->FinishCommandList(FALSE, &list)) && list;
    if (done) {
        context->ExecuteCommandList(list, TRUE);
        list->Release();
    }
    let_go(srv);
    if (!done) {
        lookFree_.push_back(slot);
        return false;
    }
    LookRead r;
    r.slot = slot;
    r.kind = kind;
    r.eye = eye;
    r.frame = current_;
    r.sceneFrame = lookSceneFrame_;
    r.texW = rect[2];
    r.texH = rect[3];
    std::memcpy(r.rect, rect, sizeof(rect));
    r.what = what;
    lookReads_.push_back(r);
    return true;
}

void W0::look_collect(ID3D11DeviceContext* context, bool all) {
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    for (auto it = lookReads_.begin(); it != lookReads_.end();) {
        LookRead& r = *it;
        if (!all && current_ < r.frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(r.slot.staging, 0, D3D11_MAP_READ, all ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < r.frame + 300) {
            ++it;
            continue;
        }
        if (hr == S_OK && m.pData) {
            std::vector<float> g(static_cast<size_t>(r.slot.gw) * r.slot.gh * 4);
            for (uint32_t y = 0; y < r.slot.gh; ++y)
                std::memcpy(g.data() + static_cast<size_t>(y) * r.slot.gw * 4,
                            static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                            r.slot.gw * 4 * sizeof(float));
            context->Unmap(r.slot.staging, 0);
            const uint32_t gw = r.slot.gw, gh = r.slot.gh;
            LookSample* s = nullptr;
            for (LookSample& x : lookSamples_)
                if (x.sceneFrame == r.sceneFrame && x.eye == r.eye) s = &x;
            const uint64_t at = r.sceneFrame >= lookWindowStart_ ? r.sceneFrame - lookWindowStart_ : kLookFlickerFrames;
            if (r.kind == kLookFinal) {
                ++lookT_.finals[r.eye & 1];
                const LookPicture whole = look_picture(g.data(), gw, gh, 0, gh);
                if (r.eye == 0 && at < kLookFlickerFrames) lookWinFinal_[at] = whole.mean;
                if (s) {
                    s->final = true;
                    s->all = whole;
                    s->top = look_picture(g.data(), gw, gh, 0, gh / 3);
                    s->bottom = look_picture(g.data(), gw, gh, gh - gh / 3, gh);
                    s->finalW = r.texW;
                    s->finalH = r.texH;
                }
            } else if (r.kind == kLookScene) {
                ++lookT_.scenes[r.eye & 1];
                const uint32_t whole[4] = {0, 0, r.texW, r.texH};
                const LookScene sc = look_scene(g.data(), gw, gh, r.texW, r.texH, whole);
                if (r.eye == 0 && at < kLookFlickerFrames) lookWinScene_[at] = sc.mean;
                if (s) {
                    s->scene = true;
                    s->sc = sc;
                }
            } else if (r.kind == kLookWhole && s) {
                s->whole = true;
                s->wholeEye = look_scene(g.data(), gw, gh, r.texW, r.texH, r.eyeRect, true);
                s->wholeRest = look_scene(g.data(), gw, gh, r.texW, r.texH, r.eyeRect, false);
            } else if (r.kind == kLookSmall || r.kind == kLookBright) {
                for (LookSample& x : lookSamples_)
                    if (x.sceneFrame == r.sceneFrame && x.eye == 0)
                        x.exposure += printf_string("%s%s %s mean %.4g", x.exposure.empty() ? "" : ", ",
                                                    r.kind == kLookBright ? "W4's brightness target" : "small target",
                                                    r.what.c_str(), look_mean(g.data(), gw, gh));
            }
        } else {
            ++lookT_.dropped;
        }
        lookFree_.push_back(r.slot);
        it = lookReads_.erase(it);
    }
    // Samples whose reads are all back (or too late): their line, their numbers into the session's spreads.
    for (auto it = lookSamples_.begin(); it != lookSamples_.end();) {
        LookSample& s = *it;
        const bool complete = s.final && s.scene && (s.whole || !s.wantWhole);
        if (!complete && !all && lookSceneFrame_ < s.sceneFrame + 300) {
            ++it;
            continue;
        }
        LookSpread* sp = lookS_[s.eye & 1];
        if (s.final) {
            sp[kNFinalMean].add(s.all.mean);
            sp[kNFinalMedian].add(s.all.median);
            sp[kNFinalP95].add(s.all.p95);
            sp[kNFinalP99].add(s.all.p99);
            sp[kNClipped].add(s.all.clipped);
            sp[kNCrushed].add(s.all.crushed);
            sp[kNSaturation].add(s.all.saturation);
            sp[kNTopMean].add(s.top.mean);
            sp[kNTopClipped].add(s.top.clipped);
            sp[kNBottomMean].add(s.bottom.mean);
        }
        if (s.scene) {
            sp[kNSceneMean].add(s.sc.mean);
            sp[kNSceneMedian].add(s.sc.median);
            sp[kNSceneP99].add(s.sc.p99);
            sp[kNSceneMax].add(s.sc.max);
        }
        const double ratio = s.final && s.scene && s.sc.mean > 0 ? s.all.mean / s.sc.mean : 0;
        if (ratio > 0) sp[kNFinalOverScene].add(ratio);
        const double wholeMean =
            s.whole && (s.wholeEye.n + s.wholeRest.n)
                ? (s.wholeEye.mean * s.wholeEye.n + s.wholeRest.mean * s.wholeRest.n) / (s.wholeEye.n + s.wholeRest.n)
                : 0;
        if (s.whole && s.wholeEye.mean > 0) sp[kNWholeOverEye].add(wholeMean / s.wholeEye.mean);
        const auto pic = [](const LookPicture& p) {
            return printf_string(
                "mean %.1f median %.1f p95 %.1f p99 %.1f clipped %.2f%% crushed %.2f%% saturation %.3f", p.mean,
                p.median, p.p95, p.p99, 100.0 * p.clipped, 100.0 * p.crushed, p.saturation);
        };
        log(printf_string(
            "ac look (session %u, scene frame %llu, eye %d, %s): the final %ux%u (8-bit steps, as stored): %s; top "
            "third: "
            "%s; bottom third: %s; the scene before the post (linear, sample 0 over the eye's %ux%u of %ux%u): mean "
            "%.4g "
            "median %.4g p99 %.4g max %.4g; final mean / scene mean %.4g; %s%s%s",
            sessions_, u(s.sceneFrame), s.eye, lookT_.stock ? "stock" : "QVFR", s.finalW, s.finalH,
            s.final ? pic(s.all).c_str() : "NOT read", s.final ? pic(s.top).c_str() : "-",
            s.final ? pic(s.bottom).c_str() : "-", s.eyeW, s.eyeH, s.sceneW, s.sceneH, s.sc.mean, s.sc.median, s.sc.p99,
            s.sc.max, ratio,
            s.wantWhole
                ? (s.whole ? printf_string("the whole widened target: mean %.4g (the eye's part %.4g, the rest %.4g: "
                                           "what a measure of the whole target would see)",
                                           wholeMean, s.wholeEye.mean, s.wholeRest.mean)
                           : std::string("the whole widened target NOT read"))
                      .c_str()
                : "no widened target (the whole target is the eye's)",
            s.exposure.empty() ? "" : "; the exposure measures: ", s.exposure.c_str()));
        it = lookSamples_.erase(it);
    }
    // The flicker window, once its last frame is due back (or never will be).
    if (lookWindowStart_ && lookSceneFrame_ >= lookWindowStart_ + kLookFlickerFrames + 4) {
        uint32_t have = 0;
        for (size_t i = 0; i < kLookFlickerFrames; ++i)
            have += std::isfinite(lookWinFinal_[i]) && std::isfinite(lookWinScene_[i]) ? 1 : 0;
        if (have == kLookFlickerFrames || all || lookSceneFrame_ >= lookWindowStart_ + kLookFlickerFrames + 300) {
            if (have == kLookFlickerFrames) {
                const LookFlicker f = look_flicker(lookWinFinal_), sc = look_flicker(lookWinScene_);
                ++lookWindows_;
                lookWinFinalStep_.add(f.maxStep);
                lookWinFinalSd_.add(f.sd);
                lookWinFinalAlt_.add(f.alternations);
                lookWinSceneStep_.add(sc.maxStep);
                lookWinSceneSd_.add(sc.sd);
                lookWinSceneAlt_.add(sc.alternations);
                log(printf_string(
                    "ac look flicker (session %u, eye 0, scene frames %llu..%llu, %s): the final's mean "
                    "(8-bit steps) %.3f: largest change %.3f, sd %.3f, alternations %u; the scene's mean "
                    "(linear) %.4g: largest change %.4g, sd %.4g, alternations %u (a change counted for an "
                    "alternation over %.1f%% of the mean)",
                    sessions_, u(lookWindowStart_), u(lookWindowStart_ + kLookFlickerFrames - 1),
                    lookT_.stock ? "stock" : "QVFR", f.mean, f.maxStep, f.sd, f.alternations, sc.mean, sc.maxStep,
                    sc.sd, sc.alternations, 100.0 * kLookFlickerEps));
            } else {
                ++lookWindowsIncomplete_;
                log(
                    printf_string("ac look flicker (session %u, scene frames %llu..%llu): %u of %llu frames read back: "
                                  "not judged",
                                  sessions_, u(lookWindowStart_), u(lookWindowStart_ + kLookFlickerFrames - 1), have,
                                  u(kLookFlickerFrames)));
            }
            lookWindowStart_ = 0;
        }
    }
}

void W0::on_dispatch(void* c) {
    if (resolveOn_) {  // (0.9.18: the resolve watch's window)
        tick(static_cast<ID3D11DeviceContext*>(c));
        resolve_call(ResolveCallKind::Dispatch, nullptr, 0);
    }
    if (!lookSettings_.on) return;
    auto* context = static_cast<ID3D11DeviceContext*>(c);
    tick(context);
    ++lookDispatches_;
    ID3D11ShaderResourceView* srvs[16] = {};
    context->CSGetShaderResources(0, 16, srvs);
    ID3D11UnorderedAccessView* uavs[8] = {};
    context->CSGetUnorderedAccessViews(0, 8, uavs);
    void* hit = nullptr;
    bool asUav = false;
    for (ID3D11ShaderResourceView*& s : srvs) {
        if (s && !hit) {
            ID3D11Resource* r = nullptr;
            s->GetResource(&r);
            if (look_widened(r)) hit = r;
            let_go(r);
        }
        let_go(s);
    }
    for (ID3D11UnorderedAccessView*& v : uavs) {
        if (v && !hit) {
            ID3D11Resource* r = nullptr;
            v->GetResource(&r);
            if (look_widened(r)) {
                hit = r;
                asUav = true;
            }
            let_go(r);
        }
        let_go(v);
    }
    if (!hit) return;
    ++lookDispatchesWidened_;
    ID3D11ComputeShader* cs = nullptr;
    context->CSGetShader(&cs, nullptr, nullptr);
    sqvfr::MultiViewShaderIdentity id;
    UINT idSize = sizeof(id);
    const bool identified =
        cs && SUCCEEDED(cs->GetPrivateData(sqvfr::kMultiViewShaderIdentity, &idSize, &id)) && idSize >= 16;
    let_go(cs);
    const Widened w = widened_of(hit);
    look_reader(
        printf_string("a dispatch (CS %s) with %s %s", identified ? look_hash(true, id.hash).c_str() : "unidentified",
                      w.widened ? printf_string("a widened %ux%u (asked %ux%u)", w.w, w.h, w.askedW, w.askedH).c_str()
                                : "a texture made from a widened one this frame",
                      asUav ? "as a UAV" : "as a shader resource"));
}

}  // namespace acmod
