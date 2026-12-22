// Assetto Corsa's mod: W0's self-checks, the mid-scene depth copy's inputs (ac_depth_copy_fix), eye 0's final saved
// (ac_save), cbCamera and the probe's view. Built with the SDK alone.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"
#include "mod_w0_internal.h"

namespace acmod {

using namespace w0_impl;

namespace {

constexpr uint64_t kCameraGiveUp = 300;
// The self-checks' compares: the post's depth copy (drawn by the MS-dims twin), the mid-scene one the soft particles read
// (eye 0's first eye-size R32F side pass reading the widened depth: the twin or the asked-size copy), and its negative
// control (that draw again into a texture of the mod's own, reading the widened depth as the game bound it).
constexpr const char* kPostTag = "ac W0 post depth copy (A the MSAA depth's sample 0 at the eye, B the game's copy)";
constexpr const char* kMidTag = "ac W0 mid-scene depth copy (A the MSAA depth's sample 0 at the eye, B the game's copy)";
constexpr const char* kNegativeTag = "ac W0 mid-scene negative control (A the MSAA depth's sample 0 at the eye, B the "
                                     "game's draw again without W0's change)";
// ac_save's dust frames (the process's scene frames; the tester drives a donut in the sand from about 20 s in): eye 0's
// final, the mid-scene depth copy's output and W0's own read of the eye's depth, each saved (3 files a frame, 12 in all,
// besides the final at the ac_probe_at frames).
constexpr uint64_t kDustSaveAt[] = {1800, 2400, 3000, 3600};
// cbCamera's fields W0 reads (mod_probe_logic.h has the layout): its near and far planes, the screen size, the four
// floats at +304 (an alternate camera position and a threshold, the review's reading).
constexpr uint32_t kNearOffset = 208, kFarOffset = 212, kAltOffset = 304;

// The self-check's shaders: a full-screen triangle; the multisampled depth's sample 0 at the pixel; a single-sampled
// R32F's texel at the pixel; each as grey in an RGBA16F target (compare_regions reads that).
constexpr char kCheckShaders[] = R"(
float4 VS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
Texture2DMS<float> ms : register(t0);
float4 FromMs(float4 p : SV_Position) : SV_Target { float d = ms.Load(int2(p.xy), 0); return float4(d, d, d, 1); }
Texture2D<float> flat : register(t0);
float4 FromFlat(float4 p : SV_Position) : SV_Target { float d = flat.Load(int3(p.xy, 0)); return float4(d, d, d, 1); }
// For save_region (which tonemaps float colour x / (1 + x) before sRGB-encoding): x = v / (1 - v), so the PNG's linear
// grey is the raw value v itself (clamped to 0..0.9995: 0 black, 1 and past it white), then sRGB-encoded.
float4 Grey(float d) { float v = clamp(d, 0, 0.9995); float x = v / (1 - v); return float4(x, x, x, 1); }
float4 SaveMs(float4 p : SV_Position) : SV_Target { return Grey(ms.Load(int2(p.xy), 0)); }
float4 SaveFlat(float4 p : SV_Position) : SV_Target { return Grey(flat.Load(int3(p.xy, 0))); }
// The mid-scene check's grid: at the grid point's eye pixel q, A the depth's sample 0, S its sample 0 where a copy that
// maps its whole width onto the widened width reads for q (x' = (q.x + 0.5) * real / asked; `valid` when inside the
// eye's part), B the pass's output. k: eye W / grid W, eye H / grid H, real / asked, the eye's width.
cbuffer Grid : register(b0) { float4 k; };
Texture2D<float> flatB : register(t1);
float4 GridPoint(float4 p : SV_Position) : SV_Target {
    int2 q = int2(p.xy * k.xy);
    int eyeW = int(k.w);
    int sx = int((q.x + 0.5) * k.z);
    float valid = sx < eyeW ? 1 : 0;
    float a = ms.Load(q, 0);
    float s = ms.Load(int2(min(sx, eyeW - 1), q.y), 0);
    float b = flatB.Load(int3(q, 0));
    return float4(a, s, b, valid);
}
)";
constexpr uint32_t kGridMaxW = 512, kGridMaxH = 256;  // the grid's size (the eye's, at most this)
constexpr uint64_t kReadGiveUp = 300;                 // frames a read back is waited for
constexpr uint64_t kMidRetryFrames = 30;              // the mid-scene check tried again this many scene frames on

}  // namespace

namespace w0_impl {

bool is_dust_frame(uint64_t n) {
    for (uint64_t at : kDustSaveAt)
        if (n == at)
            return true;
    return false;
}

bool compile(const char* entry, const char* profile, ID3DBlob** out) {
    ID3DBlob* errors = nullptr;
    const HRESULT hr = D3DCompile(kCheckShaders, sizeof(kCheckShaders) - 1, "ac_w0_check", nullptr, nullptr, entry, profile,
                                  0, 0, out, &errors);
    release(errors);
    return SUCCEEDED(hr) && *out;
}

}  // namespace w0_impl

// ---- The self-checks: the game's depth copies against the multisampled depth's eye part ----

