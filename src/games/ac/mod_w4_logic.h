// Assetto Corsa's mod: W4's pure parts, no Direct3D (the tests run them alone). Built with the SDK alone.
//
// W4 (`ac_w4`, on top of W3): the focus picture made by the game's OWN post-processing, replayed on the focus view,
// instead of W2/W3's colour transfer. Measured first (sim-qvfr-local\ac\reports\w4-post-chain.md): each eye's post is
// a chain of per-pixel passes (the tone-weighted MSAA resolve, Custom Shaders Patch's brightness and sRGB encode,
// YEBIS's input copy, YEBIS's tone pass, the final fade) plus ONE low-frequency layer (YEBIS's glare, at half the eye's
// size, screen-blended in the tone pass), a vignette (a function of the eye position) and an ordered dither. The HUD and
// the apps are a quad drawn in the scene (already in the focus view). A per-channel curve can't follow the glare (it
// varies across the box) nor the tone pass's saturation matrix (it mixes the channels): the transfer's error is spatial,
// and largest at a bright/dark boundary, where the box's edge then shows a seam (the W3 run's frame 1575).
//
// So W4 runs the game's own pixel shaders again for each eye's focus view, in the eye's post, each with the constants it
// had at the eye's draw (snapshotted), its samplers and its other inputs: the resolve's pixel-position twin over the
// room (the game's own weighting), the brightness pass, the YEBIS input pass and the tone pass on the focus picture, and
// after the eye's final, the final pass (its fades). The tone pass reads the EYE's glare, exposure and dither where the
// eye reads them for each focus pixel: its interpolants measured by a 2x2 probe draw of the game's own vertex shader and
// vertices (they are affine in the screen), the scene input's own interpolant pointed at the focus picture. So everything
// per pixel is the game's by construction, and the glare is the eye's own: at the box's edge the focus picture and the
// periphery read the same glare at the same place. Each pass is recognised by its pixel shader's identity (the service's
// hash: the fast path) or, 0.8.0, by its structure (w4_match below: another Custom Shaders Patch or YEBIS build), and each
// pass's input checked to be the output of the one before; the game's ResolveSubresource of the eye's scene colour is
// taken as the resolve (0.8.0). A chain that doesn't match (a pass missing, another pass in between) leaves that eye to
// W3's transfer for the frame, each reason counted and its first frame said; a chain found by structure is shown only
// once a replay check proved it.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "mod_probe_logic.h"
#include "mod_w3_logic.h"

