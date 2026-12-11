// A recorded ACC frame (logs\captures\acc-passes-<frame>.txt, [experiment] acc_settings_trace=1) replayed through the
// recognisers of games/acc/pass_classify.h: which step of the focus views' chain each pass is, which chain steps the
// frame claims, and each near miss's refusal. Shared by tests/acc_settings_replay_test.cpp (the fixtures) and
// tests/acc_settings_variants_test.cpp (the records its WARP frames write).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "games/acc/pass_classify.h"

namespace acc_replay {

namespace pc = acc::pass_classify;

struct Context {
    float eyeBufferW = 0, eyeBufferH = 0;
    float eye[2][4] = {};  // x, y, w, h
    bool composed = false, accDlssRunning = false, traceNoTall = true, maskEyeLayout = true, traceInEye = true,
         aoUpscale = true, lightEyeLayout = true, base = true, after = true;
    // [experiment] acc_scene_colour_any_format / acc_tone_any_final_format as the frame had them (absent: off, as
    // records made before them)
    bool sceneAnyFormat = false, toneAnyFinal = false;
    // [experiment] acc_tone_no_gap_target / acc_tone_single_claim (phase 4; absent: off)
    bool toneNoGap = false, toneSingleClaim = false;
};
struct Record {
    uint64_t frame = 0;
    Context ctx;
    std::vector<std::string> settings;
    std::string ledger;
    std::vector<pc::PassDesc> passes;
};

inline bool read_record(const std::string& path, Record& r) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        if (line.compare(0, 6, "frame=") == 0) {
            r.frame = std::strtoull(line.c_str() + 6, nullptr, 10);
        } else if (line.compare(0, 8, "setting ") == 0) {
            r.settings.push_back(line.substr(8));
        } else if (line.compare(0, 6, "ledger") == 0) {
            r.ledger = line;
        } else if (line.compare(0, 7, "context") == 0) {
            for (const std::string& tok : pc::split(line, ' ')) {
                const size_t eq = tok.find('=');
                if (eq == std::string::npos)
                    continue;
                const std::string k = tok.substr(0, eq), v = tok.substr(eq + 1);
                const auto flag = [&](bool& b) { b = v == "1"; };
                if (k == "eyeBuffer") {
                    unsigned w = 0, h = 0;
                    pc::parse_size(v, w, h);
                    r.ctx.eyeBufferW = static_cast<float>(w);
                    r.ctx.eyeBufferH = static_cast<float>(h);
                } else if (k == "eye0" || k == "eye1") {
                    const std::vector<std::string> p = pc::split(v, ',');  // x,y,wxh
                    float* e = r.ctx.eye[k == "eye1" ? 1 : 0];
                    if (p.size() >= 3) {
                        e[0] = static_cast<float>(std::atof(p[0].c_str()));
                        e[1] = static_cast<float>(std::atof(p[1].c_str()));
                        const std::vector<std::string> s = pc::split(p[2], 'x');
                        e[2] = s.size() > 0 ? static_cast<float>(std::atof(s[0].c_str())) : 0;
                        e[3] = s.size() > 1 ? static_cast<float>(std::atof(s[1].c_str())) : 0;
                    }
                } else if (k == "composed") flag(r.ctx.composed);
                else if (k == "accDlssRunning") flag(r.ctx.accDlssRunning);
                else if (k == "traceNoTall") flag(r.ctx.traceNoTall);
                else if (k == "maskEyeLayout") flag(r.ctx.maskEyeLayout);
                else if (k == "traceInEye") flag(r.ctx.traceInEye);
                else if (k == "aoUpscale") flag(r.ctx.aoUpscale);
                else if (k == "lightEyeLayout") flag(r.ctx.lightEyeLayout);
                else if (k == "base") flag(r.ctx.base);
                else if (k == "after") flag(r.ctx.after);
                else if (k == "sceneAnyFormat") flag(r.ctx.sceneAnyFormat);
                else if (k == "toneAnyFinal") flag(r.ctx.toneAnyFinal);
                else if (k == "toneNoGap") flag(r.ctx.toneNoGap);
                else if (k == "toneSingleClaim") flag(r.ctx.toneSingleClaim);
            }
        } else {
            pc::PassDesc p;
            if (pc::parse_pass_line(line, p))
                r.passes.push_back(p);
        }
    }
    return true;
}