bool W0::make_check_tools() {
    if (checkTried_)
        return deferred_ != nullptr;
    checkTried_ = true;
    ID3DBlob *vs = nullptr, *ms = nullptr, *flat = nullptr;
    bool ok = compile("VS", "vs_4_1", &vs) && compile("FromMs", "ps_4_1", &ms) && compile("FromFlat", "ps_4_1", &flat) &&
              SUCCEEDED(device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &checkVs_)) &&
              SUCCEEDED(device_->CreatePixelShader(ms->GetBufferPointer(), ms->GetBufferSize(), nullptr, &checkMs_)) &&
              SUCCEEDED(device_->CreatePixelShader(flat->GetBufferPointer(), flat->GetBufferSize(), nullptr, &checkFlat_)) &&
              SUCCEEDED(device_->CreateDeferredContext(0, &deferred_));
    release(vs);
    release(ms);
    release(flat);
    if (!ok) {
        release(deferred_);
        log("self-check: its shaders or deferred context couldn't be made: no depth-copy check");
    }
    return ok;
}

bool W0::check_textures() {
    if (checkA_)
        return true;
    const uint32_t W = tracker_.width(), H = tracker_.height();
    D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (FAILED(device_->CreateTexture2D(&td, nullptr, &checkA_)) || FAILED(device_->CreateTexture2D(&td, nullptr, &checkB_)) ||
        FAILED(device_->CreateRenderTargetView(checkA_, nullptr, &checkArtv_)) ||
        FAILED(device_->CreateRenderTargetView(checkB_, nullptr, &checkBrtv_))) {
        log("self-check: its textures couldn't be made");
        release(checkArtv_);
        release(checkBrtv_);
        release(checkA_);
        release(checkB_);
        return false;
    }
    return true;
}

// A = the widened multisampled depth `msDepth`'s sample 0 over 0,0 WxH, B = the eye-size R32F `flat` (the pass's output),
// each as grey into an RGBA16F of the mod's own (recorded on a deferred context, executed restoring the immediate
// context's state), then compared under `tag`. True when queued.
bool W0::compare_copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* msDepth, ID3D11Resource* flat,
                      const char* tag) {
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (!msDepth || !flat || !make_check_tools() || !check_textures())
        return false;
    ID3D11ShaderResourceView* flatSrv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    if (FAILED(device_->CreateShaderResourceView(flat, &sd, &flatSrv))) {
        log("self-check: the pass's copy can't be read by a shader (no shader-resource bind?): not compared");
        return false;
    }
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(1, &checkArtv_, nullptr);
    deferred_->PSSetShader(checkMs_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &msDepth);
    deferred_->Draw(3, 0);
    deferred_->OMSetRenderTargets(1, &checkBrtv_, nullptr);
    deferred_->PSSetShader(checkFlat_, nullptr, 0);
    deferred_->PSSetShaderResources(0, 1, &flatSrv);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    bool queued = false;
    if (SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list) {
        context->ExecuteCommandList(list, TRUE);  // the game's state as it was
        list->Release();
        const int32_t rect[4] = {0, 0, static_cast<int32_t>(W), static_cast<int32_t>(H)};
        queued = sqvfr::compare_regions(host_, context, checkA_, rect, checkB_, rect, tag);
    }
    release(flatSrv);
    return queued;
}

// Right after the checked draw in eye 0 (check_before): its output against the multisampled depth's eye part.
void W0::self_check(ID3D11DeviceContext* context) {
    const bool mid = check_ == Check::Mid;
    if (mid && !selfCheckPending_)
        return;  // an ac_save dust frame alone: saved, not compared
    ID3D11Resource* copy = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&copy);
    const bool queued = copy && compare_copy(context, checkSrv_, copy, mid ? kMidTag : kPostTag);
    release(copy);
    ++selfChecks_;
    if (mid && queued) {  // its outcome waits for the grid too (grid_read, right after)
        midWaiting_ = true;
        midCompare_ = -1;
        midGrid_ = GridKind::Pending;
    }
    const char* how = !mid                     ? "drawn by its MS-dims twin"
                      : scaleDraw_             ? "measured squeezed, drawn by its sample-scale twin (ac_sample_scale)"
                      : swapped_               ? "drawn by its MS-dims twin"
                      : stretchDraw_ && stretchMeasured_ ? "measured squeezed, reading W0's stretched copy "
                                                           "(ac_depth_copy_fix, ac_stretch_measure)"
                      : stretchDraw_           ? "its shader fed the real width, reading W0's stretched copy "
                                                 "(ac_depth_copy_fix)"
                      : !unseenSwaps_.empty()  ? "its shader never seen made, reading W0's asked-size copy"
                      : !unseenDraw_           ? "W0 changed nothing it reads"
                      : settings_.unseenCopy   ? "its shader never seen made, reading the widened depth as it is (NOT "
                                                 "copied)"
                                               : "its shader never seen made, reading the widened depth as it is "
                                                 "(ac_unseen_copy 0)";
    std::string against = "the multisampled depth it reads";
    if (mid && midOwnDepth_)
        against = "W0's own read of the eye's multisampled depth (" +
                  side_text(side_of(depthResource_)) + ")";
    log(printf_string("self-check %u (scene frame %llu): the %s (eye %d, %s)%s against %s, its sample 0 at 0,0 %ux%u, both "
                      "raw depth (B / A: brightness and cell median within 0.001 of 1, best alignment 0,0): compare %s "
                      "(its \"compare %s\" line follows; expected: brightness and cell median 1.0000)",
                      selfChecks_, static_cast<unsigned long long>(sceneFramesTotal_ + 1),
                      mid ? "mid-scene depth copy (the side pass the soft particles read)" : "post's depth copy",
                      mid ? midEye_ : 0, how,
                      mid ? (" reading " + midReads_ + ",").c_str() : "", against.c_str(), tracker_.width(),
                      tracker_.height(), queued ? "queued" : "NOT queued", mid ? kMidTag : kPostTag));
}