namespace acmod {

// ---- Settings ----

struct W4Settings {
    bool on = true;       // ac_w4 (0.9.0: on by default; 0 ini only): the focus picture by the game's own post, replayed
                          // (W3's transfer the fallback where the chain isn't recognised)
    std::string shaders;  // ac_w4_shaders (ini only, a developer's): the passes' pixel shaders by role, replacing the
                          // game's known ones ("resolve=<16 hex>,tone=<16 hex>,..."; empty: the game's)
    bool structure = true;  // ac_w4_structure (ini only, 0.8.0): passes whose shader isn't a known one recognised by
                            // their structure (w4_match); 0: the known hashes alone, as 0.7.0
};

inline W4Settings w4_settings(int on, const std::string& shaders = std::string(), int structure = -1) {
    W4Settings s;
    if (on >= 0)
        s.on = on != 0;
    s.shaders = shaders;
    if (structure >= 0)
        s.structure = structure != 0;
    return s;
}

// ---- The passes ----

enum class W4Role : int { Resolve = 0, Brightness = 1, Input = 2, Tone = 3, Final = 4, Count = 5 };
inline constexpr int kW4Roles = static_cast<int>(W4Role::Count);

inline const char* w4_role_name(W4Role r) {
    switch (r) {
        case W4Role::Resolve: return "resolve";
        case W4Role::Brightness: return "brightness";
        case W4Role::Input: return "input";
        case W4Role::Tone: return "tone";
        case W4Role::Final: return "final";
        default: return "?";
    }
}

// What W4's own vertex shader gives each pass's pixel shader (its input signature, as the game's vertex shader made
// it): kPosUv: SV_Position then one TEXCOORD (the resolve, the brightness pass); kTex: TEXCOORD0..n-1 then SV_Position.
enum class W4Layout : int { PosUv = 0, Tex = 1 };

// A role's facts (the capture's: report w4-post-chain.md): the layout, how many TEXCOORDs its vertex shader writes, the
// interpolant its scene input is sampled at (the focus picture's UV there), whether the others are the eye's (measured
// by the probe: the tone pass's glare, vignette, exposure and dither, the final's fades), and whether its input is the
// eye's multisampled scene colour (the resolve, replayed by its pixel-position twin).
struct W4RoleFacts {
    W4Layout layout = W4Layout::Tex;
    uint32_t texcoords = 1;
    int sceneTexcoord = 0;
    bool probe = false;
    bool msInput = false;
    bool required = false;  // the chain needs it (the resolve, the tone pass, the final)
};

inline W4RoleFacts w4_role_facts(W4Role r) {
    W4RoleFacts f;
    switch (r) {
        case W4Role::Resolve: f.layout = W4Layout::PosUv; f.msInput = true; f.required = true; break;
        case W4Role::Brightness: f.layout = W4Layout::PosUv; break;
        case W4Role::Input: f.layout = W4Layout::Tex; f.texcoords = 1; break;
        case W4Role::Tone: f.layout = W4Layout::Tex; f.texcoords = 5; f.probe = true; f.required = true; break;
        case W4Role::Final: f.layout = W4Layout::Tex; f.texcoords = 4; f.probe = true; f.required = true; break;
        default: break;
    }
    return f;
}

struct W4Shader {
    W4Role role = W4Role::Count;
    uint64_t hash = 0;
};

// A shader's hash from the service's name of it (16 hex digits: the checksum's first two words in order; the inverse of
// sqvfr::multi_view_shader_name). False: not 16 hex digits.
inline bool w4_hash_of(const std::string& name, uint64_t& out) {
    if (name.size() != 16)
        return false;
    uint32_t words[2] = {};
    for (int w = 0; w < 2; ++w)
        for (int i = 0; i < 8; ++i) {
            const char c = name[static_cast<size_t>(w * 8 + i)];
            uint32_t d;
            if (c >= '0' && c <= '9')
                d = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                d = static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                d = static_cast<uint32_t>(c - 'A' + 10);
            else
                return false;
            words[w] = (words[w] << 4) | d;
        }
    out = static_cast<uint64_t>(words[0]) | (static_cast<uint64_t>(words[1]) << 32);
    return true;
}

inline std::string w4_name_of(uint64_t hash) {
    return printf_string("%08x%08x", static_cast<unsigned>(hash & 0xffffffffu), static_cast<unsigned>(hash >> 32));
}

// Assetto Corsa's (with Custom Shaders Patch 0.2.11, YEBIS as the game ships it), from the capture and the dumps.
inline std::vector<W4Shader> w4_default_shaders() {
    const struct {
        W4Role role;
        const char* name;
    } k[] = {{W4Role::Resolve, "2852c53ef0bde843"},
             {W4Role::Brightness, "1e3ccbec12f04e48"},
             {W4Role::Input, "6835a665526c1107"},
             {W4Role::Tone, "3f4044ecdbbfb7c2"},
             {W4Role::Final, "69a854fd76c830eb"}};
    std::vector<W4Shader> v;
    for (const auto& e : k) {
        uint64_t h = 0;
        if (w4_hash_of(e.name, h))
            v.push_back({e.role, h});
    }
    return v;
}

// ac_w4_shaders: "role=<16 hex>" entries, comma separated; a role named replaces the game's for it (it may be named
// more than once: variants). False (with why): an entry that isn't one; the table then stays the game's.
inline bool w4_parse_shaders(const std::string& text, std::vector<W4Shader>& table, std::string* why = nullptr) {
    std::vector<W4Shader> given;
    size_t at = 0;
    while (at <= text.size()) {
        size_t end = text.find(',', at);
        if (end == std::string::npos)
            end = text.size();
        std::string item = text.substr(at, end - at);
        item.erase(std::remove(item.begin(), item.end(), ' '), item.end());
        at = end + 1;
        if (item.empty())
            continue;
        const size_t eq = item.find('=');
        W4Role role = W4Role::Count;
        if (eq != std::string::npos)
            for (int r = 0; r < kW4Roles; ++r)
                if (item.compare(0, eq, w4_role_name(static_cast<W4Role>(r))) == 0 &&
                    eq == std::strlen(w4_role_name(static_cast<W4Role>(r))))
                    role = static_cast<W4Role>(r);
        uint64_t h = 0;
        if (role == W4Role::Count || !w4_hash_of(item.substr(eq + 1), h)) {
            if (why)
                *why = "not role=<16 hex digits>: \"" + item + "\"";
            return false;
        }
        given.push_back({role, h});
    }
    if (given.empty())
        return true;
    std::vector<W4Shader> out;
    for (const W4Shader& s : table) {
        bool replaced = false;
        for (const W4Shader& g : given)
            replaced = replaced || g.role == s.role;
        if (!replaced)
            out.push_back(s);
    }
    out.insert(out.end(), given.begin(), given.end());
    table = out;
    return true;
}

inline int w4_role_of(const std::vector<W4Shader>& table, uint64_t hash) {
    for (const W4Shader& s : table)
        if (s.hash == hash)
            return static_cast<int>(s.role);
    return -1;
}

// ---- The chain an eye's post ran this frame ----

// How a pass was recognised (0.8.0).
enum class W4By : int {
    None = 0,
    Hash = 1,             // its pixel shader is a known one (the fast path: w4_default_shaders, ac_w4_shaders)
    Structure = 2,        // by w4_match's rule for its role (another Custom Shaders Patch or YEBIS build)
    HardwareResolve = 3,  // the resolve done by the game's ResolveSubresource of the eye's scene colour (a box average:
                          // W4 replays it with its own box resolve)
};

inline const char* w4_by_name(W4By b) {
    switch (b) {
        case W4By::Hash: return "known shader";
        case W4By::Structure: return "by structure";
        case W4By::HardwareResolve: return "ResolveSubresource";
        default: return "-";
    }
}

// Extra per-pixel passes between the input pass and the tone pass (another setup: Custom Shaders Patch's extra effects,
// a weather mod's post), each found by structure, replayed in order (recon: ac/emissive-green-focus). Each one is a
// candidate until the tone pass: only those on the path the tone pass reads (its input, that pass's input, ... back to
// the input pass) stay; a side pass (a mask or luminance pass nothing in the chain reads) is dropped, so a chain
// without extra passes on that path is exactly the chain as before. `kW4Extra`: such a pass, as w4_match's role and as
// its `latest` once one is seen.
inline constexpr int kW4MaxExtra = 3;
inline constexpr int kW4Extra = kW4Roles;

inline W4RoleFacts w4_extra_facts(W4Layout layout) {
    W4RoleFacts f;
    f.layout = layout;
    f.texcoords = 1;
    f.sceneTexcoord = -1;  // (no probe: every TEXCOORD the focus picture's own UV)
    return f;
}

// Each role seen (its first draw in the eye's post), in the order seen, its input slot found (the texture the pass
// before wrote; the resolve's: the eye's multisampled scene colour).
struct W4ChainSeen {
    bool seen[kW4Roles] = {};
    int order[kW4Roles] = {};  // the draw's index in the eye's post when seen (-1: the hardware resolve, before the post)
    bool linked[kW4Roles] = {};
    W4By by[kW4Roles] = {};
    uint64_t hash[kW4Roles] = {};  // the pass's pixel shader (0: the hardware resolve)
    std::string miss;              // the first near miss of a rule this eye (a pass that read the chain and broke it)
    // The extra passes between the input pass and the tone pass, in draw order (always by structure): before the tone
    // pass the candidates, after it the path it reads.
    int extras = 0;
    int extraOrder[kW4MaxExtra] = {};
    bool extraLinked[kW4MaxExtra] = {};
    uint64_t extraHash[kW4MaxExtra] = {};
    W4Layout extraLayout[kW4MaxExtra] = {};
    int extraParent[kW4MaxExtra] = {};  // the output it reads: -1 the input pass's, j extra pass j's
};

// The extra passes on the path ending at `from` (-1: none), in order: their indices into `keep`, their count.
inline int w4_extra_path(const W4ChainSeen& c, int from, int (&keep)[kW4MaxExtra]) {
    int n = 0;
    for (int j = from; j >= 0 && j < c.extras && n < kW4MaxExtra; j = c.extraParent[j])
        keep[n++] = j;
    std::reverse(keep, keep + n);
    return n;
}

// The chain's extra passes cut to `keep` (w4_extra_path's): each one's parent the one before it.
inline void w4_keep_extras(W4ChainSeen& c, const int (&keep)[kW4MaxExtra], int n) {
    W4ChainSeen k = c;
    for (int i = 0; i < n; ++i) {
        c.extraOrder[i] = k.extraOrder[keep[i]];
        c.extraLinked[i] = k.extraLinked[keep[i]];
        c.extraHash[i] = k.extraHash[keep[i]];
        c.extraLayout[i] = k.extraLayout[keep[i]];
        c.extraParent[i] = i - 1;
    }
    for (int i = n; i < kW4MaxExtra; ++i) {
        c.extraOrder[i] = 0;
        c.extraLinked[i] = false;
        c.extraHash[i] = 0;
        c.extraLayout[i] = W4Layout::Tex;
        c.extraParent[i] = 0;
    }
    c.extras = n;
}

// The chain's signature (its roles and shaders): what a replay check proves or refuses for a chain found by structure.
inline uint64_t w4_chain_signature(const W4ChainSeen& c) {
    uint64_t h = 1469598103934665603ull;
    for (int r = 0; r < kW4Roles; ++r) {
        const uint64_t v = c.seen[r] ? (c.hash[r] ^ (static_cast<uint64_t>(c.by[r]) << 60) ^ static_cast<uint64_t>(r + 1)) : 0;
        for (int b = 0; b < 8; ++b) {
            h ^= (v >> (8 * b)) & 0xff;
            h *= 1099511628211ull;
        }
    }
    // (a chain without extra passes keeps its signature)
    for (int k = 0; k < c.extras && k < kW4MaxExtra; ++k) {
        const uint64_t v = c.extraHash[k] ^ (static_cast<uint64_t>(k + 1) << 56) ^ static_cast<uint64_t>(c.extras);
        for (int b = 0; b < 8; ++b) {
            h ^= (v >> (8 * b)) & 0xff;
            h *= 1099511628211ull;
        }
    }
    return h;
}

// Whether every pass seen was a known shader (or the hardware resolve): such a chain is shown at once; one with a pass
// found by structure only after a replay check proved it this session.
inline bool w4_chain_known(const W4ChainSeen& c) {
    if (c.extras)
        return false;
    for (int r = 0; r < kW4Roles; ++r)
        if (c.seen[r] && c.by[r] == W4By::Structure)
            return false;
    return true;
}

// Whether the chain can be replayed up to `upTo` (the tone pass or the final): the required roles seen, in order, each
// seen one's input the pass before's output. `why` says what's missing.
inline bool w4_chain_ok(const W4ChainSeen& c, W4Role upTo, std::string* why = nullptr) {
    std::string w;
    int last = -2;  // (the hardware resolve's order is -1: before the post's first draw)
    for (int r = 0; r <= static_cast<int>(upTo); ++r) {
        if (r == static_cast<int>(W4Role::Tone))  // the extra passes before the tone pass
            for (int k = 0; k < c.extras && k < kW4MaxExtra && w.empty(); ++k) {
                if (c.extraOrder[k] <= last)
                    w = printf_string("the extra pass %d came before the pass it follows", k + 1);
                else if (!c.extraLinked[k])
                    w = printf_string("the extra pass %d doesn't read the output of the pass before it", k + 1);
                last = c.extraOrder[k];
            }
        if (!w.empty())
            break;
        const W4RoleFacts f = w4_role_facts(static_cast<W4Role>(r));
        if (!c.seen[r]) {
            if (f.required) {
                w = printf_string("no %s pass seen", w4_role_name(static_cast<W4Role>(r)));
                break;
            }
            continue;
        }
        if (c.order[r] <= last) {
            w = printf_string("the %s pass came before the pass it follows", w4_role_name(static_cast<W4Role>(r)));
            break;
        }
        if (!c.linked[r]) {
            w = r == static_cast<int>(W4Role::Resolve)
                    ? std::string("the resolve pass can't be replayed (it doesn't read the eye's widened multisampled "
                                  "scene colour, or has no pixel-position twin, or binds a constant buffer with an offset)")
                    : printf_string("the %s pass doesn't read the output of the pass before it",
                                    w4_role_name(static_cast<W4Role>(r)));
            break;
        }
        last = c.order[r];
    }
    if (!w.empty() && !c.miss.empty())
        w += " (" + c.miss + ")";
    if (why)
        *why = w;
    return w.empty();
}

// ---- 0.8.0: recognition by structure ----
//
// The fast path is the known shaders (w4_default_shaders: Custom Shaders Patch 0.2.11's resolve and brightness pass,
// YEBIS's input, tone and final as AC ships it). A pass whose shader isn't known is recognised by what the service and
// the D3D11 state say about its draw, in the eye's post (the tracker's Post phase), in order:
//  - resolve: the first draw that reads the eye's widened multisampled scene colour (bound at a register the shader
//    declares, where the declarations are known), with ld2dms, into one single-sampled float target of the eye's size,
//    full screen. Tolerates: another weighting or resolve shader (another CSP version), any float format. Replayed by its
//    pixel-position twin (it must read SV_Position and have one; else the link fails, said). Or, before the post, the
//    game's ResolveSubresource of the eye's scene colour (W4By::HardwareResolve: replayed as a box average, exactly what
//    the game and W0 do for the eye).
//  - after the resolve only draws that read the chain's latest output (the last role's target, at a declared register)
//    into a single-sampled target of the eye's size, full screen, count; everything else in the post (YEBIS's glare
//    pyramid at half size and below, the luminance readout, the depth resolve, the DOF layer that reads an earlier
//    output) is left alone, as the eye's own inputs;
//  - brightness: the first such pass after the resolve with a non-8-bit target (CSP's x gBrightness and sRGB encode);
//  - input: the next such non-8-bit pass (YEBIS's input copy);
//  - extra: up to kW4MaxExtra more such non-8-bit passes before the tone pass, each reading the input pass's or another
//    extra pass's output (another setup: CSP's extra effects, a weather mod's post); those the tone pass reads through
//    are replayed in order at the focus view's size (w4_extra_layout), the others dropped; one more breaks the chain,
//    said; a known shader whose role was already taken (YEBIS's input copy after an extra effect) counts as one too;
//  - tone: the first such pass into an 8-bit target (YEBIS's tone pass), after the resolve, brightness or input;
//  - final: after the tone pass, the first such pass into an 8-bit target that is the eye's final (the texture handed
//    to the compositor, where known).
// Tolerated: other constants (YEBIS's filter settings: exposure, saturation, glare strength, vignette, fades: they are
// snapshotted per draw), other shader builds with the same roles and order. What the rule can't know is a pass's input
// layout (W4's vertex shaders give the brightness pass SV_Position then TEXCOORD0, YEBIS's passes TEXCOORD0..n then
// SV_Position, as the game's vertex shaders do): a chain with a pass found by structure is shown only once a replay check
// (the post replayed on the eye's own scene vs the eye's final) PASSED this session; a failing check leaves it to W3's
// transfer and checks it again later (W4Proof), refused for the session after kW4CheckTries failures, said.
enum class W4Target : int { Other = 0, Float = 1, Unorm8 = 2 };

struct W4DrawFacts {
    bool psKnown = false;         // the service identified the pixel shader (its hash and facts below)
    uint64_t psHash = 0;
    uint32_t facts = 0;           // sqvfr::kMultiViewFact*
    bool hasPosTwin = false;      // its pixel-position twin is there
    int sceneMsSlot = -1;         // the register the eye's widened multisampled scene colour is bound and declared at
    int chainSlot = -1;           // the register the chain's latest output is bound and declared at
    bool targetEyeSize = false;   // render target 0's size is the eye's (asked) size
    bool targetSingle = true;     // single-sampled
    W4Target target = W4Target::Other;
    bool eyeFinalKnown = false;   // W2 knows the eye's final texture (the one copied to the compositor)
    bool targetIsEyeFinal = false;
    bool fullScreen = false;      // one viewport covering the whole target
    int chainNode = -1;           // after the input pass: the output chainSlot holds, -1 the input pass's, j extra j's
};

struct W4Match {
    int role = -1;
    W4By by = W4By::None;
    std::string miss;  // a draw that read the chain (or the scene colour) and broke the rule: which rule
    int from = -1;     // an extra pass or the tone pass after the input pass: the output it reads (as chainNode)
};

inline constexpr uint32_t kW4FactLoadMs = 1u << 6;    // sqvfr::kMultiViewFactLoadMs
inline constexpr uint32_t kW4FactExamined = 1u << 0;  // sqvfr::kMultiViewFactExamined
inline constexpr uint32_t kW4FactPosition = 1u << 10;  // sqvfr::kMultiViewFactPosition

// W4's vertex shader for an extra pass: its pixel shader's input layout isn't known; one that reads SV_Position takes
// Custom Shaders Patch's (SV_Position then TEXCOORD0), else YEBIS's (TEXCOORD0.. then SV_Position, each the focus
// picture's own UV). The replay check proves or refuses the guess (a YEBIS-style pass that also reads SV_Position gets
// the wrong one and is refused: W3's transfer, safe).
inline W4Layout w4_extra_layout(uint32_t facts) {
    return (facts & kW4FactExamined) && (facts & kW4FactPosition) ? W4Layout::PosUv : W4Layout::Tex;
}

// 0.9.14: a pass found by structure whose game vertex shader is the chain's resolve's or brightness pass's takes their
// layout (SV_Position then TEXCOORD0: fixed for those roles, and proven by every chain replayed): Custom Shaders Patch
// and its weather scripts draw all their full-screen passes with one vertex shader, whether or not the pixel shader
// reads SV_Position. Else as w4_extra_layout. `vs` 0: not known. `byVs` says which rule decided. (recon: ac/pure-exposure)
inline W4Layout w4_pass_layout(uint32_t facts, uint64_t vs, uint64_t resolveVs, uint64_t brightnessVs,
                               bool* byVs = nullptr) {
    const bool same = vs && (vs == resolveVs || vs == brightnessVs);
    if (byVs) *byVs = same;
    return same ? W4Layout::PosUv : w4_extra_layout(facts);
}

// The layout the input pass is replayed with: an input pass found by structure in a chain with extra passes may be
// another setup's effect (one before YEBIS's input copy): its own recorded layout; else the role's.
inline W4Layout w4_input_layout(W4By by, int extras, W4Layout recorded) {
    return by == W4By::Structure && extras > 0 ? recorded : w4_role_facts(W4Role::Input).layout;
}

inline const char* w4_layout_name(W4Layout l) {
    return l == W4Layout::PosUv ? "SV_Position+TEXCOORD0" : "TEXCOORD0..+SV_Position";
}

// The role of one draw of the eye's post, given the chain so far (`c`; `latest` the last role seen, kW4Extra an extra
// pass, -1 none). m.role kW4Extra: an extra pass.
inline W4Match w4_match(const W4ChainSeen& c, int latest, const W4DrawFacts& d, const std::vector<W4Shader>& table,
                        bool structure) {
    W4Match m;
    const bool eyePass = d.targetEyeSize && d.targetSingle && d.fullScreen;
    const bool eight = d.target == W4Target::Unorm8;
    const auto extra = [&]() {
        if (c.extras >= kW4MaxExtra) {  // (the old phrase first: a log search for it still finds it)
            m.miss = printf_string("a third per-pixel pass between the resolve and the tone pass: more than %d extra "
                                   "passes (another setup: DOF or Custom Shaders Patch's extra effects in between)",
                                   kW4MaxExtra);
            return m;
        }
        m.role = kW4Extra;
        m.by = W4By::Structure;
        m.from = d.chainNode;
        return m;
    };
    if (d.psKnown) {
        const int r = w4_role_of(table, d.psHash);
        if (r >= 0) {
            if (!c.seen[r]) {
                m.role = r;
                m.by = W4By::Hash;
                m.from = r == static_cast<int>(W4Role::Tone) ? d.chainNode : -1;
            } else if (structure && (latest == static_cast<int>(W4Role::Input) || latest == kW4Extra) && eyePass &&
                       !eight && d.chainSlot >= 0) {
                return extra();  // (a known pass whose role an earlier pass took: YEBIS's input after an extra effect)
            }
            return m;
        }
    }
    if (!structure)
        return m;
    const auto role = [&](W4Role r) {
        m.role = static_cast<int>(r);
        m.by = W4By::Structure;
        m.from = r == W4Role::Tone ? d.chainNode : -1;
        return m;
    };
    if (!c.seen[static_cast<int>(W4Role::Resolve)]) {
        if (d.sceneMsSlot < 0)
            return m;
        std::string w;
        if (!(d.facts & kW4FactExamined) || !(d.facts & kW4FactLoadMs))
            w = "its shader doesn't load samples (no ld2dms)";
        else if (!d.targetSingle || d.target != W4Target::Float)
            w = "its target isn't one single-sampled float texture";
        else if (!d.targetEyeSize || !d.fullScreen)
            w = "it isn't a full-screen pass of the eye's size";
        if (w.empty())
            return role(W4Role::Resolve);
        m.miss = "a pass reading the eye's multisampled scene colour isn't the resolve: " + w;
        return m;
    }
    if (d.chainSlot < 0 || latest < 0)
        return m;
    if (!eyePass) {
        // (YEBIS's glare reads the input pass's output at half size: not a link of the chain.)
        return m;
    }
    if (latest == kW4Extra)
        return eight ? role(W4Role::Tone) : extra();
    switch (static_cast<W4Role>(latest)) {
        case W4Role::Resolve:
            return eight ? role(W4Role::Tone) : role(W4Role::Brightness);
        case W4Role::Brightness:
            return eight ? role(W4Role::Tone) : role(W4Role::Input);
        case W4Role::Input:
            return eight ? role(W4Role::Tone) : extra();
        case W4Role::Tone:
            if (!eight)
                return m;  // (YEBIS's DOF layer and second tone pass read earlier outputs; anything else non-8-bit: alone)
            if (d.eyeFinalKnown && !d.targetIsEyeFinal) {
                m.miss = "an 8-bit pass reading the tone pass's output isn't the eye's final";
                return m;
            }
            return role(W4Role::Final);
        default: return m;
    }
}

// ---- 0.8.0: why focus pictures took W3's transfer, each distinct reason counted (task: the 49 of the W4 run) ----
struct W4Reasons {
    struct Item {
        std::string why;
        uint64_t count = 0;
        uint64_t frames[8] = {};  // the first eight frames it happened in
        uint32_t framesKept = 0;
        uint64_t last = 0;
    };
    std::vector<Item> items;
    static constexpr size_t kMax = 24;
    // Counted; true the first time this reason is seen.
    bool add(const std::string& why, uint64_t frame) {
        for (Item& i : items)
            if (i.why == why) {
                ++i.count;
                if (i.framesKept < 8 && (i.framesKept == 0 || i.frames[i.framesKept - 1] != frame))
                    i.frames[i.framesKept++] = frame;
                i.last = frame;
                return false;
            }
        if (items.size() >= kMax) {
            Item& other = items.back();
            ++other.count;
            other.last = frame;
            return false;
        }
        Item n;
        n.why = items.size() + 1 == kMax ? std::string("(other reasons)") : why;
        n.count = 1;
        n.frames[0] = frame;
        n.framesKept = 1;
        n.last = frame;
        items.push_back(n);
        return true;
    }
    uint64_t total() const {
        uint64_t t = 0;
        for (const Item& i : items)
            t += i.count;
        return t;
    }
    std::string text() const {
        if (items.empty())
            return "none";
        std::string s;
        for (const Item& i : items) {
            std::string f;
            for (uint32_t k = 0; k < i.framesKept; ++k)
                f += printf_string("%s%llu", k ? " " : "", static_cast<unsigned long long>(i.frames[k]));
            s += printf_string("%s%llu x \"%s\" (frames %s%s, last %llu)", s.empty() ? "" : "; ",
                               static_cast<unsigned long long>(i.count), i.why.c_str(), f.c_str(),
                               i.count > i.framesKept ? " ..." : "", static_cast<unsigned long long>(i.last));
        }
        return s;
    }
};

// ---- The probe: the game's interpolants over the eye (2x2 pixels; texel (i, j) at eye UV ((i + 0.5) / 2, (j + 0.5) / 2))

// One interpolant's affine map from its three probe texels (00, 10, 01): the value at eye UV (u, v). W4's vertex shader
// does the same on the GPU.
inline void w4_probe_at(const float (&p00)[2], const float (&p10)[2], const float (&p01)[2], float u, float v,
                        float (&out)[2]) {
    const float su = (u - 0.25f) / 0.5f, sv = (v - 0.25f) / 0.5f;
    for (int k = 0; k < 2; ++k)
        out[k] = p00[k] + (p10[k] - p00[k]) * su + (p01[k] - p00[k]) * sv;
}

// The probe's interpolant as a line: "a + b u + c v" each component.
inline std::string w4_probe_text(const float (&p00)[2], const float (&p10)[2], const float (&p01)[2]) {
    float o[2], ou[2], ov[2];
    w4_probe_at(p00, p10, p01, 0, 0, o);
    w4_probe_at(p00, p10, p01, 1, 0, ou);
    w4_probe_at(p00, p10, p01, 0, 1, ov);
    return printf_string("(%.5g %+.5g u %+.5g v, %.5g %+.5g u %+.5g v)", o[0], ou[0] - o[0], ov[0] - o[0], o[1],
                         ou[1] - o[1], ov[1] - o[1]);
}

// ---- The replay check: the replayed post on the EYE's own scene over the focus rectangle, against the eye's final ----

// The game's post replayed exactly reproduces the eye's final there (the dither and the fades included): within float
// rounding at a few pixels' 8-bit steps.
inline constexpr double kW4CheckMean = 0.5, kW4CheckP95 = 2.0, kW4CheckRim = 1.5;

// `extras` (a chain with extra passes, replayed with the focus picture's own UV and no probe): the box's rim must have
// been measured too, so an effect that depends on the screen position (a vignette, grain) shows at the box's edge.
inline bool w4_check_pass(const W3Measure& m, std::string* why = nullptr, bool extras = false) {
    std::string w;
    const auto fail = [&](const std::string& s) { w += (w.empty() ? "" : "; ") + s; };
    if (m.cells < kW3MinCells)
        fail(printf_string("%zu cells compared (under %zu)", m.cells, kW3MinCells));
    if (!(m.mean <= kW4CheckMean))
        fail(printf_string("mean %.2f over %.1f", m.mean, kW4CheckMean));
    if (!(m.p95 <= kW4CheckP95))
        fail(printf_string("95th percentile %.2f over %.1f", m.p95, kW4CheckP95));
    if (m.seamMeasured && !(m.rimDiff <= kW4CheckRim))
        fail(printf_string("the rim %.2f off the eye (over %.1f)", m.rimDiff, kW4CheckRim));
    if (extras && !m.seamMeasured)
        fail("the box's rim not measured (a chain with extra passes needs it)");
    if (why)
        *why = w;
    return w.empty();
}

// ---- A chain found by structure: proven or refused by its replay checks ----
//
// One failed check doesn't refuse a chain for the session: a pass that only appears in some light (a weather script's
// HDR pass at dusk) can fail a check on one frame and pass a later one. A failed chain is checked again no sooner than
// kW4RecheckFrames after (W3's transfer until then); any PASS proves it; kW4CheckTries failures refuse it for the
// session. (recon: ac/pure-exposure)
inline constexpr uint32_t kW4CheckTries = 5;
inline constexpr uint64_t kW4RecheckFrames = 300;

enum class W4ProofState : int { Unchecked = 0, Failing = 1, Proven = 2, Refused = 3 };

struct W4ProofVerdict {
    enum Kind : int { None = 0, Proven = 1, Failed = 2, Refused = 3 } kind = None;  // None: nothing new (not counted)
    uint32_t recheck = 0;   // Proven: 0 by its first check, n by its n-th re-check
    uint32_t failures = 0;  // Failed, Refused: the failed checks so far
    uint64_t next = 0;      // Failed: the first frame it is checked again from
};

struct W4Proof {
    struct Item {
        uint64_t sig = 0;
        uint32_t failures = 0;
        uint64_t lastCheck = 0;  // the frame of its last failed check
        W4ProofState state = W4ProofState::Unchecked;
    };
    std::vector<Item> items;
    uint32_t rechecks = 0;  // checks after a failed one (the tally)

