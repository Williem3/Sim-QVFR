// Assetto Corsa's mod, 0.9.18: the resolve watch (mod_resolve_logic.h, mod_resolve_draw.h). Built with the SDK alone.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "mod.hpp"
#include "mod_multi_view.hpp"

// ---- 0.9.18: the resolve watch, its diff measure and capture, and its trial (phases j and k of ac_qvfr_ab's cycle;
// ac_resolve_watch, ac_resolve_capture, ini only, off by default). mod_resolve_logic.h says what each is for.
//
// The frame, on the game's render thread:
//  - each eye's scene draw resets the eye's list of device calls of note (the window ends at its resolve);
//  - the eye's resolve: the first post draw writing an eye-size single-sampled float target while reading the eye's
//    multisampled scene colour (0.9.16's rule, as the fence census), or the game's ResolveSubresource of that colour;
//  - at the eye's end (eye 0: eye 1's depth clear; eye 1: the frame's end) its final picture's luma into a ring of three,
//    the frame before measured against its neighbours, a watched eye-frame said, captured;
//  - phase j: a ResolveSubresource of the scene colour done with the game's resolve pixel shader as last recorded, W4
//    seeded with that pass (the focus picture replayed as in an ordinary frame); phase k: after each resolve draw the
//    eye's part replaced by the box average (W0's own), W4 seeded with the box resolve.
namespace acmod {

namespace {

constexpr uint64_t kResolveSummaryEvery = 600;  // W0's summary period (mod_w0_internal.h kSummaryEvery)
constexpr uint64_t kResolveSampledFrames = 3;   // W0's census frames at a session's start (mod_w0_draws.cpp
                                                // kSampledFrames)
constexpr uint64_t kResolveDiffWait = 24;       // frames after a watched one before its diff line (its neighbours in)
constexpr uint64_t kResolveReadGiveUp = 120;    // a read-back not back after this many frames is dropped
constexpr size_t kResolveDiffsKept = 256;       // measured frames kept per eye
constexpr uint64_t kResolveCropAfter = 6;       // frames after a capture's frame before its crops are saved

double resolve_qpc_s(int64_t from, int64_t to) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return static_cast<double>(to - from) / static_cast<double>(f.QuadPart);
}

// A typed view of an 8-bit or float final (a typeless one read as UNORM: its stored values).
DXGI_FORMAT resolve_view_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
            return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return f;
    }
}

// A float target (the resolve draw's: 0.9.16's rule, as mod_fence.cpp's).
bool resolve_float_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R32G32B32A32_FLOAT ||
           f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
           f == DXGI_FORMAT_R32G32B32A32_TYPELESS;
}

bool resolve_tex_desc(void* resource, D3D11_TEXTURE2D_DESC& d) {
    auto* r = static_cast<ID3D11Resource*>(resource);
    ID3D11Texture2D* t = nullptr;
    if (!r || FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) || !t) return false;
    t->GetDesc(&d);
    t->Release();
    return true;
}

std::wstring resolve_wide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

}  // namespace

// ---- The session ----

void W0::resolve_session_start() {
    resolveOn_ = false;
    for (ResolveFrame& f : resolveRec_) f = ResolveFrame();
    resolveSession_ = ResolveSession();
    for (int e = 0; e < 2; ++e) {
        resolveLast_[e] = UINT64_MAX;
        resolveLastQpc_[e] = 0;
        resolvePostStarted_[e] = false;
        resolveFinal_[e] = nullptr;
        resolveSeed_[e] = ResolveSeed();
        resolveDiffs_[e].clear();
    }
    for (ResolveTrialCounts& t : resolveTrial_) t = ResolveTrialCounts();
    resolveWaiting_.clear();
    resolveMeasured_ = resolveApart_ = resolveControlJudged_ = resolveControlApart_ = 0;
    resolveCaptures_ = 0;
    resolveCapStopped_ = false;
    resolveCapStamp_.clear();
    resolveLumaSaid_ = false;
    resolveFrameQpc_ = 0;
    resolvePhase_ = -1;
    resolvePhaseSwitch_ = UINT64_MAX;
    resolveCapWork_ = UINT64_MAX;
    resolveSizeMark_ = w3c_.sizeChanges;
    resolveSessionQpc_ = 0;
    const auto named = [&](int phase) {
        return fenceCycle_ &&
               std::find(fenceSettings_.list.begin(), fenceSettings_.list.end(), phase) != fenceSettings_.list.end();
    };
    resolveTrialJ_ = named(9);
    resolveTrialK_ = named(10);
    resolveTrialL_ = named(11);
    resolve_fix_session_start();  // (0.9.19: after the cycle's phases are known)
    resolveOn_ = resolveSettings_.watch || resolveTrialJ_ || resolveTrialK_ || resolveTrialL_;
    if (!resolveOn_) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    resolveSessionQpc_ = q.QuadPart;
    std::string named3;
    for (const auto& [on, letter] :
         {std::pair<bool, char>{resolveTrialJ_, 'j'}, {resolveTrialK_, 'k'}, {resolveTrialL_, 'l'}})
        if (on) named3 += (named3.empty() ? "" : ", ") + std::string(1, letter);
    const std::string trial =
        !named3.empty()
            ? printf_string(
                  "the phases %s of ac_qvfr_ab's cycle named (j: a ResolveSubresource of an eye's scene done with the "
                  "game's own resolve draw as last seen, W4 seeded with it, whatever ac_resolve_fix says; k: every "
                  "resolve replaced by the box average, W4 seeded with the box (the control); l: the resolve fix off, "
                  "those frames the plain average as before 0.9.19)",
                  named3.c_str())
            : std::string("no trial phase in ac_qvfr_ab's cycle (name j, k or l in ac_qvfr_ab_phases)");
    log(printf_string(
        "ac resolve: on (session %u, %s): the watch %s; the capture %s; %s; device calls watched between an eye's last "
        "scene draw and its resolve: Map, UpdateSubresource, ClearState, the copies, the clears, Dispatch, other draws "
        "(queries, GetData, Flush, SetPredication and GenerateMips have no observer in the core: not seen)",
        sessions_, stock_.load() ? "the off test: the game as stock" : "a QVFR launch",
        resolveSettings_.watch
            ? "on (ac_resolve_watch 1: a line per eye-frame not resolved by the resolve draw, at most "
              "200 a session, its diff measure, the session's line)"
            : "off (ac_resolve_watch 0: the trial's counts only)",
        resolveSettings_.capture
            ? printf_string("on (ac_resolve_capture 1: the first %d such frames' final eye pictures, the frame before, "
                            "the frame and the frame after, and two %dx%d crops, PNGs in the captures folder, at most "
                            "%llu MB a session)",
                            kResolveCaptures, kResolveCrop, kResolveCrop,
                            static_cast<unsigned long long>(kResolveCaptureBytes >> 20))
                  .c_str()
            : "off (ac_resolve_capture 0)",
        trial.c_str()));
}