// The chain's steps, in the order a frame meets them.
inline const std::vector<std::string>& steps() {
    static const std::vector<std::string> s = {"eye views", "prepass", "hzb",      "base",     "velocity", "mask",
                                               "sunlight",  "ao",      "trace",    "translucent", "scene end", "tone L",
                                               "tone R"};
    return s;
}

struct Result {
    std::set<std::string> claimed;
    std::set<std::string> notApplicable;  // "scene end" without ACC's DLSS and no taller target: the tone pass at eye size
    int toneClaims[2] = {0, 0};           // eye-size tone passes taken per eye (more than one: a double claim)
    std::vector<std::string> roles;       // per pass, as replayed
    std::vector<std::string> refusals;    // near misses: "recogniser: test failed, wanted X got Y (pass n)", unique by key
    int compared = 0, agree = 0;          // recorded roles (the live code's) against the replayed ones
    std::vector<std::string> disagreements;
    std::vector<std::string> missed() const {
        std::vector<std::string> m;
        for (const std::string& s : steps())
            if (!claimed.count(s) && !notApplicable.count(s))
                m.push_back(s);
        return m;
    }
    int double_claims() const { return std::max(0, toneClaims[0] - 1) + std::max(0, toneClaims[1] - 1); }
};

inline bool size_is(unsigned w, unsigned h, float bw, float bh) {
    return std::fabs(static_cast<float>(w) - bw) < 0.5f && std::fabs(static_cast<float>(h) - bh) < 0.5f;
}

// Whether the live code has a twin for a target of this size (api_focus/twins.cpp twin_texture): the eye pair's size or a
// half of it (levels 1-3), or two eyes wide with no gap (ACC's DLSS running at its output size: periphery DLAA's
// output pairs; or acc_tone_no_gap_target).
inline bool twinnable(const pc::Tex& t, const Context& c) {
    if (!t.present || t.dim != 2)
        return false;
    if (size_is(t.w, t.h, c.eyeBufferW, c.eyeBufferH))
        return true;
    for (int k = 1; k <= 3; ++k)
        if (size_is(t.w << k, t.h << k, c.eyeBufferW, c.eyeBufferH))
            return true;
    return (c.toneNoGap || c.accDlssRunning) && pc::no_gap_pair(t.w, t.h, c.eye[0][2], c.eye[0][3]);
}

// The specific roles both sides name (the rest: per-eye passes of no step of their own, or not drawn again).
inline bool specific(const std::string& r) {
    static const std::set<std::string> s = {"prepass", "base", "velocity", "translucent", "mask", "sunlight", "ao", "trace",
                                            "hybrid", "tone", "hzb"};
    return s.count(r) != 0;
}