// The negative control, right after the mid-scene check's draw and its restore: the same draw (a plain Draw: its count
// and start known) again, the game's own state as it bound it (its shader, the widened depth) but into a texture of the
// mod's own, then compared like the check: it must FAIL (the depth read squeezed), or the check can't tell. The game's
// targets are put back at once; a pass with UAVs bound isn't drawn again.
void W0::negative_control(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t start) {
    const auto frame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    if (entry != SQVFR_D3D11_DRAW) {
        log(printf_string("self-check %u negative control (scene frame %llu): the mid-scene draw isn't a plain Draw "
                          "(entry %d): not drawn again",
                          selfChecks_, frame, entry));
        return;
    }
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (!scratch_) {
        D3D11_TEXTURE2D_DESC td = {W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
        if (FAILED(device_->CreateTexture2D(&td, nullptr, &scratch_)) ||
            FAILED(device_->CreateRenderTargetView(scratch_, nullptr, &scratchRtv_))) {
            release(scratchRtv_);
            release(scratch_);
            log("self-check negative control: its texture couldn't be made");
            return;
        }
    }
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    ID3D11UnorderedAccessView* uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
    context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, D3D11_PS_CS_UAV_REGISTER_COUNT, uavs);
    bool hasUav = false;
    for (ID3D11UnorderedAccessView*& u : uavs) {
        hasUav = hasUav || u;
        release(u);
    }
    if (!hasUav) {
        context->OMSetRenderTargets(1, &scratchRtv_, nullptr);
        context->Draw(count, start);
        context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);  // the game's, as they were
    }
    for (ID3D11RenderTargetView*& r : rtvs)
        release(r);
    release(dsv);
    if (hasUav) {
        log(printf_string("self-check %u negative control (scene frame %llu): the pass has UAVs bound: not drawn again",
                          selfChecks_, frame));
        return;
    }
    const bool queued = compare_copy(context, checkSrv_, scratch_, kNegativeTag);
    log(printf_string("self-check %u negative control (scene frame %llu): the mid-scene draw again into a texture of W0's "
                      "own, the game's shader reading the widened depth as the game bound it: compare %s (its \"compare "
                      "%s\" line follows; expected to FAIL: the depth read squeezed)",
                      selfChecks_, frame, queued ? "queued" : "NOT queued", kNegativeTag));
}

void W0::collect_results(ID3D11DeviceContext* context) {
    const auto take = [&](const char* tag, const char* what, int& outcome, bool negative) {
        SqvfrCompareResult r;
        while (sqvfr::compare_result(host_, context, tag, r)) {
            const bool same = r.brightness > 0.999 && r.brightness < 1.001 && r.cellMedian > 0.999 &&
                              r.cellMedian < 1.001 && r.dx == 0 && r.dy == 0;
            outcome = negative ? (same ? 2 : 1) : (same ? 1 : 2);
            log(printf_string("self-check result (%s): B / A (the MSAA depth's eye part): brightness %.5f, cell median "
                              "%.5f, differing %.2f%% of the cells, best alignment %d,%d -> %s",
                              what, r.brightness, r.cellMedian, r.differingPct, r.dx, r.dy,
                              negative ? (same ? "SAME (the check can't tell a squeezed copy in this picture)"
                                               : "FAIL as it must (read as the game bound it, the depth comes out "
                                                 "squeezed: the check tells)")
                                       : (same ? "PASS (the copy is the eye's own depth)"
                                               : "FAIL (the copy isn't the eye's depth at its scale)")));
        }
    };
    take(kPostTag, "post depth copy", postResult_, false);
    int mid = -1;
    take(kMidTag, "mid-scene depth copy", mid, false);
    if (mid >= 0) {
        if (midWaiting_) {
            midCompare_ = mid;
            mid_resolve();
        } else {
            midResult_ = mid;
        }
    }
    take(kNegativeTag, "mid-scene negative control", negResult_, true);
}