void W0::resolve_session_end() {
    if (resolveOn_) {
        const bool here = context_ && GetCurrentThreadId() == renderThread_.load();
        if (here) resolve_read(context_, true);
        resolve_diff_lines(true);
        const unsigned s = sessions_;
        if (resolveSettings_.watch) {
            const ResolveSession& ss = resolveSession_;
            size_t rs = 0, neither = 0;
            for (const ResolveEvent& e : ss.events) (e.by & kResolveByRs ? rs : neither) += 1;
            const ResolveGaps g = resolve_gaps(ss.events);
            const ResolvePeriod periods[] = {{kResolveSummaryEvery, "W0's summary and census"},
                                             {w1Settings_.compareEvery, "W1's and W3's compares"},
                                             {30, "W4's replay checks while a chain is unproven"},
                                             {20, "W1's A/B frames"}};
            std::string per;
            bool anyUp = false;
            for (const ResolvePeriod& p : periods) {
                bool up = false;
                per += (per.empty() ? "" : "; ") + resolve_period_text(ss.events, p, up);
                anyUp = anyUp || up;
            }
            bool workUp = false;
            const std::string work = resolve_work_shares(ss, workUp);
            log(printf_string(
                "ac resolve: session %u: %zu eye-frames not resolved by the resolve draw (by ResolveSubresource %zu, "
                "neither %zu) of %llu eye-frames with a scene drawn; in %zu distinct frames, %zu of them in both eyes; "
                "gaps between them: median %.0f frames (%.2f s), shortest %.0f frames (%.2f s); the mod's periods "
                "tested: %s; the mod's periodic work: %s -> %s; watch lines said %llu, not said (past %u) %llu",
                s, ss.events.size(), rs, neither, static_cast<unsigned long long>(ss.frames), g.frames, g.both,
                g.medianFrames, g.medianS, g.shortestFrames, g.shortestS, per.c_str(), work.c_str(),
                anyUp || workUp ? "they LINE UP with the mod's periodic work (named above)"
                                : "they line up with none of it",
                static_cast<unsigned long long>(ss.lines), kResolveLinesMax,
                static_cast<unsigned long long>(ss.notSaid)));
            bool pass = false, fails = false;
            log(resolve_gate_line(ss.events.size(), resolveMeasured_, resolveApart_, s, pass));
            log(resolve_gate_control_line(resolveControlJudged_, resolveControlApart_, s, fails));
        }
        if (resolveTrialJ_) log(resolve_trial_line('j', resolveTrial_[0], s, true));
        if (resolveTrialK_) log(resolve_trial_line('k', resolveTrial_[1], s, true));
        if (resolveTrialL_) log(resolve_trial_line('l', resolveTrial_[2], s, true));
        if (resolveCap_.eye >= 0)
            log(printf_string(
                "ac resolve capture %d (scene frame %llu, eye %d): not finished at the session's end (its "
                "crops not written)",
                resolveCap_.index, static_cast<unsigned long long>(resolveCap_.frame), resolveCap_.eye));
    }
    for (ResolvePending& p : resolvePending_) resolve_drop(p.staging);
    resolvePending_.clear();
    resolve_cap_drop();
    for (int e = 0; e < 2; ++e) {
        for (ResolveLuma& l : resolveLuma_[e]) {
            resolve_drop(l.srv);
            resolve_drop(l.rtv);
            resolve_drop(l.tex);
            l = ResolveLuma();
        }
        resolve_drop(resolveFinalSrv_[e]);
        resolve_drop(resolveFinalCopy_[e]);
        resolveFinalSrvOf_[e] = nullptr;
        resolve_drop(resolvePrev_[e]);
        resolvePrevFrame_[e] = UINT64_MAX;
    }
    resolve_fix_session_end();  // (0.9.19: its session line; the recording let go)
    resolveDraw_.release();
    resolveOn_ = false;
}

// ---- The frame ----

