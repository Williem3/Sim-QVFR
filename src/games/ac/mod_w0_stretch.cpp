// Assetto Corsa's mod: W0's stretch candidates (mod_w0.h, mod_w0_logic.h "Stretch candidates"; ac_stretch_measure).
// Built with the SDK alone: every D3D11 call here is made inside the core's draw observers, straight to D3D11.
//
// Each candidate draw is measured right after it, on a grid read back frames later: the pass's output (B) against the
// eye's part of its widened source as the game bound it (A at 1:1, S where a pass mapping its output over the source's
// whole REAL width reads). Squeezed -> its draws read the stretched copy of each widened source (mod_asked_copy.h), then
// measured again; 1:1 -> left alone. One measure a candidate at a time, at most two issued a frame, eight pending.
#include "mod_w0.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <windows.h>

#include <algorithm>
#include <cstring>

#include "mod.hpp"
#include "mod_multi_view.hpp"

namespace acmod {

namespace {

template <class T> void let_go(T*& p) {
    if (p)
        p->Release();
    p = nullptr;
}

double ms_since(const LARGE_INTEGER& from) {
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    return static_cast<double>(now.QuadPart - from.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
}

constexpr size_t kMaxCandidates = 64;
constexpr uint32_t kMaxMeasuresAFrame = 2;
constexpr size_t kMaxMeasuresPending = 8;
constexpr uint32_t kMeasureMaxW = 256, kMeasureMaxH = 128;  // the grid (the eye's size, at most this)
constexpr uint64_t kMeasureGiveUp = 300;                     // frames a read back is waited for
constexpr uint64_t kSampledEvery = 600;                      // a stretched copy's GPU time sampled once a summary

// The measure's grid point: q the eye pixel; A the source there (sample 0, the samples' average), S the source where a
// pass mapping its output over the source's real size reads for q (x' = (q.x + 0.5) * real / asked, y alike; `valid`
// inside the eye's part), B the pass's output at q. mk: eye W / grid W, eye H / grid H, real / asked (x, y); mk2: the
// eye's asked width and height, the source's sample count, flags (1: the source read for one value, 2: the output).
constexpr char kMeasureShader[] = R"(
cbuffer Measure : register(b0) { float4 mk; float4 mk2; };
Texture2DMS<float4> msrc : register(t0);
Texture2D<float4> mout : register(t1);
float value(float4 c, bool scalar) { return scalar ? c.x : dot(c.rgb, float3(0.2126, 0.7152, 0.0722)); }
struct MeasureOut { float4 a : SV_Target0; float4 b : SV_Target1; };
MeasureOut Measure(float4 p : SV_Position) {
    int2 q = int2(p.xy * mk.xy);
    int eyeW = int(mk2.x), eyeH = int(mk2.y), n = max(int(mk2.z), 1), flags = int(mk2.w);
    bool scalarA = (flags & 1) != 0, scalarB = (flags & 2) != 0;
    int2 s = int2((float2(q) + 0.5) * mk.zw);
    float valid = (s.x < eyeW && s.y < eyeH) ? 1 : 0;
    s = min(s, int2(eyeW - 1, eyeH - 1));
    float aSum = 0, sSum = 0;
    [loop] for (int i = 0; i < n; ++i) {
        aSum += value(msrc.Load(q, i), scalarA);
        sSum += value(msrc.Load(s, i), scalarA);
    }
    MeasureOut o;
    o.a = float4(value(msrc.Load(q, 0), scalarA), aSum / n, value(msrc.Load(s, 0), scalarA), sSum / n);
    o.b = float4(value(mout.Load(int3(q, 0)), scalarB), valid, 0, 0);
    return o;
}
float4 FullVS(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
)";

// A format read for one value a texel: a single channel (a depth plane among them).
bool one_channel(uint32_t f) {
    switch (f) {
        case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_D16_UNORM:
            return true;
        default: return false;
    }
}

bool integer_format(uint32_t f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT: case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_X24_TYPELESS_G8_UINT: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
            return true;
        default: return false;
    }
}

std::string facts_text(bool identified, uint32_t facts) {
    if (!identified)
        return "no identity (an older core, or not seen made)";
    if (!(facts & sqvfr::kMultiViewFactExamined))
        return "bytecode not walked";
    static const struct {
        uint32_t bit;
        const char* name;
    } names[] = {{sqvfr::kMultiViewFactResinfo, "resinfo"},
                 {sqvfr::kMultiViewFactResinfoMs, "resinfo on MS"},
                 {sqvfr::kMultiViewFactSampleInfo, "sampleinfo"},
                 {sqvfr::kMultiViewFactSamplePos, "samplepos"},
                 {sqvfr::kMultiViewFactLoadMs, "ld2dms"},
                 {sqvfr::kMultiViewFactLoad, "ld"},
                 {sqvfr::kMultiViewFactLoadOffset, "a load with a texel offset"},
                 {sqvfr::kMultiViewFactSample, "sample/gather"},
                 {sqvfr::kMultiViewFactPosition, "SV_Position"}};
    std::string t;
    for (const auto& n : names)
        if (facts & n.bit)
            t += (t.empty() ? "" : ", ") + std::string(n.name);
    return t.empty() ? "none of note" : t;
}

std::string hash_text(bool identified, uint64_t hash) {
    if (!identified)
        return "<unknown>";
    char name[17];
    sqvfr::multi_view_shader_name(hash, name);
    return name;
}

}  // namespace

std::string W0::shader_names(const PsInfo* ps, const VsInfo* vs) const {
    return printf_string("PS %s [%s] VS %s [%s]", ps ? hash_text(ps->identified, ps->hash).c_str() : "none",
                         ps ? facts_text(ps->identified, ps->facts).c_str() : "-",
                         vs ? hash_text(vs->identified, vs->hash).c_str() : "none",
                         vs ? facts_text(vs->identified, vs->facts).c_str() : "-");
}

// A draw of a stretch candidate's shape: an eye's side pass in its scene part or its post, a plain full-screen draw into
// an eye-size single-sampled colour target, one viewport 0,0 WxH.
bool W0::candidate_shape(int32_t entry, uint32_t count, uint32_t instances) const {
    if (tracker_.eye() < 0 || !boundRtv_ || boundSamples_ > 1 || boundW_ != tracker_.width() ||
        boundH_ != tracker_.height())
        return false;
    if (tracker_.phase() == Phase::Scene ? boundKind_ == BindKind::Scene : tracker_.phase() != Phase::Post)
        return false;
    const bool fullScreenCount = count == 3 || count == 4 || count == 6;
    const bool plain = entry == SQVFR_D3D11_DRAW || entry == SQVFR_D3D11_DRAW_INDEXED ||
                       ((entry == SQVFR_D3D11_DRAW_INSTANCED || entry == SQVFR_D3D11_DRAW_INDEXED_INSTANCED) &&
                        instances == 1);
    const bool covers = lastVpCount_ == 1 && lastVp_[0] == 0 && lastVp_[1] == 0 &&
                        lastVp_[2] == static_cast<float>(tracker_.width()) &&
                        lastVp_[3] == static_cast<float>(tracker_.height());
    return plain && fullScreenCount && covers;
}

W0::Candidate* W0::candidate_by_id(uint32_t id) {
    for (Candidate& c : candidates_)
        if (c.id == id)
            return &c;
    return nullptr;
}

void W0::stretch_candidates(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances) {
    if (!candidate_shape(entry, count, instances))
        return;
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps)
        return;
    const PsInfo psi = ps_info(ps);  // a copy: the cache may be cleared below
    if ((marksSeen_ && !psi.seen) || psi.marked) {  // the unseen copy's or the MS-dims twin's case
        let_go(ps);
        return;
    }
    constexpr UINT kSlots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    ID3D11ShaderResourceView* srvs[kSlots] = {};
    context->PSGetShaderResources(0, kSlots, srvs);
    StretchSource found[4], unread[4];
    uint32_t nFound = 0, nUnread = 0;
    // 0.3.7 (ac_sample_scale, the core's resource record): a widened source at a register the pixel shader doesn't
    // declare is never read by it: kept apart (a candidate of those alone is NOT READ, never measured).
    const auto declares = [&](uint32_t slot) {
        return !settings_.sampleScale || !psi.resourcesKnown || ((psi.declared[slot / 32] >> (slot % 32)) & 1) != 0;
    };
    for (uint32_t slot = 0; slot < kSlots && nFound < 4; ++slot) {
        if (!srvs[slot])
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srvs[slot]->GetDesc(&sd);
        if (sd.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS || integer_format(sd.Format))
            continue;
        ID3D11Resource* res = nullptr;
        srvs[slot]->GetResource(&res);
        const Widened w = widened_of(res);
        if (w.widened) {
            const StretchSource s = {slot, res, w, static_cast<uint32_t>(sd.Format), one_channel(sd.Format)};
            if (declares(slot))
                found[nFound++] = s;
            else if (nUnread < 4)
                unread[nUnread++] = s;
        }
        let_go(res);  // compared only from here (the view holds it while bound)
    }
    // A candidate whose widened sources its shader reads none of: not read (one line when first seen, never measured).
    const bool notRead = !nFound && nUnread;
    if (notRead) {
        nFound = nUnread;
        std::copy(unread, unread + nUnread, found);
        nUnread = 0;
    }
    const auto done = [&] {
        for (ID3D11ShaderResourceView*& v : srvs)
            let_go(v);
        let_go(ps);
    };
    if (!nFound) {
        done();
        return;
    }
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    const VsInfo vsi = vs ? vs_info(vs) : VsInfo();
    // Found by its key: its shaders, its target's format, its widened sources (slot, texture, sizes).
    Candidate* c = nullptr;
    for (Candidate& k : candidates_) {
        if (k.ps != ps || k.vs != vs || k.targetFormat != boundFormat_ || k.nSources != nFound)
            continue;
        bool same = true;
        for (uint32_t i = 0; i < nFound && same; ++i)
            same = k.sources[i].slot == found[i].slot && k.sources[i].resource == found[i].resource &&
                   k.sources[i].w.w == found[i].w.w && k.sources[i].w.h == found[i].w.h &&
                   k.sources[i].w.askedW == found[i].w.askedW && k.sources[i].viewFormat == found[i].viewFormat;
        if (same) {
            c = &k;
            break;
        }
    }
    if (!c) {
        if (candidates_.size() >= kMaxCandidates) {
            if (!candidatesFullSaid_) {
                candidatesFullSaid_ = true;
                log(printf_string("session %u: more than %zu stretch candidates: the rest left as they are (not counted)",
                                  sessions_, kMaxCandidates));
            }
            let_go(vs);
            done();
            return;
        }
        Candidate k;
        k.id = nextCandidate_++;
        k.ps = ps;
        k.vs = vs;
        k.targetFormat = boundFormat_;
        k.nSources = nFound;
        std::copy(found, found + nFound, k.sources);
        std::string reads;
        for (uint32_t i = 0; i < nFound; ++i) {
            const StretchSource& src = found[i];
            reads += printf_string("%st%u %s view of a widened %s x%u %ux%u (asked %ux%u)%s", i ? ", " : "", src.slot,
                                   format_name(src.viewFormat).c_str(), format_name(src.w.format).c_str(), src.w.samples,
                                   src.w.w, src.w.h, src.w.askedW, src.w.askedH, src.scalar ? " (one value a texel)" : "");
        }
        k.what = printf_string("%s, %s x1 %ux%u <- %s", pass_kind().c_str(), format_name(boundFormat_).c_str(), boundW_,
                               boundH_, reads.c_str());
        // 0.3.7: its sources all sampled through a Texture2D declaration, a twin there: squeezed -> its twin.
        k.rescalable = settings_.sampleScale && !notRead && psi.scaleTwin != nullptr;
        for (uint32_t i = 0; i < nFound && k.rescalable; ++i)
            k.rescalable = ((psi.scaleRegisters[found[i].slot / 32] >> (found[i].slot % 32)) & 1) != 0;
        std::string unreadText;
        for (uint32_t i = 0; i < nUnread; ++i)
            unreadText += printf_string("%st%u", i ? ", " : "", unread[i].slot);
        const std::string how =
            !settings_.sampleScale ? std::string()
            : !psi.resourcesKnown  ? std::string("; its declared registers not known (no resource record: an older core)")
            : printf_string("; its pixel shader %s%s%s", k.rescalable ? "samples it through a Texture2D declaration and "
                                                                       "has its sample-scale twin (squeezed -> the twin, "
                                                                       "the stretch the fallback)"
                                                         : "has no sample-scale twin for it (squeezed -> the stretch)",
                            unreadText.empty() ? "" : "; not declared by it (never read): ", unreadText.c_str());
        if (notRead) {
            k.state = StretchState::NotRead;
            log(printf_string("session %u: stretch candidate %u: %s; pixel shader %p, vertex shader %p; %s: its pixel shader "
                              "declares none of these registers (the core's resource record), so nothing it draws reads "
                              "them => %s",
                              sessions_, k.id, shader_names(&psi, vs ? &vsi : nullptr).c_str(),
                              static_cast<const void*>(ps), static_cast<const void*>(vs), k.what.c_str(),
                              stretch_state_name(k.state)));
        } else {
            log(printf_string("session %u: stretch candidate %u: %s; pixel shader %p, vertex shader %p (%s, %u vertices); "
                              "%s: measured right after its draw (its output against the source's eye part at 1:1 and "
                              "squeezed to %.3f of its width)%s",
                              sessions_, k.id, shader_names(&psi, vs ? &vsi : nullptr).c_str(),
                              static_cast<const void*>(ps), static_cast<const void*>(vs),
                              entry == SQVFR_D3D11_DRAW         ? "Draw"
                              : entry == SQVFR_D3D11_DRAW_INDEXED ? "DrawIndexed"
                                                                  : "an instanced draw",
                              count, k.what.c_str(),
                              found[0].w.w ? static_cast<double>(found[0].w.askedW) / found[0].w.w : 0.0, how.c_str()));
        }
        candidates_.push_back(k);
        c = &candidates_.back();
    }
    ++c->draws;
    // Measured after this draw when due (undecided, or stretched and not verified yet).
    if (measureFrameCounted_ != current_) {
        measureFrameCounted_ = current_;
        measuresThisFrame_ = 0;
    }
    // 0.9.17, the fence cycle's phase d: a rescaled candidate draws with its stretched copies instead of its twin (and
    // isn't measured meanwhile: its verdict stays the twin's).
    const bool scaleOff =
        fenceVar_.noScaleTwin && (c->state == StretchState::Rescaled || c->state == StretchState::RescaleVerified);
    if (!scaleOff &&
        (c->state == StretchState::Undecided || c->state == StretchState::Stretched ||
         c->state == StretchState::Rescaled) &&
        !c->inFlight && current_ >= c->nextFrame && measuresThisFrame_ < kMaxMeasuresAFrame &&
        measures_.size() < kMaxMeasuresPending) {
        measureCandidate_ = static_cast<int>(c - candidates_.data());
        let_go(measureSrv_);
        measureSrv_ = srvs[c->sources[0].slot];  // the game's view (the stretched copy goes in its slot below)
        measureSrv_->AddRef();
        measureSample0_ = c->sources[0].scalar;
        c->inFlight = true;
        ++measuresThisFrame_;
        if (!c->dumped && settings_.checks) {  // its constants and resources, at its first measured draw (ac_checks)
            c->dumped = true;
            cb_dump(context, ps, printf_string("stretch candidate %u", c->id), false, vs);
        }
    }
    // Rescaled (0.3.7): its sample-scale twin bound for this draw, each source's row asked / real (no copy).
    if (!scaleOff && (c->state == StretchState::Rescaled || c->state == StretchState::RescaleVerified) &&
        bind_scale_twin(context, psi.scaleTwin, *c)) {
        scaleDraw_ = true;
        ++c->scaledDraws;
        ++counts_.scaleDraws;
        ++sinceSummary_.scaleDraws;
    }
    // Stretched: each widened source's stretched copy (the eye's part over the whole real size) for this draw.
    if (scaleOff || c->state == StretchState::Stretched || c->state == StretchState::Verified) {
        const bool timed = settings_.checks && (current_ % kSampledEvery == kSampledEvery - 2 || c->stretchedDraws == 0);
        for (uint32_t i = 0; i < c->nSources; ++i) {
            const StretchSource& src = c->sources[i];
            ID3D11ShaderResourceView* game = srvs[src.slot];
            if (!game)
                continue;
            if (timed)
                copies_.time_next();
            LARGE_INTEGER t0;
            QueryPerformanceCounter(&t0);
            AskedCopies::Outcome outcome = AskedCopies::Outcome::Skipped;
            std::string why;
            ID3D11ShaderResourceView* copy =
                copies_.get(context, game, src.w.askedW, src.w.askedH, outcome, why, src.w.w, src.w.h);
            const double ms = ms_since(t0);
            counts_.stretchIssueMs += ms;
            sinceSummary_.stretchIssueMs += ms;
            if (!copy) {
                if (c->stretchedDraws == 0)
                    log(printf_string("session %u: stretch candidate %u: t%u NOT stretched (%s): the draw reads it as it is",
                                      sessions_, c->id, src.slot, why.c_str()));
                continue;
            }
            const bool made = outcome == AskedCopies::Outcome::Copied;
            stretchCopies_ += made ? 1 : 0;
            (made ? counts_.stretchCopies : counts_.stretchReused) += 1;
            (made ? sinceSummary_.stretchCopies : sinceSummary_.stretchReused) += 1;
            context->PSSetShaderResources(src.slot, 1, &copy);
            unseenSwaps_.push_back({src.slot, game, copy});  // put back in on_draw_after (restore_unseen)
            srvs[src.slot] = nullptr;
            stretchDraw_ = true;
        }
        if (stretchDraw_) {
            stretchMeasured_ = true;
            ++c->stretchedDraws;
            ++stretchDraws_;
            ++counts_.stretchDraws;
            ++sinceSummary_.stretchDraws;
        }
    }
    let_go(vs);
    done();
}