// The mid-scene check's outcome once its compare and its grid are both in (mod_w0_logic.h mid_outcome).
void W0::mid_resolve() {
    if (!midWaiting_ || midCompare_ < 0 || midGrid_ == GridKind::Pending)
        return;
    midWaiting_ = false;
    const int outcome = mid_outcome(midCompare_, midGrid_);
    if (outcome != midCompare_)
        log(printf_string("self-check result (mid-scene depth copy): the compare's %s set aside by the grid: %s",
                          check_word(midCompare_),
                          midGrid_ == GridKind::TooUniform
                              ? (midRetries_ < kMidMaxRetries
                                     ? "not judged (the depth is too uniform at this moment): tried again later"
                                     : "not judged (the depth is too uniform at this moment), and no tries left")
                              : "FAIL (the copy is the eye's depth squeezed)"));
    // A judgement keeps the last one judged: a "not judged" never overwrites a PASS or FAIL already had.
    if (outcome != 0 || midResult_ == 0)
        midResult_ = outcome;
    if (outcome == 0)
        mid_retry();
}

// The mid-scene check again kMidRetryFrames scene frames on (its grid couldn't judge, or its pass wasn't seen), at most
// kMidMaxRetries times a session, while no judgement was had.
void W0::mid_retry() {
    if (midResult_ != 0 || midRetries_ >= kMidMaxRetries)
        return;
    ++midRetries_;
    midRetryAt_ = sceneFramesTotal_ + 1 + kMidRetryFrames;
}

// ---- What the mid-scene depth copy's shader is fed; ac_depth_copy_fix ----

void W0::depth_copy_fix(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances) {
    if (!mid_copy_shape(entry, count, instances))
        return;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps)
        return;
    const PsInfo& info = ps_info(ps);
    if ((marksSeen_ && !info.seen) || info.marked) {  // the unseen copy's or the MS-dims twin's case
        release(ps);
        return;
    }
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    struct Hit {
        uint32_t slot;
        Widened w;
    };
    Hit hits[8];
    uint32_t nHits = 0;
    for (uint32_t slot = 0; slot < kSlots && nHits < 8; ++slot) {
        if (!srvs[slot])
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srvs[slot]->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS)
            continue;
        ID3D11Resource* res = nullptr;
        srvs[slot]->GetResource(&res);
        const Widened w = widened_of(res);
        release(res);
        if (w.widened)
            hits[nHits++] = {slot, w};
    }
    const auto done = [&] {
        for (ID3D11ShaderResourceView*& v : srvs)
            release(v);
        release(ps);
    };
    if (!nHits) {
        done();
        return;
    }
    const auto it = sizeHint_.find(ps);
    const SizeHint hint = it == sizeHint_.end() ? SizeHint::Unknown : it->second;
    if (it == sizeHint_.end()) {
        if (sizeHint_.size() >= 256)
            sizeHint_.clear();
        sizeHint_[ps] = SizeHint::Unknown;
        cb_dump(context, ps,
                printf_string("the mid-scene depth copy's shape in eye %d (ac_depth_copy_fix: its constants read at the "
                              "shader's first such draw)",
                              tracker_.eye()),
                true);
    }
    if (hint != SizeHint::Real) {
        done();
        return;
    }
    // Fed the real width: the stretched copy of each widened multisampled view it reads, for this draw.
    std::string said;
    for (uint32_t i = 0; i < nHits; ++i) {
        const Hit& h = hits[i];
        AskedCopies::Outcome outcome = AskedCopies::Outcome::Skipped;
        std::string why;
        ID3D11ShaderResourceView* copy =
            copies_.get(context, srvs[h.slot], h.w.askedW, h.w.askedH, outcome, why, h.w.w, h.w.h);
        if (!copy) {
            said += printf_string("%st%u NOT stretched (%s)", said.empty() ? "" : ", ", h.slot, why.c_str());
            continue;
        }
        stretchCopies_ += outcome == AskedCopies::Outcome::Copied ? 1 : 0;
        context->PSSetShaderResources(h.slot, 1, &copy);
        unseenSwaps_.push_back({h.slot, srvs[h.slot], copy});  // put back in on_draw_after (restore_unseen)
        srvs[h.slot] = nullptr;
        stretchDraw_ = true;
        said += printf_string("%st%u (%s x%u, the eye's %ux%u stretched over %ux%u)", said.empty() ? "" : ", ", h.slot,
                              format_name(h.w.format).c_str(), h.w.samples, h.w.askedW, h.w.askedH, h.w.w, h.w.h);
    }
    stretchDraws_ += stretchDraw_ ? 1 : 0;
    if (std::find(fixSaid_.begin(), fixSaid_.end(), ps) == fixSaid_.end() && fixSaid_.size() < kSaidMax) {
        fixSaid_.push_back(ps);
        log(printf_string("mid-scene depth copy fix (ac_depth_copy_fix 1, ac_stretch_measure 0): pixel shader %p in %s: "
                          "path STRETCH active "
                          "(its constants hold the real width): %s",
                          static_cast<const void*>(ps), pass_kind().c_str(), said.c_str()));
    }
    done();
}