void W0::resolve_frame_begin(ID3D11DeviceContext* context) {
    if (!resolveOn_) return;
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    const double interval = resolveFrameQpc_ ? 1000.0 * resolve_qpc_s(resolveFrameQpc_, q.QuadPart) : 0.0;
    resolveFrameQpc_ = q.QuadPart;
    if (fencePhase_ != resolvePhase_) {
        // (the trial's counts so far as a phase ends; the switch flagged as the mod's own work)
        if (resolvePhase_ == 9 && resolveTrialJ_) log(resolve_trial_line('j', resolveTrial_[0], sessions_, false));
        if (resolvePhase_ == 10 && resolveTrialK_) log(resolve_trial_line('k', resolveTrial_[1], sessions_, false));
        if (resolvePhase_ == 11 && resolveTrialL_) log(resolve_trial_line('l', resolveTrial_[2], sessions_, false));
        if (resolvePhase_ >= 0) resolvePhaseSwitch_ = current_;
        resolvePhase_ = fencePhase_;
    }
    resolve_read(context, false);
    resolve_diff_lines(false);
    ResolveFrame& f = resolveRec_[current_ % kResolveRec];
    f = ResolveFrame();
    f.frame = current_;
    f.intervalMs = interval;
    f.qpc = q.QuadPart;
    f.phase = fencePhase_;
    for (int e = 0; e < 2; ++e) {
        f.eye[e].reset(current_);
        resolvePostStarted_[e] = false;
    }
}

ResolveEyeRec* W0::resolve_eye(int e) {
    if (!resolveOn_ || e < 0 || e > 1 || current_ == UINT64_MAX) return nullptr;
    ResolveFrame& f = resolveRec_[current_ % kResolveRec];
    return f.frame == current_ ? &f.eye[e] : nullptr;
}

void W0::resolve_bind(BindKind kind) {
    const int e = tracker_.eye();
    if (ResolveEyeRec* r = resolve_eye(e)) ++r->binds;
    // The eye's final: the last eye-size 8-bit target its post binds (as W2's, whatever W2's switch).
    if (resolveOn_ && e >= 0 && e <= 1 && tracker_.phase() == Phase::Post && kind == BindKind::Final8)
        resolveFinal_[e] = boundResource_;
}

void W0::resolve_post_start(int e) {
    if (e < 0 || e > 1) return;
    resolvePostStarted_[e] = true;
    resolveFixPost_[e] = current_;  // (0.9.19: an eye-frame the fix counts)
}

void W0::resolve_draw(ID3D11DeviceContext* context) {
    const int e = tracker_.eye();
    ResolveEyeRec* r = resolve_eye(e);
    if (!r) return;
    if (tracker_.phase() == Phase::Scene && boundKind_ == BindKind::Scene) {
        r->scene_draw();
        return;
    }
    if (resolveSettings_.watch && !r->frozen) {
        ResolveCall c;
        c.kind = ResolveCallKind::Draw;
        resolve_describe(boundResource_, c);
        r->call(c);
    }
    if (tracker_.phase() == Phase::Post) {
        ++r->postDraws;
        if (r->postShaders.size() < 8) {
            ID3D11PixelShader* ps = nullptr;
            context->PSGetShader(&ps, nullptr, nullptr);
            const PsInfo info = ps ? ps_info(ps) : PsInfo();
            r->postShaders.push_back(info.identified ? info.hash : 0);
            if (ps) ps->Release();
        }
    }
}

void W0::resolve_describe(void* resource, ResolveCall& c) const {
    auto* r = static_cast<ID3D11Resource*>(resource);
    if (!r) return;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    r->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        ID3D11Buffer* b = nullptr;
        if (SUCCEEDED(r->QueryInterface(__uuidof(ID3D11Buffer), reinterpret_cast<void**>(&b))) && b) {
            D3D11_BUFFER_DESC d = {};
            b->GetDesc(&d);
            b->Release();
            c.res = 1;
            c.w = d.ByteWidth;
            c.bind = d.BindFlags;
        }
    } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d = {};
        if (resolve_tex_desc(resource, d)) {
            c.res = 2;
            c.w = d.Width;
            c.h = d.Height;
            c.format = d.Format;
            c.bind = d.BindFlags;
            c.samples = d.SampleDesc.Count;
        }
    } else {
        c.res = 3;
    }
}

void W0::resolve_call(ResolveCallKind kind, void* resource, uint32_t type) {
    if (!resolveSettings_.watch) return;
    ResolveEyeRec* r = resolve_eye(tracker_.eye());
    if (!r || r->frozen) return;
    ResolveCall c;
    c.kind = kind;
    c.type = static_cast<uint16_t>(type);
    resolve_describe(resource, c);
    r->call(c);
}

void W0::on_map(void* c, void* resource, uint32_t type) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    resolve_call(ResolveCallKind::Map, resource, type);
}

void W0::on_update_call(void* c, void* resource) {
    tick(static_cast<ID3D11DeviceContext*>(c));
    resolve_call(ResolveCallKind::Update, resource, 0);
}

