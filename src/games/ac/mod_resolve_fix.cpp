// Assetto Corsa's mod, 0.9.19: the resolve fix (ac_resolve_fix, ini only, default 1; mod_resolve_logic.h's plan,
// mod_resolve_draw.h's ResolveFix). Built with the SDK alone.
//
// In a few frames the game resolves an eye's multisampled scene with ResolveSubresource instead of its own resolve draw;
// under QVFR W0 replaces that call by its plain average over the eye's part, which turns alpha-to-coverage fences and
// foliage against a bright sky pale and solid for that frame (recon: ac/fence-flicker-resolve). Here that frame is
// resolved with the game's resolve draw as last recorded instead.
//
// What the replay takes from where (Custom Shaders Patch 0.3.0's resolve, its pixel shader disassembled from the dump):
//  - its pixel shader: fixed (one for both eyes and every frame of a session);
//  - t0, the eye's multisampled scene colour: this call's source (a view of the mod's where the recorded view is of
//    another texture);
//  - cb10 (gHDRHint, two floats: a scale and an exponent applied to each sample before its x / (1 + x) weighting and
//    taken back out after the average): mapped by the game each frame before its resolve draw (the watch's frames lack
//    that Map). The snapshot of the newest resolve draw seen (this frame's other eye, or the frame before) stands in: a
//    flat area comes out the same whatever the values, an edge's weighting moves only as much as the values moved
//    since (the scene's exposure adapting). This frame's own values can't be known: the game didn't make them.
//  - no sampler, no other resource; the game's full-screen triangle drawn with the mod's own vertex shader
//    (SV_Position and the eye's UV, what the resolve reads).
// The record runs at each eye's resolve draw (resolve_draw_after); in an ordinary frame its whole cost is that record.
#include "mod_w0.h"

#include <windows.h>

#include <d3d11.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "mod.hpp"

