// Screens drawn as the game runs, under an upscaler's history (screen_changes.h): the change mask and the far vectors.
#include "screen_changes.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>

#include "../log.h"
#include "d3d11_state.h"

namespace simqvfr {

using Microsoft::WRL::ComPtr;

namespace {

// t0 the game's view of the screen, t1 its content of the frame before (the same format); u0 the mask (mip 0), u1 the
// changed count, u2 the marked pixels' draw arguments (their instance count 1 once a texel is lit), u3 (KEEP) each
// texel's frames left marked. size: width, height, keepFrames; knobs.x the threshold.
constexpr char kCompareShader[] = R"(
Texture2D<float4> now : register(t0);
Texture2D<float4> before : register(t1);
RWTexture2D<unorm float> mask : register(u0);
RWByteAddressBuffer counts : register(u1);
RWByteAddressBuffer args : register(u2);
#ifdef KEEP
RWTexture2D<uint> recent : register(u3);
#endif
cbuffer C : register(b0) { uint4 size; float4 knobs; };
groupshared uint changedHere, litHere;
[numthreads(8, 8, 1)]
void cs(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0)
        changedHere = litHere = 0;
    GroupMemoryBarrierWithGroupSync();
    if (all(id.xy < size.xy)) {
        float4 d = abs(now.Load(int3(id.xy, 0)) - before.Load(int3(id.xy, 0)));
        bool changed = any(d > knobs.x);  // (NaN: unchanged)
#ifdef KEEP
        uint r = recent[id.xy];
        r = changed ? size.z : (r > 0 ? r - 1 : 0);
        recent[id.xy] = r;
        mask[id.xy] = r > 0 ? 1 : 0;
        if (r > 0)
            litHere = 1;
#else
        mask[id.xy] = changed ? 1 : 0;
        if (changed)
            litHere = 1;
#endif
        if (changed)
            InterlockedAdd(changedHere, 1);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && changedHere)
        counts.InterlockedAdd(0, changedHere);
    if (gi == 0 && litHere)
        args.Store(4, 1);  // (every group that lit a texel stores the same)
}
)";

// The marked pixels' vectors (ScreenMarkVectors): view.xy the view's top-left in the slots; far.xy the vector, far.w
// the mark bit. One load a pixel.
constexpr char kVectorsShader[] = R"(
cbuffer C : register(b0) { float4 view; float4 far; };
#ifdef MS
Texture2DMS<uint> slotsIn : register(t0);
#else
Texture2D<uint> slotsIn : register(t0);
#endif
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float2 ps(float4 pos : SV_Position) : SV_Target {
    int2 sp = int2(pos.xy) + int2(view.xy);
#ifdef MS
    uint word = slotsIn.Load(sp, 0);
#else
    uint word = slotsIn.Load(int3(sp, 0));
#endif
    if ((word & (uint)far.w) == 0)
        discard;
    return far.xy;
}
)";

ComPtr<ID3DBlob> compile(const char* source, const char* entry, const char* profile, const char* macro) {
    const D3D_SHADER_MACRO macros[] = {{macro, "1"}, {nullptr, nullptr}};
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(D3DCompile(source, std::strlen(source), "screen", macro ? macros : nullptr, nullptr, entry, profile,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)))
        return nullptr;
    return code;
}

}  // namespace

const char* screen_watch_text(ScreenWatch verdict) {
    switch (verdict) {
        case ScreenWatch::compared:
            return "compared with the frame before";
        case ScreenWatch::again:
            return "compared already this frame";
        case ScreenWatch::unchanged:
            return "not drawn into since: unchanged";
        case ScreenWatch::first:
            return "seen for the first time: kept, nothing marked";
        case ScreenWatch::recreated:
            return "recreated: kept, nothing marked";
        case ScreenWatch::resized:
            return "resized or another format: kept, nothing marked";
        case ScreenWatch::held:
            return "changing nearly everywhere: nothing marked";
        case ScreenWatch::multisampled:
            return "multisampled: not watched";
        case ScreenWatch::notPlain:
            return "not a plain 2D texture view: not watched";
        case ScreenWatch::full:
            return "too many screens watched: not watched";
        case ScreenWatch::failed:
            return "its textures or shaders couldn't be made: not watched";
        default:
            return "?";
    }
}