// After a post draw: the first writing an eye-size single-sampled float target while reading the eye's scene colour is
// its resolve draw (0.9.16's rule): recorded for the fix and phase j (0.9.19: with the watch off too); phase k puts the
// box average in its place.
void W0::resolve_draw_after(ID3D11DeviceContext* context) {
    if (tracker_.phase() != Phase::Post || !sceneResource_) return;
    const int e = tracker_.eye();
    if (e < 0 || e > 1 || resolveDrawFrame_[e] == current_) return;  // (found already this eye-frame)
    ID3D11RenderTargetView* rtv = nullptr;
    context->OMGetRenderTargets(1, &rtv, nullptr);
    if (!rtv) return;
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rtv->GetDesc(&rd);
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    rtv->Release();
    D3D11_TEXTURE2D_DESC td = {};
    const bool target = res && resolve_tex_desc(res, td) && td.SampleDesc.Count == 1 && td.Width == offeredW_.load() &&
                        td.Height == offeredH_.load() &&
                        resolve_float_format(rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format);
    bool readsScene = false;
    if (target) {
        ID3D11ShaderResourceView* srvs[16] = {};
        context->PSGetShaderResources(0, 16, srvs);
        for (ID3D11ShaderResourceView*& v : srvs) {
            if (v && !readsScene) {
                ID3D11Resource* s = nullptr;
                v->GetResource(&s);
                readsScene = s == sceneResource_;
                resolve_drop(s);
            }
            resolve_drop(v);
        }
    }
    if (!target || !readsScene) {
        resolve_drop(res);
        return;
    }
    resolveDrawFrame_[e] = current_;
    if (ResolveEyeRec* r = resolve_eye(e)) {
        r->by |= kResolveByDraw;
        if (!r->frozen && !r->calls.empty() && r->calls.back().kind == ResolveCallKind::Draw)
            r->calls.pop_back();  // (the resolve draw itself ends the window, it isn't in it)
        r->frozen = true;
    }
    if (resolveRecord_) resolve_fix_record(context, e);  // (kept fresh in every phase)
    if (fenceVar_.resolveBox) {
        ResolveTrialCounts& t = resolveTrial_[1];
        const uint32_t w = sceneWide_.widened ? sceneWide_.askedW : td.Width,
                       h = sceneWide_.widened ? sceneWide_.askedH : td.Height;
        const DXGI_FORMAT f = rd.Format != DXGI_FORMAT_UNKNOWN ? rd.Format : td.Format;
        std::string why;
        if (copies_.resolve_part(context, res, 0, static_cast<ID3D11Resource*>(sceneResource_), 0, f, w, h, why)) {
            ++t.handled;
            w4_note_resolve(res, f);  // (W4 replays the box for the focus view, as for the game's ResolveSubresource)
        } else {
            ++t.failed;
            if (t.why.empty()) t.why = why;
        }
    }
    resolve_drop(res);
}

// The game's ResolveSubresource (before W0's own work on it): the watch's note (0.9.19: phase j's resolve moved to the
// fix, resolve_fix_rs).
void W0::resolve_rs(void* dst, void* src) {
    if (!resolveOn_ || !src || src != sceneResource_) return;
    D3D11_TEXTURE2D_DESC dd = {};
    if (!resolve_tex_desc(dst, dd) || dd.SampleDesc.Count != 1) return;
    const int e = tracker_.eye();
    ResolveEyeRec* r = resolve_eye(e);
    if (!r) return;
    if (!(r->by & kResolveByRs)) {
        r->rsPlace = place_text();
        r->rsSrc = side_text(side_of(src));
        r->rsDst = side_text(side_of(dst));
        r->rsBeforePost = !resolvePostStarted_[e];
    }
    r->by |= kResolveByRs;
    r->frozen = true;
}

// At the eye's post's first draw (w4_chain_reset): W4's resolve seeded with the game's resolve draw replayed in the
// ResolveSubresource's place (phase j, 0.9.19's fix), so the focus picture is replayed from the same chain as in an
// ordinary frame. The scene colour bound at the input slot is this eye's (the recording may be the other eye's).
bool W0::resolve_w4_seed(int e) {
    if (e < 0 || e > 1) return false;
    const ResolveSeed& s = resolveSeed_[e];
    const ResolveGameState& g = resolveFix_.state();
    if (s.frame != current_ || !s.dst || !g.valid || !g.ps || g.inputSlot < 0 || g.inputSlot > 15) return false;
    const PsInfo& info = ps_info(g.ps);
    if (!info.posTwin) return false;  // (W4 replays the resolve by its pixel-position twin)
    ID3D11ShaderResourceView* input = resolveFix_.input(device_, sceneResource_);
    if (sceneResource_ != g.inputRes && !input) return false;
    const int r = static_cast<int>(W4Role::Resolve);
    W4Pass& p = w4Pass_[r];
    p = W4Pass();
    p.seen = true;
    p.eye = e;
    p.frame = current_;
    p.ps = g.ps;
    p.ps->AddRef();
    p.twin = info.posTwin;
    p.twin->AddRef();
    for (int k = 0; k < 14; ++k) p.cb[k] = g.cbUse[k];
    p.cbRanges = g.cbRanges;
    for (int k = 0; k < 16; ++k) {
        p.samplers[k] = g.samplers[k];
        if (p.samplers[k]) p.samplers[k]->AddRef();
        p.srvs[k] = k == g.inputSlot && input ? input : g.srvs[k];
        if (p.srvs[k]) p.srvs[k]->AddRef();
    }
    p.inputSlot = g.inputSlot;
    p.inputView = g.inputFormat;
    p.target = s.dst;
    p.targetFormat = s.texFormat;
    p.rtvFormat = s.format;
    p.by = info.identified && w4_role_of(w4Shaders_, info.hash) == r ? W4By::Hash : W4By::Structure;
    p.layout = W4Layout::PosUv;
    p.vs = resolveGameVs_;
    w4Chain_.seen[r] = true;
    w4Chain_.order[r] = -1;
    w4Chain_.linked[r] = true;
    w4Chain_.by[r] = p.by;
    w4Chain_.hash[r] = info.identified ? info.hash : reinterpret_cast<uintptr_t>(g.ps);
    w4Latest_ = r;
    w4EyeChain_[e] = w4Chain_;
    return true;
}

// ---- The eye's end: its record judged, its final measured and captured ----

uint32_t W0::resolve_work(int e) const {
    uint32_t w = 0;
    if (current_ % kResolveSummaryEvery == 0) w |= kResolveWorkSummary;
    if (counts_.sceneFrames < kResolveSampledFrames || current_ % kResolveSummaryEvery == kResolveSummaryEvery - 2)
        w |= kResolveWorkCensus;
    if (carsFrame_ || carsLearn_) w |= kResolveWorkCars;
    if (w1OffFrame_) w |= kResolveWorkW1Off;
    if (w1CompareFrame_) w |= kResolveWorkW1Compare;
    if (selfCheckPending_) w |= kResolveWorkSelfCheck;
    if (e >= 0 && e <= 1 && w2Frame_[e].proof) w |= kResolveWorkW4Proof;
    if (w3c_.sizeChanges != resolveSizeMark_) w |= kResolveWorkSize;
    if (resolvePhaseSwitch_ == current_) w |= kResolveWorkPhase;
    if (resolveCapWork_ == current_) w |= kResolveWorkCapture;
    if (quiet_) w |= kResolveWorkQuiet;
    if (fenceOn_) w |= kResolveWorkFence;
    return w;
}