    const Item* find(uint64_t sig) const {
        for (const Item& i : items)
            if (i.sig == sig) return &i;
        return nullptr;
    }
    W4ProofState state(uint64_t sig) const {
        const Item* i = find(sig);
        return i ? i->state : W4ProofState::Unchecked;
    }
    // Whether a replay check of `sig` at `frame` would count: never checked, or failed and its wait over.
    bool wants(uint64_t sig, uint64_t frame) const {
        const Item* i = find(sig);
        if (!i || i->state == W4ProofState::Unchecked) return true;
        return i->state == W4ProofState::Failing && frame >= i->lastCheck + kW4RecheckFrames;
    }
    uint32_t count(W4ProofState s) const {
        uint32_t n = 0;
        for (const Item& i : items) n += i.state == s ? 1 : 0;
        return n;
    }
    // A replay check of `sig` made at `frame` came back. Both eyes check on the same frame: a second FAIL of that frame
    // isn't another failure, its PASS still proves; a check during the wait (a compare frame) isn't counted.
    W4ProofVerdict add(uint64_t sig, bool ok, uint64_t frame) {
        W4ProofVerdict v;
        Item* it = nullptr;
        for (Item& i : items)
            if (i.sig == sig) it = &i;
        if (!it) {
            items.push_back(Item());
            it = &items.back();
            it->sig = sig;
        }
        if (it->state == W4ProofState::Proven || it->state == W4ProofState::Refused) return v;
        if (it->state == W4ProofState::Failing) {
            const bool sameRound = frame == it->lastCheck;
            if (sameRound ? !ok : frame < it->lastCheck + kW4RecheckFrames) return v;
            if (!sameRound) ++rechecks;
        }
        if (ok) {
            v.kind = W4ProofVerdict::Proven;
            // (the round of the check: 0 the first one; a same-frame PASS belongs to the round that just failed)
            v.recheck = it->state != W4ProofState::Failing ? 0
                        : frame == it->lastCheck           ? it->failures - 1
                                                           : it->failures;
            it->state = W4ProofState::Proven;
            return v;
        }
        ++it->failures;
        it->lastCheck = frame;
        v.failures = it->failures;
        if (it->failures >= kW4CheckTries) {
            it->state = W4ProofState::Refused;
            v.kind = W4ProofVerdict::Refused;
            return v;
        }
        it->state = W4ProofState::Failing;
        v.kind = W4ProofVerdict::Failed;
        v.next = frame + kW4RecheckFrames;
        return v;
    }
};

// ---- The split: the judge's error by its parts ----

// What a focus compare's error is made of with W4: the replay's own (the check on the eye's own scene: the post's
// per-pixel passes), the scene at the focus density (W3's room-vs-eye compare: the scene before any post), and the
// rest (what the density changes through the post: detail, aliasing, highlights smaller than an eye pixel blooming as
// the eye's average). The glare layer is the eye's own (0 by construction); the HUD and the apps are drawn in the scene.
struct W4Split {
    bool judge = false, check = false, scene = false;
    W3Measure judgeM, checkM, sceneM;
};

inline std::string w4_split_text(const W4Split& s) {
    std::string t = printf_string(
        "the judge (the focus picture vs the eye's final) %s; of it: the post replayed on the eye's own scene (the "
        "replay's own error: tone, colour matrix, gamma, dither, fades) %s; the scene at the focus density (W3's room vs "
        "eye scene colour) %s; the glare layer: the eye's own (shared, 0 by construction); the HUD and the apps: drawn in "
        "the scene (in both)",
        s.judge ? printf_string("mean %.2f, p95 %.2f, rim %.2f (offset %+.2f)", s.judgeM.mean, s.judgeM.p95,
                                s.judgeM.rimDiff, s.judgeM.rimOffset)
                      .c_str()
                : "not measured",
        s.check ? printf_string("mean %.2f, p95 %.2f", s.checkM.mean, s.checkM.p95).c_str() : "not measured",
        s.scene ? printf_string("mean %.2f, p95 %.2f", s.sceneM.mean, s.sceneM.p95).c_str() : "not measured");
    if (s.judge && s.check && s.scene) {
        const double rest = std::max(0.0, s.judgeM.mean - s.checkM.mean - s.sceneM.mean);
        const char* largest = s.checkM.mean >= s.sceneM.mean && s.checkM.mean >= rest ? "the replay"
                              : s.sceneM.mean >= rest                                ? "the scene's density"
                                                                                     : "the post at the other density";
        t += printf_string("; the rest (the post at the focus density) about %.2f; the largest part: %s", rest, largest);
    }
    // 0.9.0: the brightness in linear light, before the post (the room's scene colour against the eye's) and as displayed
    // (the focus picture against the eye's final), and the look's offset: a scene at x1.00 and a picture under it with the
    // look's offset near 0 is the post's non-linearity on the detail the focus view resolves (the same picture at a higher
    // density), a picture off with the look's offset is a look fault (exposure, tone, a colour cast).
    if (s.judge && s.scene && s.judgeM.linearRatio > 0 && s.sceneM.linearRatio > 0)
        t += printf_string("; in linear light: the scene before the post x%.4f, the picture as displayed x%.4f (the look's "
                           "offset %+.2f, the mean's %+.2f with %.0f%% of it from the high-contrast half) -> %s",
                           s.sceneM.linearRatio, s.judgeM.linearRatio, s.judgeM.lookOffset, s.judgeM.offset,
                           100.0 * s.judgeM.detailShare,
                           std::fabs(s.judgeM.lookOffset) <= 1.0 && std::fabs(s.sceneM.linearRatio - 1.0) <= 0.03
                               ? "the scene as bright as the eye's; any darker picture is the post on finer detail"
                               : "a difference in the look or the scene: see the compares");
    return t;
}

// ---- The verdict ----

struct W4Tally {
    uint64_t views = 0;        // focus pictures composed (two a frame)
    uint64_t replayed = 0;     // ... of them W4's
    uint64_t fellBack = 0;     // ... W3's transfer instead (the reasons said in the log)
    std::string chain;         // the chain as last seen ("resolve 2852... -> ..."), empty: never
    W3Compares judge;          // W3's focus compares while W4 was on (the judge, its thresholds unchanged)
    W3Compares check;          // the replay checks (kW4Check*)
    uint64_t checkFail = 0;
    double gpuMs = 0;          // W4's GPU work a frame (the probes and the replays, timed frames)
    uint64_t gpuFrames = 0;
    double cpuMs = 0;          // W4's CPU time a frame
    uint64_t savedFails = 0;   // failing compares' pictures saved (ac_save)
    // 0.8.0
    W4Reasons reasons;         // why the focus pictures that took the transfer did
    uint64_t hardwareResolves = 0;  // focus pictures replayed with the game's ResolveSubresource as the resolve
    uint64_t byStructure = 0;       // focus pictures replayed from a chain with a pass found by structure (proven)
    uint32_t proven = 0, refused = 0;  // chains found by structure proven / refused by a replay check this session
    uint32_t failing = 0, rechecks = 0;  // 0.9.14: ... failed and waiting for a re-check; re-checks made (W4Proof)
};

inline constexpr double kW4MinReplayedShare = 0.99;

inline std::string w4_verdict(const W4Tally& t, bool& pass) {
    std::string failed;
    const auto fail = [&](const std::string& why) { failed += (failed.empty() ? "" : "; ") + why; };
    if (!t.replayed)
        fail("no focus picture made by the replayed post");
    else if (static_cast<double>(t.replayed) < kW4MinReplayedShare * static_cast<double>(t.views))
        fail(printf_string("%llu of %llu focus pictures by W3's transfer (over 1%%)",
                           static_cast<unsigned long long>(t.views - t.replayed), static_cast<unsigned long long>(t.views)));
    if (t.check.fail)
        fail(printf_string("%llu replay checks failed", static_cast<unsigned long long>(t.check.fail)));
    if (t.check.pass < kW2MinCompares)
        fail(printf_string("too few replay checks yet (%llu PASS, %llu wanted)", static_cast<unsigned long long>(t.check.pass),
                           static_cast<unsigned long long>(kW2MinCompares)));
    if (t.judge.fail)
        fail(printf_string("W3 focus compares failed: %llu", static_cast<unsigned long long>(t.judge.fail)));
    if (t.judge.pass < kW2MinCompares)
        fail(printf_string("too few W3 focus compares yet (%llu PASS, %llu wanted)",
                           static_cast<unsigned long long>(t.judge.pass), static_cast<unsigned long long>(kW2MinCompares)));
    if (t.refused)
        fail(printf_string("%u chains found by structure refused by their replay check", t.refused));
    pass = failed.empty();
    return printf_string(
        "W4: the focus picture by the game's own post replayed on the focus view (%s): %llu of %llu focus pictures "
        "(%llu by W3's transfer: %s; %llu with the game's ResolveSubresource as the resolve, %llu from a chain found "
        "by "
        "structure; chains by structure proven %u, refused %u, failed and checked again %u, re-checks %u); %s; %s; GPU "
        "%s; CPU %.3f ms a frame; %llu failing compares' pictures saved -> %s",
        t.chain.empty() ? "no chain seen" : t.chain.c_str(), static_cast<unsigned long long>(t.replayed),
        static_cast<unsigned long long>(t.views), static_cast<unsigned long long>(t.fellBack), t.reasons.text().c_str(),
        static_cast<unsigned long long>(t.hardwareResolves), static_cast<unsigned long long>(t.byStructure), t.proven,
        t.refused, t.failing, t.rechecks,
        t.check.text("the replay checks (the post replayed on the eye's own scene vs the eye's final)", false).c_str(),
        t.judge.text("W3 focus picture vs the eye's final (the judge)", true).c_str(),
        t.gpuFrames ? printf_string("%.3f ms a frame for W4's probes and replays (%llu timed)", t.gpuMs,
                                    static_cast<unsigned long long>(t.gpuFrames))
                          .c_str()
                    : "not timed yet",
        t.cpuMs, static_cast<unsigned long long>(t.savedFails),
        pass ? "PASS (the focus picture is the game's own post on the focus view; no seam at the box's edge)"
             : ("CHECK (" + failed + ")").c_str());
}

}  // namespace acmod