void W0::other_scale_reader(ID3D11DeviceContext* context, int32_t entry, uint32_t count, uint32_t instances) {
    if ((entry != SQVFR_D3D11_DRAW && entry != SQVFR_D3D11_DRAW_INDEXED) || (count != 3 && count != 4 && count != 6) ||
        !boundRtv_ || !singleColourOnly_ || boundSamples_ != 1 || !boundW_ || !boundH_ || lastVpCount_ != 1 ||
        lastVp_[0] != 0 || lastVp_[1] != 0 || lastVp_[2] != static_cast<float>(boundW_) ||
        lastVp_[3] != static_cast<float>(boundH_) || candidate_shape(entry, count, instances))
        return;  // Leave measured candidates, partial viewports and instanced or geometry passes alone.
    ID3D11PixelShader* ps = nullptr;
    context->PSGetShader(&ps, nullptr, nullptr);
    if (!ps)
        return;
    const PsInfo psi = ps_info(ps);  // a copy: the cache may be cleared below
    let_go(ps);
    if (!psi.scaleTwin || psi.marked)
        return;
    Candidate k;
    for (uint32_t slot = 0; slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++slot) {
        if (((psi.scaleRegisters[slot / 32] >> (slot % 32)) & 1) == 0)
            continue;
        ID3D11ShaderResourceView* srv = nullptr;
        context->PSGetShaderResources(slot, 1, &srv);
        if (!srv)
            continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srv->GetDesc(&sd);
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        const Widened w = widened_of(res);
        if (w.widened && sd.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS) {
            if (k.nSources == 4 || boundW_ != w.askedW / 2 || boundH_ != w.askedH / 2) {
                let_go(res);
                let_go(srv);
                return;  // Never correct only part of a draw.
            }
            k.sources[k.nSources++] = {slot, res, w, static_cast<uint32_t>(sd.Format), one_channel(sd.Format)};
        }
        let_go(res);  // compared only from here (the view holds it while bound)
        let_go(srv);
    }
    if (!k.nSources)
        return;
    const bool bound = bind_scale_twin(context, psi.scaleTwin, k);
    scaleDraw_ = scaleDraw_ || bound;
    const OtherScaleSaid said = {psi.hash, tracker_.eye(), boundW_, boundH_};
    if (otherScaleSaid_.size() >= 24 ||
        std::any_of(otherScaleSaid_.begin(), otherScaleSaid_.end(), [&](const OtherScaleSaid& s) {
            return s.ps == said.ps && s.eye == said.eye && s.w == said.w && s.h == said.h;
        }))
        return;
    otherScaleSaid_.push_back(said);
    log(printf_string("session %u, frame %llu: another reader of a widened texture: PS %s, %s, into %s x%u %ux%u: its "
                      "sample-scale twin %s",
                      sessions_, static_cast<unsigned long long>(current_), hash_text(psi.identified, psi.hash).c_str(),
                      pass_kind().c_str(), format_name(boundFormat_).c_str(), boundSamples_, boundW_, boundH_,
                      bound ? "bound for its draws (the UV scaled to the eye's part)" : "NOT bound"));
}