std::string W0::resolve_w4_text(int e) const {
    if (stock_.load()) return "W4 not running (the off test)";
    if (!w4Settings_.on || !w2Settings_.on) return "W4 off this launch";
    const W4ChainSeen& c = w4EyeChain_[e];
    std::string seen;
    for (int r = 0; r < kW4Roles; ++r)
        if (c.seen[r])
            seen += printf_string("%s%s (%s, %s)", seen.empty() ? "" : ", ", w4_role_name(static_cast<W4Role>(r)),
                                  w4_by_name(c.by[r]), c.linked[r] ? "linked" : "NOT linked");
    for (int k = 0; k < c.extras && k < kW4MaxExtra; ++k)
        seen += printf_string("%sextra %d (%s)", seen.empty() ? "" : ", ", k + 1,
                              c.extraLinked[k] ? "linked" : "NOT linked");
    std::string outcome;
    if (w4Done_[e] == current_) {
        const W4ProofState st = w4Proof_.state(w4DoneSig_[e]);
        outcome = printf_string("replayed (%s%s)",
                                w4DoneHw_[e] ? "its resolve the box, as ResolveSubresource"
                                             : "its "
                                               "resolve "
                                               "the "
                                               "game's",
                                w4DoneKnown_[e] || st == W4ProofState::Proven
                                    ? ", shown"
                                    : ", a chain by structure not proven: W3's transfer shown");
    } else if (w4WhyFrame_[e] == current_) {
        outcome = "not replayed: " + w4Why_[e] + " (W3's transfer shown)";
    } else {
        outcome = "not replayed (W3's transfer shown)";
    }
    return "W4's chain seen: " + (seen.empty() ? std::string("no pass") : seen) + "; the focus picture " + outcome;
}

void W0::resolve_eye_end(ID3D11DeviceContext* context, int e) {
    resolve_fix_eye_end(e);  // (0.9.19: the fix's own counts, whatever the watch)
    ResolveEyeRec* rp = resolve_eye(e);
    if (!rp) return;
    ResolveEyeRec& r = *rp;
    ResolveFrame& f = resolveRec_[current_ % kResolveRec];
    const uint32_t work = resolve_work(e);
    f.work |= work;
    const bool scene = r.sceneDraws > 0;
    const bool watched = resolve_watched(r.by, r.sceneDraws);
    ResolveSession& ss = resolveSession_;
    if (scene) {
        ++ss.frames;
        for (int b = 0; b < kResolveWorks; ++b) ss.workFrames[b] += (work >> b) & 1u;
        const int ph = fencePhase_ == 9 ? 0 : fencePhase_ == 10 ? 1 : fencePhase_ == 11 ? 2 : -1;
        if (ph >= 0) {
            ResolveTrialCounts& t = resolveTrial_[ph];
            ++t.frames;
            t.rs += (r.by & kResolveByRs) ? 1 : 0;
            t.focusFollowed += w4Done_[e] == current_ ? 1 : 0;
        }
    }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    if (watched && resolveSettings_.watch) {
        ResolveEvent ev;
        ev.frame = current_;
        ev.eye = e;
        ev.s = resolveSessionQpc_ ? resolve_qpc_s(resolveSessionQpc_, q.QuadPart) : 0.0;
        ev.work = work;
        ev.by = r.by;
        ss.events.push_back(ev);
        resolve_watch_line(e, r, f, q.QuadPart);
        resolveLast_[e] = current_;
        resolveLastQpc_[e] = q.QuadPart;
        ResolveWaiting w;
        w.frame = current_;
        w.eye = e;
        w.by = r.by;
        resolveWaiting_.push_back(w);
    }
    if (!resolveSettings_.watch || !scene) return;
    resolve_measure(context, e, watched);
}