void W0::cb_dump(ID3D11DeviceContext* context, ID3D11PixelShader* ps, const std::string& label, bool forFix,
                 ID3D11VertexShader* vsGiven) {
    if (dumps_.size() >= 16)
        return;
    CbDump d;
    d.ps = ps;
    d.forFix = forFix;
    d.frame = current_;
    d.label = label;
    d.sceneFrame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    const Widened& wide = depthWide_.widened ? depthWide_ : sceneWide_;
    d.realW = wide.w;
    d.askedW = wide.askedW;
    d.realH = wide.h;
    d.askedH = wide.askedH;
    ID3D11VertexShader* vs = vsGiven;
    if (vs)
        vs->AddRef();
    else
        context->VSGetShader(&vs, nullptr, nullptr);
    ID3D11DeviceContext1* c1 = nullptr;
    if (FAILED(context->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&c1))))
        c1 = nullptr;
    uint32_t slots = 0;
    for (int stage = 0; stage < 2; ++stage) {
        ID3D11Buffer* cbs[14] = {};
        UINT first[14] = {}, num[14] = {};
        if (c1)
            stage == 0 ? c1->PSGetConstantBuffers1(0, 14, cbs, first, num) : c1->VSGetConstantBuffers1(0, 14, cbs, first, num);
        else
            stage == 0 ? context->PSGetConstantBuffers(0, 14, cbs) : context->VSGetConstantBuffers(0, 14, cbs);
        for (uint32_t i = 0; i < 14; ++i) {
            if (!cbs[i])
                continue;
            D3D11_BUFFER_DESC bd = {};
            cbs[i]->GetDesc(&bd);
            D3D11_BUFFER_DESC sd = {};
            sd.ByteWidth = bd.ByteWidth;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (bd.ByteWidth && SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &d.staging[stage][i])) && d.staging[stage][i]) {
                context->CopyResource(d.staging[stage][i], cbs[i]);  // the whole buffer (read back frames later)
                d.bytes[stage][i] = bd.ByteWidth;
                d.first[stage][i] = first[i] * 16;
                d.count[stage][i] = num[i] * 16;
                ++slots;
            }
            release(cbs[i]);
        }
    }
    release(c1);
    std::string marks = "none bound";
    if (ps) {
        const PsInfo& info = ps_info(ps);
        marks = printf_string("%p (seen %s, MS-dims mark %s)", static_cast<const void*>(ps), info.seen ? "yes" : "NO",
                              info.marked ? "yes" : "no");
    }
    PsInfo psCopy = ps ? ps_info(ps) : PsInfo();
    VsInfo vsCopy = vs ? vs_info(vs) : VsInfo();
    const std::string names = shader_names(ps ? &psCopy : nullptr, vs ? &vsCopy : nullptr);
    D3D11_VIEWPORT vp[2] = {};
    UINT nvp = 2;
    context->RSGetViewports(&nvp, vp);
    D3D11_RECT sc[2] = {};
    UINT nsc = 2;
    context->RSGetScissorRects(&nsc, sc);
    ID3D11RasterizerState* rs = nullptr;
    context->RSGetState(&rs);
    D3D11_RASTERIZER_DESC rd = {};
    if (rs)
        rs->GetDesc(&rd);
    release(rs);
    const std::string scissor = !rd.ScissorEnable ? std::string("off")
                                : nsc ? printf_string("%ld,%ld..%ld,%ld", sc[0].left, sc[0].top, sc[0].right, sc[0].bottom)
                                      : std::string("on, none set");
    d.head = printf_string("%s (scene frame %llu, %s): pixel shader %s, %s, viewport %s, scissor %s", label.c_str(),
                           static_cast<unsigned long long>(sceneFramesTotal_ + 1), pass_kind().c_str(), marks.c_str(),
                           names.c_str(),
                           nvp ? printf_string("%g,%g %gx%g", vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height)
                                         .c_str()
                               : "none",
                           scissor.c_str());
    // Both stages' shader resources, now (one line a stage; eight a line at most).
    for (int stage = 0; stage < 2; ++stage) {
        constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
        ID3D11ShaderResourceView* srvs[kSlots] = {};
        stage == 0 ? context->PSGetShaderResources(0, kSlots, srvs) : context->VSGetShaderResources(0, kSlots, srvs);
        std::string list;
        uint32_t inLine = 0, lines = 0;
        for (uint32_t slot = 0; slot < kSlots; ++slot) {
            ID3D11ShaderResourceView* srv = srvs[slot];
            if (!srv)
                continue;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
            srv->GetDesc(&sd);
            ID3D11Resource* res = nullptr;
            srv->GetResource(&res);
            const CopySide side = side_of(res);
            release(res);
            const bool ms = sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ||
                            sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
            list += printf_string("%st%u %s%s view of %s%s", list.empty() ? "" : ", ", slot, format_name(sd.Format).c_str(),
                                  ms ? " MS" : "", side_text(side).c_str(),
                                  side.widened ? printf_string(" asked %ux%u", side.askedW, side.askedH).c_str() : "");
            if (++inLine == 8) {
                log(printf_string("cb dump %s (scene frame %llu): %s shader resources%s: %s", label.c_str(),
                                  static_cast<unsigned long long>(sceneFramesTotal_ + 1), stage ? "VS" : "PS",
                                  lines ? " (more)" : "", list.c_str()));
                list.clear();
                inLine = 0;
                ++lines;
            }
            release(srvs[slot]);
        }
        if (!list.empty() || !lines)
            log(printf_string("cb dump %s (scene frame %llu): %s shader resources%s: %s", label.c_str(),
                              static_cast<unsigned long long>(sceneFramesTotal_ + 1), stage ? "VS" : "PS",
                              lines ? " (more)" : "", list.empty() ? "none bound" : list.c_str()));
    }
    release(vs);
    if (!slots) {
        log(d.head + ": no constant buffer bound in either stage");
        if (forFix)
            sizeHint_[ps] = SizeHint::None;
        return;
    }
    dumps_.push_back(d);
}