bool ScreenChanges::ready(ID3D11Device* device) {
    if (device_.Get() == device && (compare_[0] || failed_)) return !failed_;  // (a failure kept for this device)
    release();
    device_ = device;
    const D3D11_BUFFER_DESC cb{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_BUFFER_DESC ad{16,
                               D3D11_USAGE_DEFAULT,
                               D3D11_BIND_UNORDERED_ACCESS,
                               0,
                               D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS,
                               0};
    const UINT argsInit[4] = {3, 0, 0, 0};
    const D3D11_SUBRESOURCE_DATA ai{argsInit, 0, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC au{};
    au.Format = DXGI_FORMAT_R32_TYPELESS, au.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    au.Buffer.NumElements = 4, au.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    failed_ = FAILED(device->CreateBuffer(&cb, nullptr, &constants_)) ||
              FAILED(device->CreateBuffer(&ad, &ai, &markArgs_)) ||
              FAILED(device->CreateUnorderedAccessView(markArgs_.Get(), &au, &markArgsUav_));
    for (int k = 0; k < 2 && !failed_; ++k) {
        const ComPtr<ID3DBlob> code = compile(kCompareShader, "cs", "cs_5_0", k ? "KEEP" : nullptr);
        failed_ = !code || FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
                                                              &compare_[k]));
    }
    UINT support = 0;
    failed_ = failed_ || FAILED(device->CheckFormatSupport(DXGI_FORMAT_R8_UNORM, &support)) ||
              !(support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) ||
              !(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN);
    if (failed_)
        logf("screen changes: off: the compare's shaders or its R8 mask (typed UAV, mips made) aren't available");
    return !failed_;
}

