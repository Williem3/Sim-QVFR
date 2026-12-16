// Assetto Corsa's mod 0.8.0, pure parts: stage W5 (src/games/ac/mod_w5_logic.h: its settings, the A/B's blocks, the
// census and the draws left to the eye alone, the second view's viewport for a redraw, the verdict) and W4's recognition
// by structure (mod_w4_logic.h w4_match on synthetic chains: the game's as captured, another build of each pass, the
// hardware resolve, a pass in between (DOF, Custom Shaders Patch's extra effects), post-processing off; the chain's
// signature; the fall-back reasons counted).
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "games/ac/mod_w4_logic.h"
#include "games/ac/mod_w5_logic.h"
#include "test_util.h"

using namespace acmod;

namespace {

// One post draw of a synthetic eye: what the runtime would hand w4_match.
W4DrawFacts pass(uint64_t hash, W4Target target, int chainSlot, int sceneMsSlot = -1, uint32_t facts = kW4FactExamined,
                 bool eyeSize = true, bool eyeFinal = false) {
    W4DrawFacts d;
    d.psKnown = true;
    d.psHash = hash;
    d.facts = facts;
    d.hasPosTwin = sceneMsSlot >= 0;
    d.sceneMsSlot = sceneMsSlot;
    d.chainSlot = chainSlot;
    d.targetEyeSize = eyeSize;
    d.targetSingle = true;
    d.target = target;
    d.fullScreen = eyeSize;
    d.eyeFinalKnown = true;
    d.targetIsEyeFinal = eyeFinal;
    return d;
}

// Runs an eye's post draws through w4_match as the runtime does (the first of each role recorded, linked, in order).
struct Chain {
    W4ChainSeen c;
    int latest = -1;
    int order = 0;
    std::vector<int> roles;  // each draw's role (-1 none)
    void seed_hardware_resolve() {
        const int r = static_cast<int>(W4Role::Resolve);
        c.seen[r] = c.linked[r] = true;
        c.order[r] = -1;
        c.by[r] = W4By::HardwareResolve;
        latest = r;
    }
    void draw(const W4DrawFacts& d, const std::vector<W4Shader>& table, bool structure = true) {
        const W4Match m = w4_match(c, latest, d, table, structure);
        if (!m.miss.empty() && c.miss.empty())
            c.miss = m.miss;
        roles.push_back(m.role);
        if (m.role == kW4Extra && c.extras < kW4MaxExtra) {
            const int k = c.extras++;
            c.extraOrder[k] = order;
            c.extraLinked[k] = true;
            c.extraHash[k] = d.psHash;
            c.extraLayout[k] = w4_extra_layout(d.facts);
            c.extraParent[k] = m.from;
            latest = kW4Extra;
        } else if (m.role >= 0 && m.role < kW4Roles && !c.seen[m.role]) {
            if (m.role == static_cast<int>(W4Role::Tone)) {  // (the runtime's w4_prune_extras)
                int keep[kW4MaxExtra];
                const int n = w4_extra_path(c, m.from, keep);
                w4_keep_extras(c, keep, n);
            }
            c.seen[m.role] = true;
            c.linked[m.role] = true;
            c.order[m.role] = order;
            c.by[m.role] = m.by;
            c.hash[m.role] = d.psHash;
            latest = m.role;
        }
        ++order;
    }
};

constexpr uint64_t kOther = 0x1111111111111111ull;  // shaders of another build (not in the table)

// A draw after the input pass reading extra pass `node`'s output (-1: the input pass's).
W4DrawFacts reads(W4DrawFacts d, int node) {
    d.chainNode = node;
    return d;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::string why;
    const std::vector<W4Shader> table = w4_default_shaders();
    uint64_t hResolve = 0, hBright = 0, hInput = 0, hTone = 0, hFinal = 0;
    w4_hash_of("2852c53ef0bde843", hResolve);
    w4_hash_of("1e3ccbec12f04e48", hBright);
    w4_hash_of("6835a665526c1107", hInput);
    w4_hash_of("3f4044ecdbbfb7c2", hTone);
    w4_hash_of("69a854fd76c830eb", hFinal);
    const uint32_t ms = kW4FactExamined | kW4FactLoadMs;

    // ---- W4 by structure ----
    // The game's chain as captured (with the glare pyramid, the depth resolve, the DOF layer and the second tone pass that
    // aren't links): every role by its known shader, the chain known (shown at once).
    {
        Chain k;
        k.draw(pass(hResolve, W4Target::Float, -1, 0, ms), table);
        k.draw(pass(0xd0d0, W4Target::Float, -1), table);                     // the MS depth resolve: not a link
        k.draw(pass(hBright, W4Target::Float, 0), table);
        k.draw(pass(hInput, W4Target::Other, 1), table);
        k.draw(pass(0x61a4e, W4Target::Float, 0, -1, kW4FactExamined, false), table);  // glare at half size: alone
        k.draw(pass(hTone, W4Target::Unorm8, 0), table);
        k.draw(pass(0xd0f, W4Target::Float, -1), table);                      // the DOF layer reads an earlier output
        k.draw(pass(hFinal, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        check(w4_chain_ok(k.c, W4Role::Final, &why) && w4_chain_known(k.c),
              ("the game's chain by its known shaders: " + why).c_str());
        check(k.roles[1] == -1 && k.roles[4] == -1 && k.roles[6] == -1, "the depth resolve, glare and DOF layer aren't links");
    }
    // Another build of every pass (another CSP version, another YEBIS filter's permutation): the same chain by structure.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 3, ms), table);
        k.draw(pass(kOther + 2, W4Target::Float, 0), table);
        k.draw(pass(kOther + 3, W4Target::Other, 1), table);
        k.draw(pass(kOther + 4, W4Target::Float, 0, -1, kW4FactExamined, false), table);
        k.draw(pass(kOther + 5, W4Target::Unorm8, 0), table);
        k.draw(pass(kOther + 6, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        check(w4_chain_ok(k.c, W4Role::Final, &why) && !w4_chain_known(k.c) &&
                  k.roles == std::vector<int>({0, 1, 2, -1, 3, 4}),
              ("another build, the same structure: the chain by structure, not known (proven before shown): " + why).c_str());
        check(k.c.by[0] == W4By::Structure && k.c.by[3] == W4By::Structure, "its roles marked by structure");
        // The structure off (ac_w4_structure 0): as 0.7.0, nothing recognised.
        Chain off;
        off.draw(pass(kOther + 1, W4Target::Float, -1, 3, ms), table, false);
        check(!off.c.seen[0] && !w4_chain_ok(off.c, W4Role::Final, &why) && why == "no resolve pass seen",
              "ac_w4_structure 0: the unknown resolve not taken");
        // Mixed: the known resolve and tone, another brightness pass.
        Chain mix;
        mix.draw(pass(hResolve, W4Target::Float, -1, 0, ms), table);
        mix.draw(pass(kOther + 2, W4Target::Float, 0), table);
        mix.draw(pass(hInput, W4Target::Other, 1), table);
        mix.draw(pass(hTone, W4Target::Unorm8, 0), table);
        mix.draw(pass(hFinal, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        check(w4_chain_ok(mix.c, W4Role::Final) && !w4_chain_known(mix.c) && mix.c.by[1] == W4By::Structure &&
                  mix.c.by[0] == W4By::Hash,
              "a known chain with one other pass: by structure for that pass, proven before shown");
        check(w4_chain_signature(mix.c) != w4_chain_signature(k.c) && w4_chain_signature(mix.c) == w4_chain_signature(mix.c),
              "chains told apart by their signature");
    }
    // The game's ResolveSubresource as the resolve (the W4 run's 49 frames): seeded before the post, the rest known.
    {
        Chain k;
        k.seed_hardware_resolve();
        k.draw(pass(hBright, W4Target::Float, 0), table);
        k.draw(pass(hInput, W4Target::Other, 1), table);
        k.draw(pass(hTone, W4Target::Unorm8, 0), table);
        k.draw(pass(hFinal, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        check(w4_chain_ok(k.c, W4Role::Final, &why) && w4_chain_known(k.c),
              ("the hardware resolve then the known passes: replayed, known (" + why + ")").c_str());
        // Without the seed (0.7.0): "no resolve pass seen".
        Chain old;
        old.draw(pass(hBright, W4Target::Float, 0), table);
        check(!w4_chain_ok(old.c, W4Role::Final, &why) && why.find("no resolve pass seen") == 0,
              "0.7.0's case: no resolve pass seen");
    }
    // A pass in between (CSP's extra effects, a weather mod's post; issue 126): an extra pass between the input and the
    // tone pass, replayed in order; the chain by structure (shown once a replay check proves it), the tone linked.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        k.draw(pass(kOther + 2, W4Target::Float, 0), table);
        k.draw(pass(kOther + 3, W4Target::Float, 0), table);
        k.draw(pass(kOther + 7, W4Target::Float, 0, -1, kW4FactExamined | kW4FactPosition), table);  // the extra pass
        k.draw(reads(pass(kOther + 5, W4Target::Unorm8, 0), 0), table);  // the tone reads the extra pass's output
        k.draw(pass(kOther + 6, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        bool ok = w4_chain_ok(k.c, W4Role::Final, &why);
        check(ok && !w4_chain_known(k.c) && k.c.extras == 1 &&
                  k.roles == std::vector<int>({0, 1, 2, kW4Extra, 3, 4}) && k.c.extraOrder[0] == 3 &&
                  k.c.extraHash[0] == kOther + 7 && k.c.extraLayout[0] == W4Layout::PosUv && k.c.miss.empty(),
              ("resolve -> brightness -> input -> extra -> tone -> final: complete, one extra pass, by structure " +
               why)
                  .c_str());
        // The same without the extra pass: another signature (a proof of one isn't the other's).
        Chain s;
        s.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        s.draw(pass(kOther + 2, W4Target::Float, 0), table);
        s.draw(pass(kOther + 3, W4Target::Float, 0), table);
        s.draw(pass(kOther + 5, W4Target::Unorm8, 0), table);
        s.draw(pass(kOther + 6, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        check(w4_chain_ok(s.c, W4Role::Final) && s.c.extras == 0 && w4_chain_signature(s.c) != w4_chain_signature(k.c),
              "the extra pass enters the chain's signature");
        // An extra pass that doesn't read the pass before's output (the runtime's link): the chain refused, said.
        W4ChainSeen u = k.c;
        u.extraLinked[0] = false;
        ok = w4_chain_ok(u, W4Role::Tone, &why);
        check(!ok && why.find("the extra pass 1 doesn't read the output") == 0,
              ("an extra pass not linked: " + why).c_str());
    }
    // The reporter's chain (Custom Shaders Patch with Pure): an unknown effect after the brightness pass, then YEBIS's
    // known input copy (its role already taken: an extra pass), then the tone pass and the final.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        k.draw(pass(kOther + 2, W4Target::Float, 0), table);
        k.draw(pass(kOther + 7, W4Target::Float, 0), table);   // the effect: taken as the input
        k.draw(pass(hInput, W4Target::Other, 1), table);        // YEBIS's input copy: an extra pass
        k.draw(pass(kOther + 4, W4Target::Float, 0, -1, kW4FactExamined, false), table);  // glare at half size: alone
        k.draw(reads(pass(kOther + 5, W4Target::Unorm8, 0), 0), table);
        k.draw(pass(hFinal, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        const bool ok = w4_chain_ok(k.c, W4Role::Final, &why);
        check(ok && !w4_chain_known(k.c) && k.c.extras == 1 &&
                  k.c.extraHash[0] == hInput && k.c.extraLayout[0] == W4Layout::Tex &&
                  k.roles == std::vector<int>({0, 1, 2, kW4Extra, -1, 3, 4}),
              ("a known shader whose role is taken, after the input: an extra pass (" + why + ")").c_str());
        // Off by structure (ac_w4_structure 0): never an extra pass.
        Chain off;
        off.draw(pass(hResolve, W4Target::Float, -1, 0, ms), table, false);
        off.draw(pass(hBright, W4Target::Float, 0), table, false);
        off.draw(pass(hInput, W4Target::Other, 1), table, false);
        off.draw(pass(hInput, W4Target::Other, 1), table, false);
        check(off.c.extras == 0 && off.roles == std::vector<int>({0, 1, 2, -1}), "ac_w4_structure 0: no extra pass");
    }
    // More passes in between than kW4MaxExtra: the one past them breaks the chain, said (the near miss as before);
    // the tone pass then reads that pass (not the chain's latest): not taken; W3's transfer, the near miss named.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        k.draw(pass(kOther + 2, W4Target::Float, 0), table);
        k.draw(pass(kOther + 3, W4Target::Float, 0), table);
        for (int x = 0; x <= kW4MaxExtra; ++x)
            k.draw(reads(pass(kOther + 0x70 + x, W4Target::Float, 0), x - 1), table);
        k.draw(pass(kOther + 5, W4Target::Unorm8, -1), table);  // the tone reads the last pass's output
        const bool ok = w4_chain_ok(k.c, W4Role::Final, &why);
        check(!ok && why.find("no tone pass seen") == 0 &&
                  why.find("a third per-pixel pass") != std::string::npos &&
                  why.find(": more than 3 extra passes (") != std::string::npos && k.c.extras == kW4MaxExtra,
              ("more passes in between than kW4MaxExtra: CHECKed with the near miss: " + why).c_str());
    }
    // A side pass (a mask or luminance pass of the eye's size reading the input pass's output that the tone pass
    // doesn't read): a candidate, dropped at the tone pass; the game's known chain stays known (shown at once), its
    // signature and its roles as 0.9.3's.
    {
        Chain k, plain;
        for (Chain* ch : {&k, &plain}) {
            ch->draw(pass(hResolve, W4Target::Float, -1, 0, ms), table);
            ch->draw(pass(hBright, W4Target::Float, 0), table);
            ch->draw(pass(hInput, W4Target::Other, 1), table);
            if (ch == &k)
                ch->draw(reads(pass(kOther + 9, W4Target::Float, 0), -1), table);  // the side pass
            ch->draw(reads(pass(hTone, W4Target::Unorm8, 0), -1), table);              // the tone reads the input's
            ch->draw(pass(hFinal, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        }
        const bool ok = w4_chain_ok(k.c, W4Role::Final, &why);
        check(ok && w4_chain_known(k.c) && k.c.extras == 0 && w4_chain_signature(k.c) == w4_chain_signature(plain.c) &&
                  k.roles == std::vector<int>({0, 1, 2, kW4Extra, 3, 4}),
              ("a side pass after the input: dropped at the tone pass, the known chain shown at once as before " + why)
                  .c_str());
        // By structure too, and after a real extra pass: the effect kept, the side pass (reading the input) dropped.
        Chain e;
        e.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        e.draw(pass(kOther + 2, W4Target::Float, 0), table);
        e.draw(pass(kOther + 3, W4Target::Float, 0), table);
        e.draw(reads(pass(kOther + 7, W4Target::Float, 0), -1), table);  // the effect
        e.draw(reads(pass(kOther + 9, W4Target::Float, 0), -1), table);  // a side pass reading the input's
        e.draw(reads(pass(kOther + 5, W4Target::Unorm8, 0), 0), table);  // the tone reads the effect's
        e.draw(pass(kOther + 6, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        const bool eok = w4_chain_ok(e.c, W4Role::Final, &why);
        check(eok && e.c.extras == 1 && e.c.extraHash[0] == kOther + 7 && e.c.extraOrder[0] == 3 &&
                  e.c.extraParent[0] == -1,
              ("an effect then a side pass: the effect kept, the side pass dropped " + why).c_str());
        // Two effects in a row with a side pass between: the path through both kept, in order.
        Chain t;
        t.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        t.draw(pass(kOther + 2, W4Target::Float, 0), table);
        t.draw(pass(kOther + 3, W4Target::Float, 0), table);
        t.draw(reads(pass(kOther + 7, W4Target::Float, 0), -1), table);  // effect 1
        t.draw(reads(pass(kOther + 9, W4Target::Float, 0), 0), table);   // a side pass reading effect 1's
        t.draw(reads(pass(kOther + 8, W4Target::Float, 0), 0), table);   // effect 2 reads effect 1's
        t.draw(reads(pass(kOther + 5, W4Target::Unorm8, 0), 2), table);  // the tone reads effect 2's
        t.draw(pass(kOther + 6, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        const bool tok = w4_chain_ok(t.c, W4Role::Final, &why);
        check(tok && t.c.extras == 2 && t.c.extraHash[0] == kOther + 7 && t.c.extraHash[1] == kOther + 8 &&
                  t.c.extraParent[1] == 0 && t.c.extraOrder[1] == 5,
              ("two effects with a side pass between: both effects kept in order " + why).c_str());
    }
    // A chain without extra passes keeps 0.9.3's signature (its proofs and the logs' chain ids unchanged).
    {
        const auto old_signature = [](const W4ChainSeen& c) {
            uint64_t h = 1469598103934665603ull;
            for (int r = 0; r < kW4Roles; ++r) {
                const uint64_t v =
                    c.seen[r] ? (c.hash[r] ^ (static_cast<uint64_t>(c.by[r]) << 60) ^ static_cast<uint64_t>(r + 1)) : 0;
                for (int b = 0; b < 8; ++b) {
                    h ^= (v >> (8 * b)) & 0xff;
                    h *= 1099511628211ull;
                }
            }
            return h;
        };
        Chain a, b;
        a.draw(pass(hResolve, W4Target::Float, -1, 0, ms), table);
        a.draw(pass(hBright, W4Target::Float, 0), table);
        a.draw(pass(hInput, W4Target::Other, 1), table);
        a.draw(pass(hTone, W4Target::Unorm8, 0), table);
        a.draw(pass(hFinal, W4Target::Unorm8, 0, -1, kW4FactExamined, true, true), table);
        b.seed_hardware_resolve();
        b.draw(pass(kOther + 2, W4Target::Float, 0), table);
        b.draw(pass(kOther + 5, W4Target::Unorm8, 0), table);
        check(w4_chain_signature(a.c) == old_signature(a.c) && w4_chain_signature(b.c) == old_signature(b.c) &&
                  w4_chain_known(a.c),
              "no extra pass: the signature as before");
        check(w4_extra_layout(kW4FactExamined | kW4FactPosition) == W4Layout::PosUv &&
                  w4_extra_layout(kW4FactExamined) == W4Layout::Tex &&
                  w4_extra_layout(kW4FactPosition) == W4Layout::Tex &&
                  w4_extra_layout(0) == W4Layout::Tex,
              "an extra pass's layout: SV_Position then TEXCOORD0 when it reads SV_Position, else TEXCOORD0.. first");
    }
    // Post-processing off (no YEBIS): the resolve and CSP's brightness pass, no 8-bit tone pass: no tone, the transfer.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        k.draw(pass(kOther + 2, W4Target::Float, 0), table);
        check(!w4_chain_ok(k.c, W4Role::Tone, &why) && why.find("no tone pass seen") == 0, "post-processing off: no tone pass");
    }
    // A resolve-like pass that isn't one (reads the scene colour, no ld2dms, or an 8-bit target): a near miss, not taken.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 0, kW4FactExamined), table);
        check(!k.c.seen[0] && k.c.miss.find("no ld2dms") != std::string::npos, "no ld2dms: not the resolve");
        Chain e;
        e.draw(pass(kOther + 1, W4Target::Unorm8, -1, 0, ms), table);
        check(!e.c.seen[0] && e.c.miss.find("single-sampled float") != std::string::npos, "an 8-bit target: not the resolve");
    }
    // The final: an 8-bit pass after the tone pass into another texture than the eye's final isn't the final.
    {
        Chain k;
        k.draw(pass(kOther + 1, W4Target::Float, -1, 0, ms), table);
        k.draw(pass(kOther + 5, W4Target::Unorm8, 0), table);
        k.draw(pass(kOther + 6, W4Target::Unorm8, 0, -1, kW4FactExamined, true, false), table);
        check(k.c.seen[3] && !k.c.seen[4] && k.c.miss.find("isn't the eye's final") != std::string::npos,
              "an 8-bit pass that isn't the eye's final: not the final");
    }
    // The fall-back reasons, each counted, its first frames kept.
    {
        W4Reasons r;
        check(r.add("no resolve pass seen", 70), "a new reason: said");
        check(!r.add("no resolve pass seen", 70) && !r.add("no resolve pass seen", 200), "again: counted only");
        r.add("ac_w4 off live", 300);
        check(r.total() == 4 && r.text().find("3 x \"no resolve pass seen\" (frames 70 200") != std::string::npos,
              ("the reasons' text: " + r.text()).c_str());
    }

    // ---- W5 ----
    {
        const W5Settings d = w5_settings(-1);
        check(d.on && d.redraw && !d.abFrames && !d.refuseAfter,
              "W5 on by default (0.9.0: the instancing fallback ready), the redraw on with it, no A/B, no test");
        const W5Settings s = w5_settings(1, 0, 5, 3000);
        check(s.on && !s.redraw && s.abFrames == W5Settings::kMinAbFrames && s.refuseAfter == 3000,
              "the A/B's block at least 30 frames; the refusal test's frame");
        check(w5_ab_backend(0, 240) == kW5Nvidia && w5_ab_backend(239, 240) == kW5Nvidia &&
                  w5_ab_backend(240, 240) == kW5Instancing && w5_ab_backend(480, 240) == kW5Nvidia &&
                  w5_ab_backend(10, 0) == -1,
              "the A/B's blocks, NVIDIA's first");
        // 0.8.1: the refusal test with the A/B: at the first of NVIDIA's frames past ac_w5_refuse_after.
        check(w5_refusal_frame(2400, 240) == 2400 && w5_ab_backend(2400, 240) == kW5Nvidia &&
                  w5_refusal_frame(2700, 240) == 2880 && w5_ab_backend(2880, 240) == kW5Nvidia &&
                  w5_refusal_frame(7200, 0) == 7200,
              "the refusal frame: 2400 with blocks of 240 -> 2400 (NVIDIA's block 10, its first frame); 2700 (in an "
              "instancing block) -> 2880 (the next NVIDIA's block); no A/B -> 7200");
        const W5Settings p = w5_settings(1, -1, -1, -1, 0);
        check(!p.layoutProbe && w5_settings(1).layoutProbe, "ac_w5_layout_probe: on with ac_w5 by default, 0 turns it off");
        check(w5_redrawable(W1Skip::Indirect) && w5_redrawable(W1Skip::Stages) && w5_redrawable(W1Skip::VsRefused) &&
                  w5_redrawable(W1Skip::Layout) && !w5_redrawable(W1Skip::Viewports) &&
                  !w5_redrawable(W1Skip::PixelSwapped) && !w5_redrawable(W1Skip::OffFrame),
              "what the redraw takes");
        check(std::string(w5_kind_name(w5_kind(7))) == "DrawInstancedIndirect" && std::string(w5_kind_name(w5_kind(19))) == "DrawAuto",
              "the kinds by entry");
    }
    // The second view's viewport: W2 (the focus box 648.8x521 at 1191.8,781.5 onto the focus viewport 1298x1042 at
    // 2603,0): the eye's viewport scaled by the density, the box landing on the focus viewport.
    {
        const float vp[4] = {0, 0, 2595, 2084}, f[4] = {1191.8f, 781.5f, 648.8f, 521.0f}, fv[4] = {2603, 0, 1298, 1042};
        float v1[4];
        check(w5_view1_viewport(vp, f, fv, v1), "the W2 mapping fits D3D11's bounds");
        const double sx = 1298.0 / 648.8;
        // An eye pixel at the box's corners lands on the focus viewport's.
        const auto at = [&](double ex, double vx, double vw, double ew) { return vx + (ex - 0) / ew * vw; };
        check(close_to(at(1191.8, v1[0], v1[2], 2595), 2603, 1e-2) && close_to(at(1191.8 + 648.8, v1[0], v1[2], 2595), 2603 + 1298, 1e-2) &&
                  close_to(v1[2], 2595 * sx, 1e-2),
              "the box's corners land on the focus viewport's");
        // W1: the room repeats the eye: the viewport moved right by the asked width.
        const float a[4] = {0, 0, 2595, 2084}, room[4] = {2595, 0, 2595, 2084};
        check(w5_view1_viewport(vp, a, room, v1) && v1[0] == 2595 && v1[2] == 2595 && v1[1] == 0,
              "W1: the eye's viewport moved right by the asked width");
        // A density far beyond D3D11's bounds: refused (the draw counted eye alone, said).
        const float tiny[4] = {100, 100, 10, 10};
        check(!w5_view1_viewport(vp, tiny, fv, v1), "a mapping past D3D11's viewport bounds refused");
        long r[4] = {0, 0, 100, 100};
        const long clip[4] = {50, 60, 400, 400};
        check(w5_clip_rect(r, clip) && r[0] == 50 && r[1] == 60 && r[2] == 100, "the scissor cut to the second view");
        long none[4] = {0, 0, 40, 40};
        check(!w5_clip_rect(none, clip), "a scissor off the second view: nothing to draw");
    }
    // The census and the verdict.
    {
        W5Tally t;
        t.backend = kW5Instancing;
        t.why = "ac_w1_instancing 1";
        t.frames = 1200;
        t.b[1].frames = 1200;
        for (int i = 0; i < 1200; ++i) {
            for (int k = 0; k < 464; ++k)
                t.census.add(2, W5Way::Doubled);
            for (int k = 0; k < 4; ++k)
                t.census.add(7, W5Way::Redrawn);
        }
        t.b[1].sceneDraws = t.census.all();
        t.b[1].doubled = t.census.total(W5Way::Doubled);
        t.b[1].redrawn = t.census.total(W5Way::Redrawn);
        t.b[1].comparePass = 8;
        bool pass = false;
        std::string line = w5_verdict(t, pass);
        check(pass && line.find("DrawInstancedIndirect 4.0 a frame (doubled 0.0, redrawn 4.0, eye alone 0.0)") != std::string::npos &&
                  line.find("-> PASS") != std::string::npos,
              ("everything doubled or redrawn: PASS: " + line).c_str());
        // One draw a frame left to the eye alone: named and CHECKed.
        for (int i = 0; i < 1200; ++i) {
            t.census.add(19, W5Way::EyeAlone);
            t.left.add(0x0123456789abcdefull, 19, W1Skip::Indirect);
        }
        line = w5_verdict(t, pass);
        check(!pass && line.find("1200 scene draws left to the eye alone") != std::string::npos &&
                  line.find("vertex shader 89abcdef01234567 (DrawAuto, indirect or DrawAuto with instancing) 1.00 a frame") !=
                      std::string::npos,
              ("a draw left out: named, CHECK: " + line).c_str());
        t.left = W5LeftOut();
        // A failed compare on a backend: CHECK; too few on one that ran: CHECK.
        t.b[1].compareFail = 1;
        line = w5_verdict(t, pass);
        check(!pass && line.find("instancing: 1 compares failed") != std::string::npos, "a failed compare: CHECK");
        t.b[1].compareFail = 0;
        t.b[0].frames = 600;
        line = w5_verdict(t, pass);
        check(!pass && line.find("NVIDIA's multi-view rendering: too few compares") != std::string::npos,
              "a backend that ran without its compares: CHECK");
        t.b[0].comparePass = 4;
        t.b[0].gpuMs = 2.0 * 50;
        t.b[0].gpuFrames = 50;
        t.b[1].gpuMs = 2.3 * 60;
        t.b[1].gpuFrames = 60;
        t.ab = true;
        t.abFrames = 240;
        line = w5_verdict(t, pass);
        check(pass && line.find("instancing vs NVIDIA's: GPU +0.300 ms") != std::string::npos, ("the A/B's cost: " + line).c_str());
        // The refusal test: armed, not reached -> CHECK; reached with instancing after it -> PASS.
        t.refuseTest = true;
        t.refuseAfter = 3000;
        line = w5_verdict(t, pass);
        check(!pass && line.find("refusal test (after 3000 frames) didn't happen") != std::string::npos, "the test not reached: CHECK");
        t.fellBack = true;
        t.fellBackFrame = 3001;
        t.afterFallBack = 5000;
        line = w5_verdict(t, pass);
        check(pass && line.find("NVIDIA's REFUSED at frame 3001 (ac_w5_refuse_after: the test)") != std::string::npos,
              ("the test reached, instancing after it: PASS: " + line).c_str());
    }
    return test_result();
}