void W0::read_dumps(ID3D11DeviceContext* context) {
    for (auto it = dumps_.begin(); it != dumps_.end();) {
        CbDump& d = *it;
        if (current_ < d.frame + 2) {
            ++it;
            continue;
        }
        // Every slot's copy done (the GPU runs them in order: the last one done, all are), else later.
        D3D11_MAPPED_SUBRESOURCE m[2][14] = {};
        bool waiting = false, failed = false;
        for (int stage = 0; stage < 2 && !waiting; ++stage)
            for (int i = 0; i < 14 && !waiting; ++i) {
                if (!d.staging[stage][i])
                    continue;
                const HRESULT hr =
                    context->Map(d.staging[stage][i], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m[stage][i]);
                if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    waiting = true;
                    m[stage][i].pData = nullptr;
                } else if (FAILED(hr) || !m[stage][i].pData) {
                    failed = true;
                    m[stage][i].pData = nullptr;
                }
            }
        if (waiting) {
            for (int stage = 0; stage < 2; ++stage)
                for (int i = 0; i < 14; ++i)
                    if (d.staging[stage][i] && m[stage][i].pData) {
                        context->Unmap(d.staging[stage][i], 0);
                        m[stage][i].pData = nullptr;
                    }
            if (current_ < d.frame + kReadGiveUp) {
                ++it;
                continue;
            }
            failed = true;
        }
        const SizeSet sizes = {d.realW, d.askedW, d.realH, d.askedH};
        SizeHint hint = SizeHint::None;
        bool anyRead = false, anyFlag = false;
        log(printf_string("%s (real %ux%u, asked %ux%u): its constant buffers follow, one line each (the first 64 bytes "
                          "bound, as floats then int32s; size-like values flagged)",
                          d.head.c_str(), d.realW, d.realH, d.askedW, d.askedH));
        for (int stage = 0; stage < 2; ++stage)
            for (int i = 0; i < 14; ++i) {
                if (!d.staging[stage][i])
                    continue;
                if (!waiting && m[stage][i].pData) {
                    anyRead = true;
                    const uint32_t bytes = d.bytes[stage][i];
                    const uint32_t from = d.first[stage][i] < bytes ? d.first[stage][i] : 0;
                    const uint32_t range = d.count[stage][i] ? std::min(d.count[stage][i], bytes - from) : bytes - from;
                    const uint32_t n = std::min<uint32_t>(16, range / 4);
                    uint32_t w[16] = {};
                    std::memcpy(w, static_cast<const uint8_t*>(m[stage][i].pData) + from, n * 4);
                    context->Unmap(d.staging[stage][i], 0);
                    float f[16] = {};
                    std::memcpy(f, w, sizeof(f));
                    std::string floats, ints;
                    for (uint32_t k = 0; k < n; ++k) {
                        floats += printf_string("%s%g", k ? " " : "", f[k]);
                        ints += printf_string("%s%d", k ? " " : "", static_cast<int32_t>(w[k]));
                    }
                    std::string flags = flag_values(w, n, from, sizes);
                    if (flags.size() > 600)
                        flags = flags.substr(0, 600) + " ...";
                    anyFlag = anyFlag || !flags.empty();
                    log(printf_string("cb dump %s (scene frame %llu): %s cb slot %d (%u bytes%s): f %s | i %s; %s",
                                      d.label.c_str(), d.sceneFrame, stage ? "VS" : "PS", i, bytes,
                                      from || range != bytes ? printf_string(", bound +%u..+%u", from, from + range).c_str()
                                                             : "",
                                      floats.c_str(), ints.c_str(),
                                      flags.empty() ? "no size-like value" : ("flags: " + flags).c_str()));
                    if (stage == 0) {  // 0.3.5's trigger (ac_stretch_measure 0): the pixel stage's widths as floats
                        std::string text;
                        const SizeHint h = flag_sizes(f, n, from, d.realW, d.askedW, text);
                        if (h == SizeHint::Real || (h == SizeHint::Asked && hint != SizeHint::Real))
                            hint = h;
                    }
                }
                release(d.staging[stage][i]);
            }
        if (failed && !anyRead) {
            log(d.head + ": its constant buffers couldn't be read back");
            if (d.forFix)
                sizeHint_[d.ps] = SizeHint::None;
        } else {
            if (!anyFlag)
                log(printf_string("cb dump %s: no size-like value in the first 64 bytes of any bound buffer of either "
                                  "stage (real width %u, asked %u)",
                                  d.label.c_str(), d.realW, d.askedW));
            if (d.forFix) {
                sizeHint_[d.ps] = hint;
                log(printf_string("mid-scene depth copy fix (ac_depth_copy_fix 1, ac_stretch_measure 0): pixel shader "
                                  "%p's constants hold %s: path %s",
                                  d.ps, size_hint_name(hint),
                                  hint == SizeHint::Real    ? "STRETCH (its draws read W0's stretched copy of the eye's part)"
                                  : hint == SizeHint::Asked ? "none needed (it reads the eye's part as it is)"
                                                            : "none (no width found: left as it is)"));
            }
        }
        it = dumps_.erase(it);
    }
}