// `fixesOn`: replayed with every fix on (as the package runs it), whatever the record says.
inline Result replay(const Record& rec, bool fixesOn = false) {
    Result out;
    Context c = rec.ctx;
    if (fixesOn)
        c.sceneAnyFormat = c.toneAnyFinal = c.toneNoGap = c.toneSingleClaim = true;
    std::set<std::string> seenRefusals;
    // (as the live trace: the mask, tracing, AO, tone and sun light recognisers' near misses count only for a pass no
    // recogniser claimed; the rest always)
    struct Held {
        const char* recogniser;
        pc::Verdict v;
        unsigned index;
    };
    std::vector<Held> held;
    const auto refuse = [&](const char* recogniser, const pc::Verdict& v, unsigned index, bool release = false) {
        if (!v.near_miss())
            return;
        const std::string r = recogniser;
        if (!release && (r == "mask" || r == "traces" || r == "ambient" || r == "toneLike" || r == "screenLight")) {
            held.push_back({recogniser, v, index});
            return;
        }
        const std::string key = std::string(recogniser) + "|" + v.refusal.test + "|" + v.refusal.got;
        if (!seenRefusals.insert(key).second)
            return;
        out.refusals.push_back(std::string(recogniser) + ": " + v.refusal.test + " failed, wanted " + v.refusal.wanted + " got " +
                               v.refusal.got + " (pass " + std::to_string(index) + ")");
    };
    bool baseSeen = false, prepassSeen = false, maskThisFrame = false, sceneEnded = false;
    for (const pc::PassDesc& p : rec.passes) {
        std::string role;
        const int rtTop = p.rt_top();
        const bool dsv = p.dsv.present;
        if (p.kind == pc::Kind::kCS) {
            bool view = false;
            for (const pc::Cb& cb : p.csCb)
                view = view || (cb.flags & pc::kCbView);
            if ((!view || !baseSeen) && (baseSeen || prepassSeen)) {
                pc::HzbFacts hf;
                for (const pc::Tex& u : p.uav)
                    if (u.present) {
                        hf.anyUav = true;
                        const bool eyeSize = u.dim == 2 && (size_is(u.w, u.h, c.eyeBufferW, c.eyeBufferH) ||
                                                            (std::fabs(2.0f * u.w - c.eyeBufferW) <= 2.5f && std::fabs(2.0f * u.h - c.eyeBufferH) <= 2.5f));
                        if (!pc::hzb_uav_shape(u.dim == 2, eyeSize, u.mips) && hf.uavShape) {
                            hf.uavShape = false;
                            hf.badUav = std::to_string(u.w) + "x" + std::to_string(u.h) + " " + pc::format_name(u.format) + ", " +
                                        std::to_string(u.mips) + " mips";
                        }
                    }
                hf.readsKnownHzb = p.any_srv(pc::kHzb);
                hf.readsEyeDepth = p.any_srv(pc::kEyeDepth);
                const pc::Verdict v = pc::hzb_build(hf, true);
                refuse("hzb_eye", v, p.index);
                if (v.yes)
                    role = "hzb";
            }
            if (baseSeen && !sceneEnded && p.uav[0].present &&
                pc::scene_end(p.accDlssNow, true, p.uav[0].h, c.eyeBufferH) != pc::kSceneNotEnded)
                sceneEnded = true;
        } else {
            pc::PairFacts pf;
            pf.instances = p.instances;
            pf.instancedEntry = p.kind == pc::Kind::kDII || p.kind == pc::Kind::kDIinst;
            pf.rtCount = p.rt_count();
            pf.dsv = dsv;
            pf.rt0 = p.rt[0].present;
            pf.rt0Format = p.rt[0].viewFormat;
            pf.base = c.base;
            pf.after = c.after;
            const pc::PairRoles pr = pc::pair_roles(pf, true);
            if (pr.pair) {
                refuse("velocity", pr.velocityVerdict, p.index);
                bool view = false;
                for (const pc::Cb& cb : p.vsCb)
                    view = view || (cb.flags & pc::kCbView);
                if (view && dsv && size_is(p.dsv.w, p.dsv.h, c.eyeBufferW, c.eyeBufferH))
                    out.claimed.insert("eye views");
                role = pr.prepass ? "prepass" : pr.base ? "base" : pr.velocity ? "velocity" : pr.translucent ? "translucent" : "";
                prepassSeen = prepassSeen || pr.prepass;
                baseSeen = baseSeen || pr.base;
            } else if (baseSeen) {
                // the scene's end: ACC's DLSS ran, or a target taller than the eye targets
                if (!sceneEnded && pc::scene_end(p.accDlssNow, p.rt[0].present, p.rt[0].h, c.eyeBufferH) != pc::kSceneNotEnded)
                    sceneEnded = true;
                int eye = p.eye;
                if (eye < 0 && p.level == 0 && (c.toneNoGap || c.accDlssRunning) &&
                    pc::no_gap_eye(p.vp[0], p.vp[1], p.vp[2], p.vp[3], c.eye[0][2], c.eye[0][3]) == 1)
                    eye = 1;  // (eye_of_viewport_level: the right eye right after the left)
                if (eye >= 0 && (rtTop > 0 || dsv)) {  // a per-eye pass
                    const int rt0Format = p.rt[0].viewFormat;
                    const bool half = p.level > 0;
                    const pc::Verdict mask = pc::mask({c.maskEyeLayout, dsv, rtTop, p.rt[0].present, half, rt0Format}, true);
                    refuse("mask", mask, p.index);
                    maskThisFrame = maskThisFrame || mask.yes;
                    pc::TraceFacts tf;
                    tf.enabled = c.traceInEye;
                    tf.level = p.level;
                    tf.dsv = dsv;
                    tf.rtTop = rtTop;
                    tf.rt0 = p.rt[0].present;
                    tf.rt0Format = rt0Format;
                    tf.targetIsSceneColour = (p.rt[0].flags & pc::kSceneColour) != 0;
                    tf.hzbInput = p.any_srv(pc::kHzb);
                    for (const pc::Tex& s : p.srv)
                        if (s.present && s.dim == 2 && !(s.flags & pc::kHzb) && s.h > c.eyeBufferH + 0.5f && s.w >= c.eyeBufferW * 0.5f)
                            tf.tallInput = true;
                    tf.noTall = c.traceNoTall;
                    tf.anyFormat = c.sceneAnyFormat;
                    const pc::Verdict trace = pc::traces(tf, true);
                    refuse("traces", trace, p.index);
                    const pc::Verdict ao = pc::ambient({c.aoUpscale, p.level, dsv, rtTop, p.rt[0].present, p.count, rt0Format,
                                                        tf.hzbInput}, true);
                    refuse("ambient", ao, p.index);
                    pc::ToneFacts tl{c.composed, p.level, dsv, rtTop, p.rt[0].present, twinnable(p.rt[0], c), rt0Format, false,
                                     c.accDlssRunning, p.accDlssNow, c.toneAnyFinal, c.toneSingleClaim};
                    for (const pc::Tex& s : p.srv)
                        tl.lut3d = tl.lut3d || (s.present && s.dim == 3);
                    tl.input8bit = p.srv[0].present && pc::is_tone_format(p.srv[0].format) && !(p.srv[0].flags & pc::kSceneColour);
                    const pc::Verdict tone = pc::tone_like(tl, true);
                    refuse("toneLike", tone, p.index);
                    pc::ScreenLightFacts lf;
                    lf.enabled = c.lightEyeLayout;
                    lf.level = p.level;
                    lf.dsv = dsv;
                    lf.rtTop = rtTop;
                    lf.rt0 = p.rt[0].present;
                    lf.half = half;
                    lf.mask = mask.yes;
                    lf.count = p.count;
                    lf.instances = p.kind == pc::Kind::kDII || p.kind == pc::Kind::kDIinst ? p.instances : 1;
                    lf.maskThisFrame = maskThisFrame;
                    lf.rt0Format = rt0Format;
                    lf.anyFormat = c.sceneAnyFormat;
                    lf.targetIsScene = (p.rt[0].flags & pc::kSceneColour) != 0;
                    lf.maskInput = p.any_srv(pc::kShadowMask);
                    for (const pc::Tex& s : p.srv)
                        lf.depthInput = lf.depthInput || (s.present && s.dim == 2 && pc::is_depth_format(s.format) &&
                                                          size_is(s.w, s.h, c.eyeBufferW, c.eyeBufferH));
                    const pc::Verdict light = pc::screen_light(lf, true);
                    refuse("screenLight", light, p.index);
                    role = mask.yes ? "mask" : light.yes ? "sunlight" : ao.yes ? "ao" : trace.yes ? "trace" : tone.yes ? "tone" : "eye";
                    if (tone.yes) {
                        ++out.toneClaims[eye];
                        out.claimed.insert(eye == 0 ? "tone L" : "tone R");
                    }
                } else if (sceneEnded && rtTop == 1 && !dsv) {
                    // an eye's whole output after ACC's DLSS (output_pass_eye)
                    const int e = pc::output_pass_eye(p.vp[0], p.vp[1], p.vp[2], p.vp[3], p.rt[0].present, p.rt[0].w,
                                                      p.rt[0].h, c.eyeBufferH);
                    if (e >= 0) {
                        role = "tone";
                        out.claimed.insert(e == 0 ? "tone L" : "tone R");
                    }
                }
            }
        }
        if (role.empty() || role == "eye")
            for (const Held& h : held)
                refuse(h.recogniser, h.v, h.index, true);
        held.clear();
        if (sceneEnded)
            out.claimed.insert("scene end");
        if (role == "prepass" || role == "base" || role == "velocity" || role == "translucent" || role == "mask" ||
            role == "sunlight" || role == "ao" || role == "trace" || role == "hzb")
            out.claimed.insert(role);
        out.roles.push_back(role.empty() ? "none" : role);
        // the live code's role against this one
        std::string live = p.role;
        if (live == "hybrid")
            live = "trace";
        if (live == "base(mvr)")
            live = "base";
        if (live == "prepass(mvr)")
            live = "prepass";
        if (specific(live) || specific(role)) {
            ++out.compared;
            if (live == role)
                ++out.agree;
            else if (out.disagreements.size() < 12)
                out.disagreements.push_back("pass " + std::to_string(p.index) + ": recorded " + (live.empty() ? "none" : live) +
                                            ", replayed " + (role.empty() ? "none" : role));
        }
    }
    if (!c.accDlssRunning && !out.claimed.count("scene end"))
        out.notApplicable.insert("scene end");  // (no DLSS and no taller target: the eye-size path, nothing ends it)
    return out;
}

}  // namespace acc_replay