bool W0::make_measure_tools() {
    if (measureTried_)
        return measurePs_ != nullptr;
    measureTried_ = true;
    if (!make_check_tools())  // the deferred context and the full-screen vertex shader
        return false;
    const uint32_t W = tracker_.width(), H = tracker_.height();
    measureW_ = std::min(W, kMeasureMaxW);
    measureH_ = std::min(H, kMeasureMaxH);
    ID3DBlob *code = nullptr, *errors = nullptr;
    const D3D11_BUFFER_DESC bd = {32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const D3D11_TEXTURE2D_DESC td = {measureW_, measureH_, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                     D3D11_BIND_RENDER_TARGET, 0, 0};
    bool ok = SUCCEEDED(D3DCompile(kMeasureShader, sizeof(kMeasureShader) - 1, "ac_w0_measure", nullptr, nullptr, "Measure",
                                   "ps_4_1", 0, 0, &code, &errors)) &&
              code &&
              SUCCEEDED(device_->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &measurePs_)) &&
              SUCCEEDED(device_->CreateBuffer(&bd, nullptr, &measureCb_));
    for (int i = 0; ok && i < 2; ++i)
        ok = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &measureTex_[i])) &&
             SUCCEEDED(device_->CreateRenderTargetView(measureTex_[i], nullptr, &measureRtv_[i]));
    let_go(code);
    let_go(errors);
    if (!ok) {
        let_go(measurePs_);
        let_go(measureCb_);
        for (int i = 0; i < 2; ++i) {
            let_go(measureRtv_[i]);
            let_go(measureTex_[i]);
        }
        log("stretch candidates: the measure's shader or textures couldn't be made: candidates stay undecided");
    }
    return ok;
}