void W0::grid_read(ID3D11DeviceContext* context) {
    const bool forCheck = selfCheckPending_ && midWaiting_ && midGrid_ == GridKind::Pending;
    const auto fail = [&](const char* why) {
        log(printf_string("self-check grid (scene frame %llu): %s: no contrast or squeeze judgement",
                          static_cast<unsigned long long>(sceneFramesTotal_ + 1), why));
        if (forCheck) {
            midGrid_ = GridKind::Unknown;
            mid_resolve();
        }
    };
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (!midOwnDepth_ || !checkSrv_ || !depthWide_.widened) {
        fail("A isn't W0's own read of the eye's widened depth");
        return;
    }
    if (grids_.size() >= 8 || !make_check_tools())
        return fail("its tools or its queue");
    const uint32_t gw = std::min(W, kGridMaxW), gh = std::min(H, kGridMaxH);
    if (!gridTried_) {
        gridTried_ = true;
        ID3DBlob* code = nullptr;
        D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_TEXTURE2D_DESC td = {gw, gh, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET, 0, 0};
        if (!compile("GridPoint", "ps_4_1", &code) ||
            FAILED(device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &gridPs_)) ||
            FAILED(device_->CreateBuffer(&bd, nullptr, &gridCb_)) ||
            FAILED(device_->CreateTexture2D(&td, nullptr, &gridTex_)) ||
            FAILED(device_->CreateRenderTargetView(gridTex_, nullptr, &gridRtv_))) {
            release(gridRtv_);
            release(gridTex_);
            release(gridCb_);
            release(gridPs_);
        }
        release(code);
    }
    D3D11_TEXTURE2D_DESC have = {};
    if (gridTex_)
        gridTex_->GetDesc(&have);
    if (!gridPs_ || have.Width != gw || have.Height != gh)
        return fail("its shader or texture couldn't be made (or the eye's size changed)");
    ID3D11Resource* copy = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&copy);
    ID3D11ShaderResourceView* flatSrv = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    const bool viewOk = copy && SUCCEEDED(device_->CreateShaderResourceView(copy, &sd, &flatSrv));
    release(copy);
    if (!viewOk)
        return fail("the pass's copy can't be read by a shader");
    const float k[4] = {static_cast<float>(W) / gw, static_cast<float>(H) / gh,
                        static_cast<float>(depthWide_.w) / static_cast<float>(depthWide_.askedW), static_cast<float>(W)};
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(gw), static_cast<float>(gh), 0, 1};
    deferred_->UpdateSubresource(gridCb_, 0, nullptr, k, 0, 0);
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(1, &gridRtv_, nullptr);
    deferred_->PSSetShader(gridPs_, nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {checkSrv_, flatSrv};
    deferred_->PSSetShaderResources(0, 2, views);
    deferred_->PSSetConstantBuffers(0, 1, &gridCb_);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    const bool recorded = SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list;
    release(flatSrv);
    if (!recorded)
        return fail("its command list couldn't be made");
    context->ExecuteCommandList(list, TRUE);  // the game's state as it was
    list->Release();
    GridRead g;
    D3D11_TEXTURE2D_DESC st = have;
    st.Usage = D3D11_USAGE_STAGING;
    st.BindFlags = 0;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device_->CreateTexture2D(&st, nullptr, &g.staging)) || !g.staging)
        return fail("its read-back texture couldn't be made");
    context->CopyResource(g.staging, gridTex_);
    g.w = gw;
    g.h = gh;
    g.frame = current_;
    g.check = forCheck;
    g.checkNo = selfChecks_;
    g.realW = depthWide_.w;
    g.askedW = depthWide_.askedW;
    g.sceneFrame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    grids_.push_back(g);
}