void W0::resolve_watch_line(int e, const ResolveEyeRec& r, const ResolveFrame& f, int64_t qpc) {
    ResolveSession& ss = resolveSession_;
    if (ss.lines >= kResolveLinesMax) {
        ++ss.notSaid;
        return;
    }
    ++ss.lines;
    const ResolveFrame& b = resolveRec_[(current_ + kResolveRec - 1) % kResolveRec];
    const bool before = b.frame + 1 == current_;
    const ResolveEyeRec* rb = before ? &b.eye[e] : nullptr;
    const std::string last =
        resolveLast_[e] == UINT64_MAX
            ? std::string("none before this session")
            : printf_string("%llu frames / %.2f s ago", static_cast<unsigned long long>(current_ - resolveLast_[e]),
                            resolve_qpc_s(resolveLastQpc_[e], qpc));
    std::string where;
    if (r.by & kResolveByRs)
        where = printf_string("in %s, %s the post's first draw; %s -> %s", r.rsPlace.c_str(),
                              r.rsBeforePost ? "before" : "AFTER", r.rsSrc.c_str(), r.rsDst.c_str());
    else
        where = "no ResolveSubresource of the scene colour and no resolve draw seen";
    std::string shaders;
    for (uint64_t h : r.postShaders) shaders += (shaders.empty() ? "" : " ") + (h ? w4_name_of(h) : std::string("?"));
    const bool sameShaders = rb && rb->postShaders == r.postShaders;
    log(printf_string(
        "ac resolve: scene frame %llu eye %d: by %s (the frame before by %s; the last such frame %s), frame interval "
        "%.1f ms (the frame before %.1f ms), where: %s; the eye's post that frame: %u draws, its first pixel shaders "
        "%s "
        "(%s the frame before's), %s; scene draws that frame %u (the frame before %s), render target binds %u (the "
        "frame before %s); device calls between the scene's last draw and the resolve that differ from the frame "
        "before: %s%s; the mod's periodic work that frame: %s; phase %s [session %u, line %llu of at most %u]",
        static_cast<unsigned long long>(current_), e, resolve_by_name(r.by), rb ? resolve_by_name(rb->by) : "?",
        last.c_str(), f.intervalMs, before ? b.intervalMs : 0.0, where.c_str(), r.postDraws,
        shaders.empty() ? "none" : shaders.c_str(),
        sameShaders ? "the same as"
        : rb        ? "NOT the same as"
                    : "no record of",
        resolve_w4_text(e).c_str(), r.sceneDraws, rb ? std::to_string(rb->sceneDraws).c_str() : "?", r.binds,
        rb ? std::to_string(rb->binds).c_str() : "?",
        rb ? resolve_calls_diff(r.calls, rb->calls).c_str() : "the frame before not recorded",
        r.callsDropped ? printf_string(" (past %zu calls %u not kept)", kResolveCallsMax, r.callsDropped).c_str() : "",
        resolve_work_text(f.work).c_str(), f.phase >= 0 ? fence_phase_name(f.phase).c_str() : "- (no cycle)", sessions_,
        static_cast<unsigned long long>(ss.lines), kResolveLinesMax));
}