// Right after a candidate's draw: the grid (A, S from the game's source view; B the output) drawn on W0's deferred context
// and executed restoring the game's state, copied for reading back (read_measures).
void W0::measure_after(ID3D11DeviceContext* context) {
    const int index = measureCandidate_;
    measureCandidate_ = -1;
    ID3D11ShaderResourceView* source = measureSrv_;
    measureSrv_ = nullptr;
    if (index < 0 || static_cast<size_t>(index) >= candidates_.size()) {
        let_go(source);
        return;
    }
    Candidate& c = candidates_[static_cast<size_t>(index)];
    const auto fail = [&](const char* why) {
        c.inFlight = false;
        c.nextFrame = current_ + kStretchRetryFrames;
        if (++c.tries >= kStretchMaxTries)
            c.nextFrame = UINT64_MAX;
        log(printf_string("session %u: stretch candidate %u: no measure (%s)%s", sessions_, c.id, why,
                          c.nextFrame == UINT64_MAX ? ": no more tries" : ": tried again later"));
        let_go(source);
    };
    if (!source)
        return fail("its source view is gone");
    if (!make_measure_tools())
        return fail("the measure's tools couldn't be made");
    const uint32_t W = tracker_.width(), H = tracker_.height();
    if (measureW_ != std::min(W, kMeasureMaxW) || measureH_ != std::min(H, kMeasureMaxH))
        return fail("the eye's size changed since the measure's textures were made");
    // B: the output through a view of its own (or a copy of it when its texture can't be read by a shader).
    ID3D11Resource* out = nullptr;
    if (boundRtv_)
        static_cast<ID3D11View*>(boundRtv_)->GetResource(&out);
    if (!out)
        return fail("the pass's target is gone");
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    static_cast<ID3D11RenderTargetView*>(boundRtv_)->GetDesc(&rd);
    D3D11_SHADER_RESOURCE_VIEW_DESC bsd = {};
    bsd.Format = rd.Format;
    bsd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    bsd.Texture2D.MostDetailedMip = rd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? rd.Texture2D.MipSlice : 0;
    bsd.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* outSrv = nullptr;
    ID3D11Texture2D* outCopy = nullptr;
    if (FAILED(device_->CreateShaderResourceView(out, &bsd, &outSrv))) {
        outSrv = nullptr;
        ID3D11Texture2D* t = nullptr;
        if (SUCCEEDED(out->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t) {
            D3D11_TEXTURE2D_DESC td = {};
            t->GetDesc(&td);
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = 0;
            td.MiscFlags = 0;
            td.Usage = D3D11_USAGE_DEFAULT;
            if (SUCCEEDED(device_->CreateTexture2D(&td, nullptr, &outCopy)) && outCopy) {
                context->CopyResource(outCopy, t);
                if (FAILED(device_->CreateShaderResourceView(outCopy, &bsd, &outSrv)))
                    outSrv = nullptr;
            }
            let_go(t);
        }
    }
    let_go(out);
    if (!outSrv) {
        let_go(outCopy);
        return fail("its output can't be read by a shader, nor copied into a texture that can");
    }
    const StretchSource& src = c.sources[0];
    const float k[8] = {static_cast<float>(W) / measureW_,
                        static_cast<float>(H) / measureH_,
                        src.w.askedW ? static_cast<float>(src.w.w) / static_cast<float>(src.w.askedW) : 1.0f,
                        src.w.askedH ? static_cast<float>(src.w.h) / static_cast<float>(src.w.askedH) : 1.0f,
                        static_cast<float>(src.w.askedW),
                        static_cast<float>(src.w.askedH),
                        static_cast<float>(std::max(1u, src.w.samples)),
                        static_cast<float>((src.scalar ? 1 : 0) | (one_channel(rd.Format) ? 2 : 0))};
    const D3D11_VIEWPORT vp = {0, 0, static_cast<float>(measureW_), static_cast<float>(measureH_), 0, 1};
    deferred_->UpdateSubresource(measureCb_, 0, nullptr, k, 0, 0);
    deferred_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    deferred_->VSSetShader(checkVs_, nullptr, 0);
    deferred_->RSSetViewports(1, &vp);
    deferred_->OMSetRenderTargets(2, measureRtv_, nullptr);
    deferred_->PSSetShader(measurePs_, nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {source, outSrv};
    deferred_->PSSetShaderResources(0, 2, views);
    deferred_->PSSetConstantBuffers(0, 1, &measureCb_);
    deferred_->Draw(3, 0);
    ID3D11CommandList* list = nullptr;
    const bool recorded = SUCCEEDED(deferred_->FinishCommandList(FALSE, &list)) && list;
    let_go(outSrv);
    let_go(outCopy);
    let_go(source);
    if (!recorded)
        return fail("its command list couldn't be made");
    context->ExecuteCommandList(list, TRUE);  // the game's state as it was
    list->Release();
    MeasureRead m;
    for (int i = 0; i < 2; ++i) {
        D3D11_TEXTURE2D_DESC st = {measureW_, measureH_, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_STAGING,
                                   0, D3D11_CPU_ACCESS_READ, 0};
        if (FAILED(device_->CreateTexture2D(&st, nullptr, &m.staging[i])) || !m.staging[i]) {
            let_go(m.staging[0]);
            let_go(m.staging[1]);
            return fail("its read-back textures couldn't be made");
        }
        context->CopyResource(m.staging[i], measureTex_[i]);
    }
    m.w = measureW_;
    m.h = measureH_;
    m.frame = current_;
    m.candidate = c.id;
    m.session = sessions_;
    m.sample0 = measureSample0_;
    m.during = c.state;
    m.sceneFrame = static_cast<unsigned long long>(sceneFramesTotal_ + 1);
    measures_.push_back(m);
    ++counts_.measures;
    ++sinceSummary_.measures;
}

void W0::read_measures(ID3D11DeviceContext* context) {
    for (auto it = measures_.begin(); it != measures_.end();) {
        MeasureRead& m = *it;
        if (current_ < m.frame + 2) {
            ++it;
            continue;
        }
        D3D11_MAPPED_SUBRESOURCE a = {}, b = {};
        HRESULT ha = context->Map(m.staging[0], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &a);
        HRESULT hb = ha == S_OK ? context->Map(m.staging[1], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &b) : E_FAIL;
        if ((ha == DXGI_ERROR_WAS_STILL_DRAWING || hb == DXGI_ERROR_WAS_STILL_DRAWING) && current_ < m.frame + kMeasureGiveUp) {
            if (ha == S_OK)
                context->Unmap(m.staging[0], 0);
            if (hb == S_OK)
                context->Unmap(m.staging[1], 0);
            ++it;
            continue;
        }
        Candidate* c = m.session == sessions_ ? candidate_by_id(m.candidate) : nullptr;
        MeasureVerdict v;
        bool read = false;
        if (ha == S_OK && hb == S_OK && a.pData && b.pData) {
            std::vector<MeasurePoint> points(static_cast<size_t>(m.w) * m.h);
            for (uint32_t y = 0; y < m.h; ++y) {
                const auto* ra = reinterpret_cast<const float*>(static_cast<const uint8_t*>(a.pData) + y * a.RowPitch);
                const auto* rb = reinterpret_cast<const float*>(static_cast<const uint8_t*>(b.pData) + y * b.RowPitch);
                for (uint32_t x = 0; x < m.w; ++x) {
                    MeasurePoint& p = points[static_cast<size_t>(y) * m.w + x];
                    p.a0 = ra[x * 4 + 0];
                    p.aAvg = ra[x * 4 + 1];
                    p.s0 = ra[x * 4 + 2];
                    p.sAvg = ra[x * 4 + 3];
                    p.b = rb[x * 4 + 0];
                    p.valid = rb[x * 4 + 1];
                }
            }
            read = true;
            if (c)
                v = measure_verdict(points.data(), points.size(), m.sample0);
        }
        if (ha == S_OK)
            context->Unmap(m.staging[0], 0);
        if (hb == S_OK)
            context->Unmap(m.staging[1], 0);
        let_go(m.staging[0]);
        let_go(m.staging[1]);
        if (c && c->state == m.during) {
            c->inFlight = false;
            ++c->tries;
            bool retry = false, gaveUp = false;
            const Geometry g = read ? v.kind : Geometry::Undecided;
            const StretchState before = c->state;
            const StretchState after = stretch_next(before, g, c->tries, retry, gaveUp, c->rescalable);
            const std::string numbers = read ? measure_text(v) : std::string("couldn't be read back");
            const char* how = before == StretchState::Stretched  ? "with the stretch"
                              : before == StretchState::Rescaled ? "with its sample-scale twin"
                                                                 : "as the game draws it";
            if (after == StretchState::Reverted) {
                log(printf_string("session %u: stretch did not correct candidate %u (%s): measure at scene frame %llu (try "
                                  "%u, %s): %s => the stretch OFF again: %s",
                                  m.session, c->id, c->what.c_str(), m.sceneFrame, c->tries, how, numbers.c_str(),
                                  stretch_state_name(after)));
            } else {
                log(printf_string("session %u: stretch candidate %u: measure at scene frame %llu (try %u, %s): %s => %s%s",
                                  m.session, c->id, m.sceneFrame, c->tries, how, numbers.c_str(),
                                  stretch_state_name(after),
                                  after == StretchState::Stretched && before == StretchState::Undecided
                                      ? ": its draws read W0's stretched copy of each widened source from now on"
                                  : after == StretchState::Rescaled
                                      ? ": its draws use its sample-scale twin from now on (the UV scaled to the eye's "
                                        "part, no copy)"
                                  : after == StretchState::Stretched && before == StretchState::Rescaled
                                      ? ": the twin didn't correct it: the fallback, its draws read W0's stretched copy "
                                        "of each widened source from now on"
                                  : retry  ? printf_string(": tried again in %u frames", kStretchRetryFrames).c_str()
                                  : gaveUp ? printf_string(": no judgement after %u tries, left as it is (CHECK)",
                                                           kStretchMaxTries).c_str()
                                           : ""));
            }
            c->state = after;
            if (after != before)
                c->tries = 0;
            c->nextFrame = gaveUp ? UINT64_MAX : retry ? current_ + kStretchRetryFrames : current_;
        } else if (c) {
            c->inFlight = false;
        }
        it = measures_.erase(it);
    }
}

void W0::release_measures() {
    for (MeasureRead& m : measures_) {
        let_go(m.staging[0]);
        let_go(m.staging[1]);
    }
    measures_.clear();
    for (Candidate& c : candidates_)
        c.inFlight = false;
    let_go(measureSrv_);
    measureCandidate_ = -1;
    let_go(measurePs_);
    let_go(measureCb_);
    for (int i = 0; i < 2; ++i) {
        let_go(measureRtv_[i]);
        let_go(measureTex_[i]);
    }
    measureTried_ = false;
    measureW_ = measureH_ = 0;
}

}  // namespace acmod