void W0::read_grids(ID3D11DeviceContext* context) {
    for (auto it = grids_.begin(); it != grids_.end();) {
        GridRead& g = *it;
        if (current_ < g.frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(g.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < g.frame + kReadGiveUp) {
            ++it;
            continue;
        }
        GridVerdict v;
        const std::string who = g.check ? printf_string("self-check %u grid (scene frame %llu)", g.checkNo, g.sceneFrame)
                                        : printf_string("ac_save grid (scene frame %llu)", g.sceneFrame);
        if (hr == S_OK && m.pData) {
            std::vector<GridPoint> points(static_cast<size_t>(g.w) * g.h);
            for (uint32_t y = 0; y < g.h; ++y)
                std::memcpy(points.data() + static_cast<size_t>(y) * g.w,
                            static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch,
                            static_cast<size_t>(g.w) * sizeof(GridPoint));
            context->Unmap(g.staging, 0);
            v = grid_verdict(points.data(), points.size(), g.realW, g.askedW);
            log(printf_string("%s: the mid-scene depth copy (B) against the eye's depth (A), %ux%u points: %s", who.c_str(),
                              g.w, g.h, grid_text(v).c_str()));
        } else {
            log(who + ": couldn't be read back");
        }
        if (g.check && midWaiting_ && midGrid_ == GridKind::Pending) {
            midGrid_ = v.kind;
            mid_resolve();
        }
        release(g.staging);
        it = grids_.erase(it);
    }
}

// ---- Eye 0's final, saved (ac_save) ----

void W0::eye0_final_done(ID3D11DeviceContext* context) {
    if (!settings_.save || !finalResource_)
        return;
    const uint64_t n = sceneFramesTotal_ + 1;
    if (std::find(saveAt_.begin(), saveAt_.end(), n) == saveAt_.end() && !is_dust_frame(n))
        return;
    if (w2Settings_.on && !is_dust_frame(n))
        return;  // (W2 saves the eye's final with its focus picture at these frames)
    const int32_t rect[4] = {0, 0, static_cast<int32_t>(tracker_.width()), static_cast<int32_t>(tracker_.height())};
    const std::string tag = printf_string("ac-W0-final-eye0-scene-frame%llu", static_cast<unsigned long long>(n));
    const bool ok = sqvfr::save_region(host_, context, finalResource_, rect, tag.c_str());
    log(printf_string("ac_save: eye 0's final at scene frame %llu %s (the \"save\" line names the file, in the captures "
                      "folder)",
                      static_cast<unsigned long long>(n), ok ? "queued" : "NOT queued"));
}

// ---- cbCamera ----

void W0::camera_copy(ID3D11DeviceContext* context) {
    ID3D11Buffer* cb = nullptr;
    context->VSGetConstantBuffers(0, 1, &cb);
    if (!cb)
        return;
    D3D11_BUFFER_DESC d = {};
    cb->GetDesc(&d);
    if (d.ByteWidth == kCameraBytes && (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = kCameraBytes;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        CameraRead r;
        if (SUCCEEDED(device_->CreateBuffer(&sd, nullptr, &r.staging)) && r.staging) {
            context->CopyResource(r.staging, cb);
            r.frame = current_;
            cameraReads_.push_back(r);
        }
    }
    cb->Release();
}

void W0::read_cameras(ID3D11DeviceContext* context) {
    for (auto it = cameraReads_.begin(); it != cameraReads_.end();) {
        if (current_ < it->frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE m = {};
        const HRESULT hr = context->Map(it->staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == S_OK && m.pData) {
            const auto* b = static_cast<const uint8_t*>(m.pData);
            const bool first = !cameraRead_;
            std::memcpy(cameraScreen_, b + kScreenOffset, sizeof(cameraScreen_));
            std::memcpy(&cameraNearFar_[0], b + kNearOffset, 4);
            std::memcpy(&cameraNearFar_[1], b + kFarOffset, 4);
            std::memcpy(cameraAlt_, b + kAltOffset, sizeof(cameraAlt_));
            std::memcpy(cameraProj_, b + 64, sizeof(cameraProj_));  // ksProjection_base's first eight floats
            cameraProjRead_ = true;
            context->Unmap(it->staging, 0);
            cameraRead_ = true;
            if (first)
                log(printf_string("cbCamera (eye 0, frame %llu): screen (+224) %gx%g (%s the offered %ux%u), near/far "
                                  "(+208/+212) %g / %g, +304..+316 %g %g %g %g",
                                  static_cast<unsigned long long>(it->frame), cameraScreen_[0], cameraScreen_[1],
                                  cameraScreen_[0] == static_cast<float>(offeredW_.load()) &&
                                          cameraScreen_[1] == static_cast<float>(offeredH_.load())
                                      ? "="
                                      : "NOT",
                                  offeredW_.load(), offeredH_.load(), cameraNearFar_[0], cameraNearFar_[1], cameraAlt_[0],
                                  cameraAlt_[1], cameraAlt_[2], cameraAlt_[3]));
        } else if (hr == DXGI_ERROR_WAS_STILL_DRAWING && current_ < it->frame + kCameraGiveUp) {
            ++it;
            continue;
        }
        release(it->staging);
        it = cameraReads_.erase(it);
    }
}

// ---- The probe's view ----

std::string W0::pass_note() const {
    const int e = tracker_.eye();
    if (e < 0)
        return "[no eye]";
    if (tracker_.phase() == Phase::Post)
        return printf_string("[post eye %d]", e);
    if (boundKind_ == BindKind::Scene)
        return printf_string("[scene eye %d group %u]", e, tracker_.group());
    return printf_string("[side eye %d after group %u]", e, tracker_.group());
}

std::string W0::frame_note(uint64_t frame) const {
    const FrameResult& r = tracker_.last();
    if (r.index == 0 || frame + 1 < current_)
        return "the tracker: not finished";
    if (!r.hadSpan)
        return "the tracker saw no eye span";
    std::string eyes;
    for (uint32_t e = 0; e < r.kept(); ++e) {
        const EyeRun& x = r.run[e];
        eyes += printf_string("%seye %u %s: %u scene groups, %u expected", e ? "; " : "", e, outcome_name(x.outcome),
                              x.groups, x.expected);
    }
    return printf_string("the tracker: %s; %s", tracker_.shape_text().c_str(), eyes.c_str());
}

}  // namespace acmod