// The eye's final's luma into its ring; the frame before measured (it has both neighbours now); the capture's steps.
void W0::resolve_measure(ID3D11DeviceContext* context, int e, bool watched) {
    void* fin = resolveFinal_[e];
    D3D11_TEXTURE2D_DESC fd = {};
    if (!fin || !resolve_tex_desc(fin, fd) || fd.SampleDesc.Count != 1 || !resolveDraw_.tools(device_)) return;
    // The final's view (a copy of it where it can't be read by a shader).
    if (resolveFinalSrvOf_[e] != fin || !resolveFinalSrv_[e]) {
        resolve_drop(resolveFinalSrv_[e]);
        resolve_drop(resolveFinalCopy_[e]);
        resolveFinalSrvOf_[e] = fin;
        ID3D11Resource* src = static_cast<ID3D11Resource*>(fin);
        if (!(fd.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
            D3D11_TEXTURE2D_DESC cd = fd;
            cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            cd.MiscFlags = 0;
            cd.CPUAccessFlags = 0;
            cd.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(device_->CreateTexture2D(&cd, nullptr, &resolveFinalCopy_[e]))) resolveFinalCopy_[e] = nullptr;
            src = resolveFinalCopy_[e];
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = resolve_view_format(fd.Format);
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (!src || FAILED(device_->CreateShaderResourceView(src, &sd, &resolveFinalSrv_[e])))
            resolveFinalSrv_[e] = nullptr;
    }
    if (!resolveFinalSrv_[e]) return;
    if (resolveFinalCopy_[e]) context->CopyResource(resolveFinalCopy_[e], static_cast<ID3D11Resource*>(fin));
    const uint32_t w = fd.Width, h = fd.Height;
    ResolveLuma& slot = resolveLuma_[e][current_ % 3];
    if (!slot.tex || slot.w != w || slot.h != h) {
        for (ResolveLuma& l : resolveLuma_[e]) {  // (a new size: the ring anew)
            resolve_drop(l.srv);
            resolve_drop(l.rtv);
            resolve_drop(l.tex);
            l = ResolveLuma();
        }
        for (ResolveLuma& l : resolveLuma_[e]) {
            const D3D11_TEXTURE2D_DESC ld = {w,
                                             h,
                                             1,
                                             1,
                                             DXGI_FORMAT_R8_UNORM,
                                             {1, 0},
                                             D3D11_USAGE_DEFAULT,
                                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                             0,
                                             0};
            if (FAILED(device_->CreateTexture2D(&ld, nullptr, &l.tex)) ||
                FAILED(device_->CreateRenderTargetView(l.tex, nullptr, &l.rtv)) ||
                FAILED(device_->CreateShaderResourceView(l.tex, nullptr, &l.srv))) {
                resolve_drop(l.srv);
                resolve_drop(l.rtv);
                resolve_drop(l.tex);
                return;
            }
            l.w = w;
            l.h = h;
        }
        if (!resolveLumaSaid_) {
            resolveLumaSaid_ = true;
            log(printf_string(
                "ac resolve: the diff measure (session %u): each eye's final %ux%u %s read as its luma into "
                "a ring of three R8 textures (%.1f MiB for both eyes), the frame before measured against "
                "the mean of its neighbours every frame",
                sessions_, w, h, format_name(fd.Format).c_str(), 6.0 * w * h / 1048576.0));
        }
    }
    if (!resolveDraw_.luma(context, resolveFinalSrv_[e], slot.rtv, w, h)) return;
    slot.frame = current_;
    const ResolveLuma& a = resolveLuma_[e][(current_ + 1) % 3];  // (current_ - 2)
    const ResolveLuma& m = resolveLuma_[e][(current_ + 2) % 3];  // (current_ - 1)
    if (current_ >= 2 && a.frame == current_ - 2 && m.frame == current_ - 1) {
        ResolvePending p;
        p.staging = resolveDraw_.diff(context, a.srv, m.srv, slot.srv, w, h);
        p.frame = current_ - 1;
        p.eye = e;
        p.n = kResolveBins + 1;
        p.total = w * h;
        if (p.staging) resolvePending_.push_back(p);
    }
    resolve_capture_step(context, e, watched, fin, fd, m);
}

// ---- The capture (ac_resolve_capture): the first watched frames' final eye pictures ----

void W0::resolve_cap_drop() {
    resolve_drop(resolveCap_.before);
    resolve_drop(resolveCap_.now);
    resolve_drop(resolveCap_.tiles);
    resolveCap_ = ResolveCapture();
}

uint64_t W0::resolve_cap_bytes() const {
    if (resolveCapStamp_.empty() || !host_ || !host_->captures_dir) return 0;
    const std::wstring dir = host_->captures_dir();
    const std::wstring pattern = dir + L"\\" + resolve_wide(resolveCapStamp_) + L"*.png";
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    uint64_t sum = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        sum += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return sum;
}

void W0::resolve_capture_step(ID3D11DeviceContext* context, int e, bool watched, void* fin,
                              const D3D11_TEXTURE2D_DESC& fd, const ResolveLuma& before) {
    if (!resolveSettings_.capture || resolveCapStopped_) return;
    auto* pic = static_cast<ID3D11Resource*>(fin);
    const int32_t whole[4] = {0, 0, static_cast<int32_t>(fd.Width), static_cast<int32_t>(fd.Height)};
    const auto texture = [&](ID3D11Texture2D*& t) {
        if (t) return true;
        D3D11_TEXTURE2D_DESC cd = fd;
        cd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        cd.MiscFlags = 0;
        cd.CPUAccessFlags = 0;
        cd.Usage = D3D11_USAGE_DEFAULT;
        return SUCCEEDED(device_->CreateTexture2D(&cd, nullptr, &t)) && t;
    };
    const auto save = [&](ID3D11Texture2D* t, const int32_t (&rect)[4], const char* what) {
        const std::string tag = resolveCap_.tag + "-" + what;
        resolveCapWork_ = current_;
        return t && sqvfr::save_region(host_, context, t, rect, tag.c_str());
    };
    // The capture under way: the frame after (this eye's next frame).
    ResolveCapture& c = resolveCap_;
    if (c.eye == e && c.frame + 1 == current_ && !c.afterDone) {
        ID3D11Texture2D* after = nullptr;
        c.afterDone = true;
        c.afterSaved = texture(after) && (context->CopyResource(after, pic), save(after, whole, "after"));
        resolve_drop(after);
    }
    // A new one: this watched frame, the one before (the eye's copy of it), the tile differences for the crop.
    if (watched && c.eye < 0 && resolveCaptures_ < kResolveCaptures && resolvePrev_[e] &&
        resolvePrevFrame_[e] + 1 == current_ && before.frame + 1 == current_) {
        if (resolveCapStamp_.empty()) {
            SYSTEMTIME t;
            GetLocalTime(&t);
            resolveCapStamp_ = printf_string("ac-resolve-%04u%02u%02u-%02u%02u%02u-s%u-", t.wYear, t.wMonth, t.wDay,
                                             t.wHour, t.wMinute, t.wSecond, sessions_);
        }
        const uint64_t used = resolve_cap_bytes();
        if (used + kResolveCaptureWorst > kResolveCaptureBytes) {
            resolveCapStopped_ = true;
            log(printf_string(
                "ac resolve capture: stopped (session %u): %.1f MB written, the next capture could pass "
                "%llu MB",
                sessions_, used / 1048576.0, static_cast<unsigned long long>(kResolveCaptureBytes >> 20)));
            return;
        }
        c.index = ++resolveCaptures_;
        c.eye = e;
        c.frame = current_;
        c.w = fd.Width;
        c.h = fd.Height;
        c.tag =
            resolveCapStamp_ + printf_string("c%d-e%d-f%llu", c.index, e, static_cast<unsigned long long>(current_));
        c.before = resolvePrev_[e];  // (the eye's copy of the frame before, kept; a new copy made below)
        resolvePrev_[e] = nullptr;
        resolvePrevFrame_[e] = UINT64_MAX;
        const bool nowOk = texture(c.now);
        if (nowOk) context->CopyResource(c.now, pic);
        c.beforeSaved = save(c.before, whole, "before");
        c.nowSaved = nowOk && save(c.now, whole, "frame");
        const ResolveLuma& now = resolveLuma_[e][current_ % 3];
        c.tiles = resolveDraw_.tiles(context, before.srv, now.srv, fd.Width, fd.Height, c.tw, c.th);
        c.tilesFrame = current_;
    }
    // The eye's copy of this frame (the next capture's frame before), while captures remain.
    if (resolveCaptures_ < kResolveCaptures && texture(resolvePrev_[e])) {
        context->CopyResource(resolvePrev_[e], pic);
        resolvePrevFrame_[e] = current_;
    } else if (resolveCaptures_ >= kResolveCaptures) {
        resolve_drop(resolvePrev_[e]);  // (no capture left: the copies let go)
        resolvePrevFrame_[e] = UINT64_MAX;
    }
}

// The tiles came back: the crops where the frame and the one before differ most, the capture's line.
void W0::resolve_capture_crops(ID3D11DeviceContext* context, const std::vector<uint32_t>& tiles) {
    ResolveCapture& c = resolveCap_;
    size_t best = 0;
    for (size_t k = 1; k < tiles.size(); ++k)
        if (tiles[k] > tiles[best]) best = k;
    const int tx = c.tw ? static_cast<int>(best % c.tw) : 0, ty = c.tw ? static_cast<int>(best / c.tw) : 0;
    const int cw = (std::min)(kResolveCrop, static_cast<int>(c.w)),
              ch = (std::min)(kResolveCrop, static_cast<int>(c.h));
    const int cx = tx * kResolveTile + kResolveTile / 2, cy = ty * kResolveTile + kResolveTile / 2;
    const int32_t rect[4] = {std::clamp(cx - cw / 2, 0, static_cast<int>(c.w) - cw),
                             std::clamp(cy - ch / 2, 0, static_cast<int>(c.h) - ch), cw, ch};
    resolveCapWork_ = current_;
    // (the core keeps at most 4 saves waiting: one refused is tried again next frame, for kResolveReadGiveUp frames)
    if (!c.cropBefore && c.before)
        c.cropBefore = sqvfr::save_region(host_, context, c.before, rect, (c.tag + "-before-crop").c_str());
    if (!c.cropNow && c.now)
        c.cropNow = sqvfr::save_region(host_, context, c.now, rect, (c.tag + "-frame-crop").c_str());
    const bool a = c.cropBefore, b = c.cropNow;
    if (!(a && b) && current_ < c.frame + kResolveCropAfter + kResolveReadGiveUp) return;
    const double mean = tiles.empty() ? 0.0 : tiles[best] / (255.0 * kResolveTile * kResolveTile);
    const std::wstring dir = host_ && host_->captures_dir ? host_->captures_dir() : L"?";
    log(printf_string(
        "ac resolve capture %d (scene frame %llu, eye %d): the final eye pictures of the frame before (%s), the frame "
        "(%s) and the frame after (%s), whole at most 1024 px wide, and %dx%d full-resolution crops at %d,%d of the "
        "frame before (%s) and the frame (%s), where they differ most (that tile's mean |dL| %.3f): %s-*.png in %ls "
        "(the core's save lines name each file)",
        c.index, static_cast<unsigned long long>(c.frame), c.eye, c.beforeSaved ? "queued" : "NOT queued",
        c.nowSaved ? "queued" : "NOT queued", c.afterDone ? (c.afterSaved ? "queued" : "NOT queued") : "not reached",
        rect[2], rect[3], rect[0], rect[1], a ? "queued" : "NOT queued", b ? "queued" : "NOT queued", mean,
        c.tag.c_str(), dir.c_str()));
    resolve_cap_drop();
}

// ---- The read-backs and the diff lines ----

void W0::resolve_read(ID3D11DeviceContext* context, bool wait) {
    for (auto it = resolvePending_.begin(); it != resolvePending_.end();) {
        std::vector<uint32_t> v;
        if (!ResolveDraw::read(context, it->staging, it->n, v, wait)) {
            if (current_ < it->frame + kResolveReadGiveUp) {
                ++it;
                continue;
            }
            resolveDraw_.recycle(it->staging);
            it = resolvePending_.erase(it);
            continue;
        }
        ResolveMeasured m;
        m.frame = it->frame;
        m.d = resolve_diff_of(v.data(), v[kResolveBins], it->total);
        std::vector<ResolveMeasured>& list = resolveDiffs_[it->eye];
        list.push_back(m);
        if (list.size() > kResolveDiffsKept) list.erase(list.begin());
        resolveDraw_.recycle(it->staging);
        it = resolvePending_.erase(it);
    }
    ResolveCapture& c = resolveCap_;
    if (c.tiles) {
        std::vector<uint32_t> v;
        if (ResolveDraw::read(context, c.tiles, c.tw * c.th, v, wait)) {
            resolve_drop(c.tiles);
            c.tileSums = v;
            c.tilesBack = true;
        } else if (current_ >= c.tilesFrame + kResolveReadGiveUp) {
            log(
                printf_string("ac resolve capture %d (scene frame %llu): its tile differences never came back: crops "
                              "not written",
                              c.index, static_cast<unsigned long long>(c.frame)));
            resolve_cap_drop();
        }
    }
    // (the crops once the whole pictures were written: the core keeps at most 4 saves waiting)
    if (c.tilesBack && !wait && current_ >= c.frame + kResolveCropAfter) resolve_capture_crops(context, c.tileSums);
}

void W0::resolve_diff_lines(bool final) {
    for (auto it = resolveWaiting_.begin(); it != resolveWaiting_.end();) {
        if (!final && current_ < it->frame + kResolveDiffWait) {
            ++it;
            continue;
        }
        const std::vector<ResolveMeasured>& list = resolveDiffs_[it->eye];
        std::vector<uint64_t> measured, watched;
        const ResolveDiff* own = nullptr;
        for (const ResolveMeasured& m : list) {
            measured.push_back(m.frame);
            if (m.frame == it->frame) own = &m.d;
        }
        for (const ResolveEvent& e : resolveSession_.events)
            if (e.eye == it->eye) watched.push_back(e.frame);
        const std::vector<uint64_t> around = resolve_ordinary_around(it->frame, measured, watched);
        std::vector<ResolveDiff> ordinary;
        for (uint64_t f : around)
            for (const ResolveMeasured& m : list)
                if (m.frame == f && m.d.ok) ordinary.push_back(m.d);
        if (own && own->ok) {
            log(resolve_diff_line(it->frame, it->eye, it->by, *own, ordinary, sessions_));
            ++resolveMeasured_;
            resolveApart_ += resolve_stands_apart(*own, ordinary) ? 1 : 0;
            if (ordinary.size() >= 2) {  // the control: the nearest ordinary frame judged against the others
                const std::vector<ResolveDiff> rest(ordinary.begin() + 1, ordinary.end());
                ++resolveControlJudged_;
                resolveControlApart_ += resolve_stands_apart(ordinary.front(), rest) ? 1 : 0;
            }
        } else {
            log(
                printf_string("ac resolve diff: scene frame %llu eye %d (by %s): not measured (the frames around it "
                              "weren't all drawn and read back) [session %u]",
                              static_cast<unsigned long long>(it->frame), it->eye, resolve_by_name(it->by), sessions_));
        }
        it = resolveWaiting_.erase(it);
    }
}

}  // namespace acmod