namespace acmod {

namespace {

std::string fix_cb_slots(const ResolveGameState& g) {
    std::string t;
    for (int k = 0; k < 14; ++k)
        if (g.cbBound[k]) {
            t += printf_string("%sb%d", t.empty() ? "" : ", ", k);
            if (g.cbRanges.mask >> k & 1u) {
                D3D11_BUFFER_DESC d = {};
                g.cbUse[k]->GetDesc(&d);
                t += printf_string(" (bytes %u+%u of %u)", g.cbRanges.first[k] * 16, g.cbRanges.num[k] * 16, d.ByteWidth);
            }
        }
    return t.empty() ? std::string("none") : t;
}

}  // namespace

// ---- The session ----

void W0::resolve_fix_session_start() {
    resolveFix_.release();
    resolveFixC_ = ResolveFixCounts();
    for (int e = 0; e < 2; ++e)
        resolveDrawFrame_[e] = resolveFixFrame_[e] = resolveFixRsFrame_[e] = resolveFixPost_[e] = UINT64_MAX;
    for (bool& said : resolveFixSaid_) said = false;
    resolveFixNoneSaid_ = resolveFixFocusSaid_ = false;
    resolveFixRecordLines_ = 0;
    resolveFixKey_ = ResolveFixKey();
    resolveGameVs_ = 0;
    const bool stock = stock_.load(), widened = armed_.load();
    resolveFixLines_ = !stock && widened;
    resolveRecord_ = resolveFixLines_ && (resolveSettings_.fix || resolveTrialJ_);
    const std::string cycle =
        resolveTrialJ_ || resolveTrialK_ || resolveTrialL_
            ? "; ac_qvfr_ab's cycle: phase j resolves them the game's way whatever ac_resolve_fix says, phases k and l "
              "leave them the plain average"
            : "";
    if (stock)
        log(
            printf_string("ac resolve fix: off (session %u): the off test: the game's own ResolveSubresource goes "
                          "through, nothing replaced",
                          sessions_));
    else if (!widened)
        log(printf_string(
            "ac resolve fix: off (session %u): the eye's textures not widened this session (ac_widen 0, "
            "or the core refused the rule): W0 replaces no ResolveSubresource, the game's own goes through",
            sessions_));
    else if (!resolveSettings_.fix)
        log(
            printf_string("ac resolve fix: off (ac_resolve_fix 0, session %u): an eye's scene the game resolves with "
                          "ResolveSubresource left as W0's plain average, as before 0.9.19%s",
                          sessions_, cycle.c_str()));
    else
        log(printf_string(
            "ac resolve fix: on (ac_resolve_fix 1, session %u): an eye's scene the game resolves with "
            "ResolveSubresource is resolved with the game's own resolve draw as last recorded (its pixel shader, a "
            "snapshot of its constant buffers, its samplers, this call's scene colour) instead of W0's plain average; "
            "the resolve draw recorded at each eye's post (the first post draw writing an eye-size single-sample float "
            "target while reading the eye's multisampled scene colour); the focus picture by W4's replay seeded with "
            "it; the plain average where no recording fits the call (counted)%s",
            sessions_, cycle.c_str()));
}

void W0::resolve_fix_session_end() {
    if (resolveFixLines_) {
        if (current_ != UINT64_MAX) resolve_fix_eye_end(1);  // (the last frame's second eye: no frame end came for it)
        log(resolve_fix_line(resolveFixC_, sessions_, true));
        if (resolveRecord_ && !resolveFix_.seen())
            log(printf_string(
                "ac resolve fix: session %u: the game's resolve draw not recognised this session (no post draw wrote "
                "an eye-size single-sample float target while reading the eye's multisampled scene colour: another "
                "Custom Shaders Patch or Pure, post-processing off, or MSAA off): the fix did nothing; "
                "ResolveSubresource of an eye's scene %llu, left as the plain average",
                sessions_, static_cast<unsigned long long>(resolveFixC_.rs)));
    }
    resolveFix_.release();
    resolveRecord_ = resolveFixLines_ = false;
}

void W0::resolve_fix_frame_begin() {
    if (!resolveFixLines_ || quiet_ || !current_ || current_ % kResolveFixSummaryEvery != 0) return;
    log(resolve_fix_line(resolveFixC_, sessions_, false));
    if (resolveRecord_ && !resolveFix_.seen() && resolveFixC_.eyeFrames >= kResolveFixSummaryEvery &&
        !resolveFixNoneSaid_) {
        resolveFixNoneSaid_ = true;
        log(
            printf_string("ac resolve fix: session %u: no resolve draw of the game's recognised in %llu eye-frames so "
                          "far: the fix does nothing until one is (the session's line says it at the end)",
                          sessions_, static_cast<unsigned long long>(resolveFixC_.eyeFrames)));
    }
}

bool W0::resolve_fix_now() const {
    if (!resolveRecord_) return false;
    if (fenceVar_.resolveGame) return true;
    if (fenceVar_.resolveBox || fenceVar_.resolveFixOff) return false;
    return resolveSettings_.fix;
}

// ---- The record ----

void W0::resolve_fix_record(ID3D11DeviceContext* context, int e) {
    if (!device_ || !sceneResource_) return;
    const char* refuse = nullptr;
    ID3D11PixelShader* bound = nullptr;
    context->PSGetShader(&bound, nullptr, nullptr);
    if (bound) {
        if (ps_info(bound).marked)
            refuse = "its pixel shader asks the multisampled texture's size (the widened size would be read)";
        bound->Release();
    }
    if (swapped_) refuse = "W0's size fix had swapped the draw's state";
    const bool ok = resolveFix_.record(device_, context, sceneResource_, current_, e, refuse);
    ++resolveFixC_.records;
    resolveFixC_.recordsBad += ok ? 0 : 1;
    ID3D11VertexShader* vs = nullptr;
    context->VSGetShader(&vs, nullptr, nullptr);
    if (vs) {
        const VsInfo& vi = vs_info(vs);
        resolveGameVs_ = vi.identified ? vi.hash : reinterpret_cast<uintptr_t>(vs);
        vs->Release();
    }
    const ResolveGameState& g = resolveFix_.state();
    const PsInfo* info = g.ps ? &ps_info(g.ps) : nullptr;
    ResolveFixKey k;
    k.ps = info && info->identified ? info->hash : reinterpret_cast<uintptr_t>(g.ps);
    k.samples = g.samples;
    k.sceneFormat = static_cast<uint32_t>(g.sceneFormat);
    k.targetFormat = static_cast<uint32_t>(g.rtvFormat);
    k.w = g.w;
    k.h = g.h;
    k.slot = g.inputSlot;
    k.valid = g.valid;
    if (k == resolveFixKey_) return;
    const bool first = resolveFixKey_ == ResolveFixKey();
    resolveFixKey_ = k;
    if (resolveFixRecordLines_ >= kResolveFixRecordLines) return;
    ++resolveFixRecordLines_;
    log(printf_string(
        "ac resolve fix: the game's resolve draw recorded %s (session %u, frame %llu, eye %d): pixel shader %s, the "
        "scene colour %s x%u at t%d (its view %s), its target %s at %ux%u, constant buffers %s (snapshots, taken "
        "anew at every resolve draw), W4's pixel-position twin %s -> %s [line %u of at most %u a session]",
        first ? "first" : "anew (what it was made for changed)", sessions_, static_cast<unsigned long long>(current_),
        e, info && info->identified ? w4_name_of(info->hash).c_str() : "not identified",
        format_name(g.sceneFormat).c_str(), g.samples, g.inputSlot, format_name(g.inputFormat).c_str(),
        format_name(g.rtvFormat).c_str(), g.w, g.h, fix_cb_slots(g).c_str(),
        info && info->posTwin ? "there" : "NOT there (W4's replay takes its box)",
        g.valid ? "replayable" : ("NOT replayable: " + g.why).c_str(), resolveFixRecordLines_, kResolveFixRecordLines));
}

// ---- The game's ResolveSubresource of an eye's scene ----

bool W0::resolve_fix_rs(ID3D11DeviceContext* context, int e, void* dst, void* src, uint32_t format, uint32_t w,
                        uint32_t h) {
    if (e < 0 || e > 1 || !device_) return false;
    if (resolveFixRsFrame_[e] != current_) ++resolveFixC_.rs;
    resolveFixRsFrame_[e] = current_;
    const ResolveFixWhy why =
        resolveFix_.resolve(device_, context, resolveDraw_, dst, src, format, w, h, current_, resolve_fix_now());
    ++resolveFixC_.why[static_cast<int>(why)];
    const bool done = why == ResolveFixWhy::Done;
    if (fenceVar_.resolveGame) {  // (phase j's own count, as 0.9.18's)
        ResolveTrialCounts& t = resolveTrial_[0];
        ++(done ? t.handled : t.failed);
        if (!done && t.why.empty()) t.why = resolve_fix_why_text(why);
    } else if (fenceVar_.resolveFixOff) {
        ++resolveTrial_[2].handled;
    }
    if (resolveFixLines_) resolve_fix_why_line(e, why, ResolveFix::call_of(dst, src, format, w, h, current_));
    if (!done) return false;
    resolveFixFrame_[e] = current_;
    ResolveSeed& s = resolveSeed_[e];
    s.frame = current_;
    s.dst = dst;
    s.format = static_cast<DXGI_FORMAT>(format);
    D3D11_TEXTURE2D_DESC dd = {};
    ID3D11Texture2D* t = nullptr;
    if (SUCCEEDED(static_cast<ID3D11Resource*>(dst)->QueryInterface(__uuidof(ID3D11Texture2D),
                                                                    reinterpret_cast<void**>(&t))) &&
        t) {
        t->GetDesc(&dd);
        t->Release();
    }
    s.texFormat = dd.Format;
    return true;
}

// The first frame of each outcome said (the session's line counts them all).
void W0::resolve_fix_why_line(int e, ResolveFixWhy why, const ResolveFixCall& call) {
    bool& said = resolveFixSaid_[static_cast<int>(why)];
    if (said) return;
    said = true;
    const ResolveFixRecord r = resolveFix_.rec();
    const ResolveGameState& g = resolveFix_.state();
    if (why == ResolveFixWhy::Done) {
        const PsInfo& info = ps_info(g.ps);
        log(printf_string(
            "ac resolve fix: scene frame %llu eye %d: resolved the game's way (session %u, the first such frame): the "
            "resolve draw recorded at frame %llu eye %d (%llu frames before), pixel shader %s, its constant buffers "
            "as snapshot then (the game maps them each frame; this frame's weren't made: the newest seen stand in), "
            "this call's scene colour %s, into the eye's part 0,0 %ux%u as %s; the focus picture: %s",
            static_cast<unsigned long long>(current_), e, sessions_, static_cast<unsigned long long>(r.frame), r.eye,
            static_cast<unsigned long long>(current_ - r.frame),
            info.identified ? w4_name_of(info.hash).c_str() : "not identified",
            g.inputRes == sceneResource_ ? "through the recorded view" : "through a view of the mod's", call.w, call.h,
            format_name(call.format).c_str(),
            !w4Settings_.on || !w2Settings_.on ? "W4's replay off: W3's transfer (fitted against this eye's final)"
            : info.posTwin                     ? "W4's replay seeded with this resolve"
                                               : "W4's box (the shader has no pixel-position twin)"));
        return;
    }
    std::string detail;
    switch (why) {
        case ResolveFixWhy::Unreplayable:
            detail = ": " + g.why;
            break;
        case ResolveFixWhy::Samples:
            detail = printf_string(": recorded x%u, this call x%u", r.samples, call.samples);
            break;
        case ResolveFixWhy::Source:
            detail = printf_string(": recorded %s, this call %s",
                                   format_name(static_cast<DXGI_FORMAT>(r.sceneFormat)).c_str(),
                                   format_name(static_cast<DXGI_FORMAT>(call.sceneFormat)).c_str());
            break;
        case ResolveFixWhy::Format:
            detail = printf_string(": recorded %s, this call %s",
                                   format_name(static_cast<DXGI_FORMAT>(r.targetFormat)).c_str(),
                                   format_name(static_cast<DXGI_FORMAT>(call.format)).c_str());
            break;
        case ResolveFixWhy::Size:
            detail = printf_string(
                ": recorded %ux%u, this call's eye part %ux%u (re-recorded at the next resolve "
                "draw)",
                r.w, r.h, call.w, call.h);
            break;
        case ResolveFixWhy::Stale:
            detail = printf_string(": recorded at frame %llu", static_cast<unsigned long long>(r.frame));
            break;
        case ResolveFixWhy::Off:
            detail = fenceVar_.resolveFixOff ? " (the cycle's phase l)"
                     : fenceVar_.resolveBox  ? " (the cycle's phase k)"
                                             : " (ac_resolve_fix 0)";
            break;
        default:
            break;
    }
    log(printf_string(
        "ac resolve fix: scene frame %llu eye %d: left as the plain average (%s%s) (session %u; said "
        "once a session for this reason, counted in the session's line)",
        static_cast<unsigned long long>(current_), e, resolve_fix_why_text(why), detail.c_str(), sessions_));
}

// ---- The eye's end: its counts ----

void W0::resolve_fix_eye_end(int e) {
    if (!resolveFixLines_ || e < 0 || e > 1 || resolveFixPost_[e] != current_) return;
    resolveFixPost_[e] = UINT64_MAX;  // (counted once)
    ResolveFixCounts& c = resolveFixC_;
    ++c.eyeFrames;
    if (e == 1 && resolveFixRsFrame_[0] == current_ && resolveFixRsFrame_[1] == current_) ++c.both;
    if (resolveFixFrame_[e] != current_) return;
    std::string not_;
    if (w4Done_[e] == current_ && !w4DoneHw_[e]) {
        ++c.focusFollowed;
    } else if (w4Done_[e] == current_) {
        ++c.focusBox;
        not_ = "W4's replay took its box (the recorded shader has no pixel-position twin)";
    } else if (!w4Settings_.on || !w2Settings_.on || !w4Live_.load()) {
        // (W3's transfer: its source is W2's own box average in every frame, fitted against this eye's final, which
        // the fix made the game's way: the frame matches its neighbours)
        ++c.focusW3;
        not_ = "W4's replay off: W3's transfer";
    } else {
        ++c.focusNot;
        const std::string why = w4WhyFrame_[e] == current_ && !w4Why_[e].empty()
                                    ? w4Why_[e]
                                    : std::string("no replay that frame (W3's transfer shown)");
        if (c.focusNotWhy.empty()) c.focusNotWhy = why;
        not_ = "W4's replay missing: " + why;
    }
    if (!not_.empty() && !resolveFixFocusSaid_) {
        resolveFixFocusSaid_ = true;
        log(
            printf_string("ac resolve fix: scene frame %llu eye %d: resolved the game's way, the focus picture NOT by "
                          "W4's replay of it: %s (session %u; said once, counted in the session's line)",
                          static_cast<unsigned long long>(current_), e, not_.c_str(), sessions_));
    }
}

// The upscaler's focus input in a fixed frame (up_focus_frame runs at the post's first draw, before W4's chain is
// seeded): the recording as W4's resolve pass (not held: nothing in it is released).
bool W0::resolve_fix_pass(int e, W4Pass& p) {
    if (e < 0 || e > 1 || resolveFixFrame_[e] != current_) return false;
    const ResolveGameState& g = resolveFix_.state();
    const ResolveSeed& s = resolveSeed_[e];
    if (!g.valid || !g.ps || g.inputSlot < 0 || g.inputSlot > 15 || s.frame != current_) return false;
    const PsInfo& info = ps_info(g.ps);
    if (!info.posTwin) return false;
    ID3D11ShaderResourceView* input = resolveFix_.input(device_, sceneResource_);
    if (sceneResource_ != g.inputRes && !input) return false;
    p = W4Pass();
    p.seen = true;
    p.eye = e;
    p.frame = current_;
    p.ps = g.ps;
    p.twin = info.posTwin;
    for (int k = 0; k < 14; ++k) p.cb[k] = g.cbUse[k];
    p.cbRanges = g.cbRanges;
    for (int k = 0; k < 16; ++k) {
        p.samplers[k] = g.samplers[k];
        p.srvs[k] = k == g.inputSlot && input ? input : g.srvs[k];
    }
    p.inputSlot = g.inputSlot;
    p.inputView = g.inputFormat;
    p.target = s.dst;
    p.targetFormat = s.texFormat;
    p.rtvFormat = s.format;
    p.by = W4By::Structure;
    p.layout = W4Layout::PosUv;
    p.vs = resolveGameVs_;
    return true;
}

}  // namespace acmod