bool ScreenChanges::make(ID3D11Device* device, Screen& s, const D3D11_TEXTURE2D_DESC& d,
                         const D3D11_SHADER_RESOURCE_VIEW_DESC& v) {
    const unsigned mip = v.Texture2D.MostDetailedMip;
    const unsigned w = std::max(1u, d.Width >> mip), h = std::max(1u, d.Height >> mip);
    const Screen keep = s;
    s = Screen{};
    s.texture = keep.texture, s.serial = keep.serial, s.seen = keep.seen, s.holdLines = keep.holdLines;
    s.width = w, s.height = h, s.mip = mip, s.viewFormat = v.Format, s.format = d.Format;
    D3D11_TEXTURE2D_DESC b{};
    b.Width = w, b.Height = h, b.MipLevels = 1, b.ArraySize = 1, b.Format = d.Format, b.SampleDesc.Count = 1;
    b.Usage = D3D11_USAGE_DEFAULT, b.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SHADER_RESOURCE_VIEW_DESC bv{};
    bv.Format = v.Format, bv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, bv.Texture2D.MipLevels = 1;
    D3D11_TEXTURE2D_DESC m = b;
    m.MipLevels = 0, m.Format = DXGI_FORMAT_R8_UNORM;
    m.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
    m.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    D3D11_UNORDERED_ACCESS_VIEW_DESC mu{};
    mu.Format = DXGI_FORMAT_R8_UNORM, mu.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    const D3D11_BUFFER_DESC cd{
        16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC cu{};
    cu.Format = DXGI_FORMAT_R32_TYPELESS, cu.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    cu.Buffer.NumElements = 4, cu.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    bool ok = SUCCEEDED(device->CreateTexture2D(&b, nullptr, &s.before)) &&
              SUCCEEDED(device->CreateShaderResourceView(s.before.Get(), &bv, &s.beforeSrv)) &&
              SUCCEEDED(device->CreateTexture2D(&m, nullptr, &s.mask)) &&
              SUCCEEDED(device->CreateShaderResourceView(s.mask.Get(), nullptr, &s.maskSrv)) &&
              SUCCEEDED(device->CreateUnorderedAccessView(s.mask.Get(), &mu, &s.maskUav)) &&
              SUCCEEDED(device->CreateBuffer(&cd, nullptr, &s.count)) &&
              SUCCEEDED(device->CreateUnorderedAccessView(s.count.Get(), &cu, &s.countUav));
    const D3D11_BUFFER_DESC sd{16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    for (auto& staging : s.staging) ok = ok && SUCCEEDED(device->CreateBuffer(&sd, nullptr, &staging));
    if (ok && options_.keepFrames > 1) {
        D3D11_TEXTURE2D_DESC r = b;
        r.Format = DXGI_FORMAT_R32_UINT, r.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        ok = SUCCEEDED(device->CreateTexture2D(&r, nullptr, &s.recent)) &&
             SUCCEEDED(device->CreateUnorderedAccessView(s.recent.Get(), nullptr, &s.recentUav));
    }
    if (!ok) {  // remembered at this size and format: tried again only at another, or on another device
        s = Screen{};
        s.texture = keep.texture, s.serial = keep.serial, s.seen = keep.seen;
        s.width = w, s.height = h, s.mip = mip, s.viewFormat = v.Format, s.format = d.Format;
        s.failed = true;
        logf("screen changes: a %ux%u screen (format %d) not watched: its textures couldn't be made", w, h,
             static_cast<int>(d.Format));
    }
    return ok;
}

ID3D11ShaderResourceView* ScreenChanges::watch(ID3D11DeviceContext* context, ID3D11ShaderResourceView* screen,
                                               uint64_t frame, bool redrawn, ScreenWatch* verdict) {
    ScreenWatch said = ScreenWatch::failed;
    ID3D11ShaderResourceView* result = nullptr;
    const auto answer = [&](ScreenWatch v, ID3D11ShaderResourceView* mask) {
        said = v;
        result = mask;
    };
    [&] {
        if (!context || !screen) return;
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        screen->GetDesc(&v);
        if (v.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ||
            v.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY)
            return answer(ScreenWatch::multisampled, nullptr);
        if (v.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return answer(ScreenWatch::notPlain, nullptr);
        ComPtr<ID3D11Resource> resource;
        screen->GetResource(&resource);
        ComPtr<ID3D11Texture2D> texture;
        if (!resource || FAILED(resource.As(&texture))) return answer(ScreenWatch::notPlain, nullptr);
        D3D11_TEXTURE2D_DESC d;
        texture->GetDesc(&d);
        if (d.SampleDesc.Count > 1) return answer(ScreenWatch::multisampled, nullptr);
        ComPtr<ID3D11Device> device;
        context->GetDevice(&device);
        if (!device || device->GetDeviceRemovedReason() != S_OK || !ready(device.Get()))
            return answer(ScreenWatch::failed, nullptr);
        if (argsFrame_ != frame) {  // the frame's first watch: no marked pixel until a compare lights one
            const UINT args[4] = {3, 0, 0, 0};
            context->UpdateSubresource(markArgs_.Get(), 0, nullptr, args, 0, 0);
            argsFrame_ = frame;
        }
        // Its entry: by address, its serial saying it's the same texture; else a free one or one long unseen.
        uint64_t serial = 0;
        UINT size = sizeof(serial);
        if (FAILED(resource->GetPrivateData(kScreenSerialGuid, &size, &serial)) || size != sizeof(serial)) serial = 0;
        Screen* s = nullptr;
        bool recreated = false;
        for (Screen& e : screens_)
            if (e.texture == resource.Get()) {
                s = &e;
                recreated = serial != e.serial;
            }
        if (!s)
            for (Screen& e : screens_)
                if (!e.texture || frame > e.seen + kUnseenFrames) {
                    s = &e;
                    break;
                }
        if (!s) {
            if (!fullSaid_) {
                fullSaid_ = true;
                logf("screen changes: a %ux%u screen not watched: %d watched already (the most)", d.Width, d.Height,
                     kScreens);
            }
            return answer(ScreenWatch::full, nullptr);
        }
        const bool fresh = s->texture != resource.Get() || recreated;
        if (fresh) {
            *s = Screen{};
            s->texture = resource.Get();
            s->serial = ++serials_;
            resource->SetPrivateData(kScreenSerialGuid, sizeof(s->serial), &s->serial);
        }
        const unsigned mip = v.Texture2D.MostDetailedMip;
        const bool sized = (s->before || s->failed) &&
                           (s->width != std::max(1u, d.Width >> mip) || s->height != std::max(1u, d.Height >> mip) ||
                            s->mip != mip || s->format != d.Format || s->viewFormat != v.Format);
        // Not watched in the frame before (its part not drawn) and drawn into since: its content moved on without our
        // copy, so it starts again. Not drawn into (a paused replay): the copy is still what it showed, kept.
        if (!fresh && s->have && frame > s->seen + 1 && redrawn) s->have = false;
        s->seen = frame;
        if (fresh || sized || (!s->before && !s->failed)) {
            if (!make(device.Get(), *s, d, v)) return answer(ScreenWatch::failed, nullptr);
        }
        if (s->failed) return answer(ScreenWatch::failed, nullptr);
        const ScreenWatch firstVerdict = recreated ? ScreenWatch::recreated
                                         : sized   ? ScreenWatch::resized
                                                   : ScreenWatch::first;
        if (s->compared == frame && s->have)  // (a mask only if this frame's compare wrote it: not after a first copy)
            return answer(s->held ? ScreenWatch::held : ScreenWatch::again,
                          s->held || s->masked != frame ? nullptr : s->maskSrv.Get());
        // (kept frames: compared again while a change may still be marked, so each texel's count runs down)
        const bool keeping = options_.keepFrames > 1 && frame < s->drawnAt + options_.keepFrames;
        if (s->have && !redrawn && !keeping) return answer(ScreenWatch::unchanged, nullptr);
        const UINT sub = D3D11CalcSubresource(mip, 0, d.MipLevels);
        if (!s->have) {  // its content kept for the next frame's compare
            context->CopySubresourceRegion(s->before.Get(), 0, 0, 0, 0, resource.Get(), sub, nullptr);
            s->have = true;
            s->compared = frame;
            return answer(firstVerdict, nullptr);
        }
        {
            d3d11_state::Spec spec;
            spec.parts = d3d11_state::kCS;
            spec.csCb = {0, 1};
            spec.csSrv = {0, 2};
            spec.csUavs = {0, 4};
            spec.instances = true;
            const d3d11_state::Guard<> keep(context, spec);
            const UINT c[8] = {s->width, s->height, std::max(1u, options_.keepFrames), 0, 0, 0, 0, 0};
            UINT words[8];
            std::memcpy(words, c, sizeof(c));
            std::memcpy(&words[4], &options_.threshold, sizeof(float));
            context->UpdateSubresource(constants_.Get(), 0, nullptr, words, 0, 0);
            const UINT zero[4] = {};
            context->ClearUnorderedAccessViewUint(s->countUav.Get(), zero);
            const bool keepPass = options_.keepFrames > 1 && s->recentUav;
            ID3D11ShaderResourceView* srvs[2] = {screen, s->beforeSrv.Get()};
            ID3D11UnorderedAccessView* uavs[4] = {s->maskUav.Get(), s->countUav.Get(), markArgsUav_.Get(),
                                                  keepPass ? s->recentUav.Get() : nullptr};
            context->CSSetShader(compare_[keepPass ? 1 : 0].Get(), nullptr, 0);
            context->CSSetConstantBuffers(0, 1, constants_.GetAddressOf());
            context->CSSetShaderResources(0, 2, srvs);
            context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
            context->Dispatch((s->width + 7) / 8, (s->height + 7) / 8, 1);
            ID3D11UnorderedAccessView* noUavs[4] = {};
            ID3D11ShaderResourceView* noSrvs[2] = {};
            context->CSSetUnorderedAccessViews(0, 4, noUavs, nullptr);
            context->CSSetShaderResources(0, 2, noSrvs);
        }
        context->GenerateMips(s->maskSrv.Get());
        if (redrawn)  // (kept-frames compares of an unchanged texture: its copy is that content already)
            context->CopySubresourceRegion(s->before.Get(), 0, 0, 0, 0, resource.Get(), sub, nullptr);
        const int k = s->stagingNext;
        if (!s->stagingFrame[k]) {  // (all four in flight: this frame's count not read)
            context->CopyResource(s->staging[k].Get(), s->count.Get());
            s->stagingFrame[k] = frame;
            s->stagingNext = (k + 1) % Screen::kStaging;
        }
        s->compared = frame;
        s->masked = frame;
        s->drawnAt = redrawn ? frame : s->drawnAt;
        ++stats_.compares;
        if (s->held) {
            ++stats_.heldCompares;
            return answer(ScreenWatch::held, nullptr);
        }
        answer(ScreenWatch::compared, s->maskSrv.Get());
    }();
    ++stats_.verdicts[static_cast<int>(said)];
    if (verdict) *verdict = said;
    return result;
}

ID3D11ShaderResourceView* ScreenChanges::selector(ID3D11DeviceContext* context, unsigned reg) {
    if (!context || reg >= 32) return nullptr;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || !ready(device.Get())) return nullptr;
    if (!selectors_) {
        uint32_t values[32];
        for (uint32_t i = 0; i < 32; ++i) values[i] = i;
        const D3D11_BUFFER_DESC bd{sizeof(values), D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0, 0};
        const D3D11_SUBRESOURCE_DATA init{values, 0, 0};
        if (FAILED(device->CreateBuffer(&bd, &init, &selectors_))) return nullptr;
    }
    if (!selectorViews_[reg]) {
        D3D11_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = DXGI_FORMAT_R32_UINT, v.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        v.Buffer.FirstElement = reg, v.Buffer.NumElements = 1;
        if (FAILED(device->CreateShaderResourceView(selectors_.Get(), &v, &selectorViews_[reg]))) return nullptr;
    }
    return selectorViews_[reg].Get();
}

void ScreenChanges::count_back(Screen& s, int k, uint64_t texels) {
    s.stagingFrame[k] = 0;
    const uint64_t all = uint64_t{s.width} * s.height;
    const double share = all ? static_cast<double>(texels) / static_cast<double>(all) : 0;
    stats_.changedTexels += texels;
    if (texels && !s.held) ++stats_.changedFrames;
    if (share > options_.holdShare) {
        ++s.over;
        s.under = 0;
    } else if (share < options_.releaseShare) {
        ++s.under;
        s.over = 0;
    } else {
        s.over = s.under = 0;  // between the two: neither way
    }
    const bool hold = !s.held && s.over >= options_.holdFrames;
    const bool letGo = s.held && s.under >= options_.releaseFrames;
    if (!hold && !letGo) return;
    s.held = hold;
    ++(hold ? stats_.holds : stats_.releases);
    if (++s.holdLines <= 8)
        logf(hold ? "screen changes: a %ux%u screen changes nearly everywhere (%.0f%% of its texels, over %.0f%% in %u "
                    "compares running): nothing marked on it (a camera or a video page) until it stays under %.0f%% "
                    "for %u"
                  : "screen changes: a %ux%u screen changes in places again (%.0f%% of its texels; over %.0f%% held it "
                    "for %u compares running, under %.0f%% for %u released it): marked again",
             s.width, s.height, share * 100.0, options_.holdShare * 100.0, options_.holdFrames,
             options_.releaseShare * 100.0, options_.releaseFrames);
    else if (s.holdLines == 9)
        logf("screen changes: a %ux%u screen held and released 8 times: further changes counted only", s.width,
             s.height);
}

void ScreenChanges::frame_end(uint64_t frame) {
    if (!device_) return;
    ComPtr<ID3D11DeviceContext> context;
    device_->GetImmediateContext(&context);
    for (Screen& s : screens_) {
        if (!s.texture) continue;
        if (frame > s.seen + kUnseenFrames) {  // its textures back (the counts on their way go with them)
            s = Screen{};
            continue;
        }
        // Oldest first: the counts in the order the frames were compared, each once the GPU finished it.
        for (int n = 0; n < Screen::kStaging; ++n) {
            int oldest = -1;
            for (int k = 0; k < Screen::kStaging; ++k)
                if (s.stagingFrame[k] && (oldest < 0 || s.stagingFrame[k] < s.stagingFrame[oldest])) oldest = k;
            if (oldest < 0) break;
            D3D11_MAPPED_SUBRESOURCE m{};
            if (context->Map(s.staging[oldest].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) break;
            uint32_t texels = 0;
            std::memcpy(&texels, m.pData, sizeof(texels));
            context->Unmap(s.staging[oldest].Get(), 0);
            count_back(s, oldest, texels);
        }
    }
    if (frame < lastLine_ + 900 || stats_.compares == logged_.compares) return;
    lastLine_ = frame;
    const auto since = [&](uint64_t now, uint64_t was) { return static_cast<unsigned long long>(now - was); };
    const auto v = [&](ScreenWatch w) {
        return since(stats_.verdicts[static_cast<int>(w)], logged_.verdicts[static_cast<int>(w)]);
    };
    logf(
        "screen changes: %d screens watched; since the last line %llu compares, %llu of them found a change (%llu "
        "texels changed in all), %llu while held; watches: %llu again in a frame, %llu unchanged, %llu first, %llu "
        "recreated, %llu resized, %llu held, %llu refused (multisampled %llu, not plain %llu, too many %llu, failed "
        "%llu)",
        watched(), since(stats_.compares, logged_.compares), since(stats_.changedFrames, logged_.changedFrames),
        since(stats_.changedTexels, logged_.changedTexels), since(stats_.heldCompares, logged_.heldCompares),
        v(ScreenWatch::again), v(ScreenWatch::unchanged), v(ScreenWatch::first), v(ScreenWatch::recreated),
        v(ScreenWatch::resized), v(ScreenWatch::held),
        v(ScreenWatch::multisampled) + v(ScreenWatch::notPlain) + v(ScreenWatch::full) + v(ScreenWatch::failed),
        v(ScreenWatch::multisampled), v(ScreenWatch::notPlain), v(ScreenWatch::full), v(ScreenWatch::failed));
    logged_ = stats_;
}

bool ScreenChanges::held(ID3D11Resource* texture) const {
    for (const Screen& s : screens_)
        if (s.texture && s.texture == texture) return s.held;
    return false;
}

bool ScreenChanges::kept(ID3D11Resource* texture, uint64_t next) const {
    for (const Screen& s : screens_)
        if (s.texture && s.texture == texture) return s.have && next <= s.seen + 1;
    return false;
}

void ScreenChanges::forget(ID3D11Resource* texture) {
    for (Screen& s : screens_)
        if (s.texture && s.texture == texture) s = Screen{};  // (the counts on their way go with it)
}

int ScreenChanges::watched() const {
    int n = 0;
    for (const Screen& s : screens_) n += s.texture ? 1 : 0;
    return n;
}

void ScreenChanges::reset() {
    for (Screen& s : screens_) s = Screen{};  // (the counts still on their way go with their staging buffers)
    argsFrame_ = 0;
    fullSaid_ = false;
}

void ScreenChanges::release() {
    reset();
    for (auto& c : compare_) c.Reset();
    for (auto& v : selectorViews_) v.Reset();
    selectors_.Reset();
    constants_.Reset();
    markArgs_.Reset();
    markArgsUav_.Reset();
    device_.Reset();
    failed_ = false;
}

bool ScreenMarkVectors::ready(ID3D11Device* device) {
    if (device_.Get() == device && (vs_ || failed_)) return !failed_;  // (a failure kept for this device)
    release();
    device_ = device;
    const ComPtr<ID3DBlob> vs = compile(kVectorsShader, "vs", "vs_5_0", nullptr);
    const D3D11_BUFFER_DESC cb{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    failed_ = !vs || FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vs_)) ||
              FAILED(device->CreateBuffer(&cb, nullptr, &constants_));
    for (int k = 0; k < 2 && !failed_; ++k) {
        const ComPtr<ID3DBlob> code = compile(kVectorsShader, "ps", "ps_5_0", k ? "MS" : nullptr);
        failed_ = !code ||
                  FAILED(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &ps_[k]));
    }
    if (failed_) logf("screen changes: the marked pixels' vectors pass couldn't be made: marks change nothing");
    return !failed_;
}

bool ScreenMarkVectors::apply(ID3D11DeviceContext* context, const MarkVectorsInputs& in) {
    if (!context || !in.slots || !in.vectors || !in.width || !in.height || !in.markBit) return false;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!device || !ready(device.Get())) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    in.slots->GetDesc(&sd);
    const bool ms = sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS;
    const bool far0 = in.farX == 0 && in.farY == 0;
    const float c[8] = {static_cast<float>(in.x),
                        static_cast<float>(in.y),
                        static_cast<float>(in.width),
                        static_cast<float>(in.height),
                        far0 ? screen_far_vector(in.width) : in.farX,
                        far0 ? 0.0f : in.farY,
                        0.0f,
                        static_cast<float>(in.markBit)};
    context->UpdateSubresource(constants_.Get(), 0, nullptr, c, 0, 0);
    const D3D11_VIEWPORT vp{0, 0, static_cast<float>(in.width), static_cast<float>(in.height), 0, 1};
    context->OMSetRenderTargets(1, &in.vectors, nullptr);
    context->RSSetViewports(1, &vp);
    context->RSSetState(nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    context->OMSetDepthStencilState(nullptr, 0);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs_.Get(), nullptr, 0);
    context->PSSetShader(ps_[ms ? 1 : 0].Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, constants_.GetAddressOf());
    context->PSSetShaderResources(0, 1, &in.slots);
    if (in.indirect)  // (no instance on a frame whose compares lit nothing: no pixel shaded)
        context->DrawInstancedIndirect(in.indirect, 0);
    else
        context->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr;
    context->PSSetShaderResources(0, 1, &none);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    ++applied_;
    return true;
}

bool ScreenMarkVectors::usable(ID3D11DeviceContext* context) {
    ComPtr<ID3D11Device> device;
    if (context) context->GetDevice(&device);
    return device && ready(device.Get());
}

void ScreenMarkVectors::release() {
    vs_.Reset();
    for (auto& p : ps_) p.Reset();
    constants_.Reset();
    device_.Reset();
    failed_ = false;
}

}  // namespace simqvfr
