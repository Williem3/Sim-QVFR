// Offline check of ACE's live eyes rules for the passes that aren't eye passes (games/ace/live_constants.h) and of the
// core's held-still decision (engine/d3d12_multiview_live_eyes.h): each new rule's plan, a pass outside the eyes run
// as the core dispatches it under the rule (whole, the game's constants) against the launch size's output, the
// pixel shaders that draw into rooms without renderPassData, and the captured shaders of build 27449094 (skipped when
// the capture isn't on this PC). Each rung prints its verdict line; each control shows what it replaces failing.
// (recon: ace/four-views-live-periphery-passes)
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "engine/d3d12_multiview_live_consts.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "games/ace/live_constants.h"
#include "games/ace/live_eyes.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;

mv::LiveRule ace_rule(const ace::LiveConstRule& r) {
    mv::LiveRule m;
    m.stage = r.stage, m.shader = r.shader, m.reg = r.reg, m.rows = r.rows, m.row = r.row;
    m.components = r.components, m.op = static_cast<uint8_t>(r.op), m.type = static_cast<uint8_t>(r.type);
    m.srcRow = r.srcRow, m.srcComp = static_cast<uint8_t>(r.srcComp), m.coef = static_cast<uint8_t>(r.coef);
    return m;
}
std::vector<mv::LiveRule> ace_rules(size_t first = 0, size_t count = ace::kLiveConstRuleCount) {
    std::vector<mv::LiveRule> out;
    for (size_t i = first; i < first + count && i < ace::kLiveConstRuleCount; ++i)
        out.push_back(ace_rule(ace::kLiveConstRules[i]));
    return out;
}
// The rules before this change (the table's first 73): the controls' rule set.
constexpr size_t kRulesBefore = 73;

// The passes outside the eyes the 2026-12-22 run met with no rule (the core's post lines), the sky scattering chain
// (832bf3b4's 163x131 grid of view rays, 447ee44c's upscaling to half an eye: chain_checks) among them.
constexpr uint64_t kWholeCs[] = {
    0x0064638ff1a7e55dull, 0x9970eac4b5c80525ull, 0x2071ac624c7e45a4ull, 0xea419e5bad40ebe0ull, 0x979c597741e22a43ull,
    0xe5d897e985f0fa91ull, 0x6cccb69c7e45f958ull, 0x4205f91e7e293a7full, 0x6b6a63a9c24a510eull, 0x6774e6afa855bbb1ull,
    0x3bf9677ef2c34d28ull, 0xd8c84b69fe3e5709ull, 0x59597ad29b109750ull, 0x4bc1c220932a4d5bull, 0x878a4564b6140681ull,
    0x1369866de5d2cc19ull, 0x035f22e02f8bba54ull, 0xd321bac3020a8c05ull, 0xcdc13d05810c9f44ull, 0x8d95067ebe19a168ull,
    0x0157e3127880ffc9ull, 0x2411962e4e2588fbull, 0x5698b674822de8bdull, 0x97f60be571414a67ull, 0xb50d971b7173188bull,
    0xd171047ced7f4ad8ull, 0x832bf3b4f9e79a54ull, 0x447ee44c3309710aull};
constexpr uint64_t kChain[] = {0x832bf3b4f9e79a54ull, 0x447ee44c3309710aull};
// The captured pixel shaders without a rule (they would hold as a draw into room textures), each with its reason.
struct Unruled {
    uint64_t hash;
    const char* why;
};
constexpr Unruled kUnruledPs[] = {
    {0x9debdb3df0ff11eaull, "full-screen sample by a vertex uv (a room read whole, not the region)"},
    {0x5256c7d573613b1cull, "full-screen sample by a vertex uv"},
    {0xbbb63cc8945e0fc4ull, "full-screen sample by a vertex uv"},
    {0x386253c264674bb4ull, "colour LUT by a vertex uv"},
    {0x6c4b66ea74395433ull, "sample by a vertex uv (seen into a non-room target)"},
    {0xa0d3d14560426c27ull, "sample by a vertex uv (seen into a non-room target)"},
    {0xa38b25bace59cee0ull, "windscreen rain by a vertex uv"},
    {0xfebbc9d793696830ull, "windscreen rain particles by a vertex uv"},
    {0xb061783a6e679565ull, "particle model textures by a vertex uv"},
    {0x823e23b79b3c6a20ull, "noise by a vertex uv"},
    {0x89238c38d9344e37ull, "mirror reprojection (depth, colour, car id by its own params)"},
    {0xa87ad5e3f6505a07ull, "shadow view by its own params"},
    {0x131c1344d4bd7555ull, "UI (PSConstants, SV_Position)"},
    {0xdaa1ffe8a3f7480bull, "UI (PSConstants, SV_Position)"},
    {0xf79b80f0f2f58f68ull, "UI composite (the back buffer at SV_Position)"},
    {0xc5d251d673359098ull, "FSR's UI composite"},
    {0x0a4d6ebd15b1daf6ull, "debug cursor (mousePos, resolution)"},
    {0x6b2178246bd320e2ull, "FSR frame generation's debug bars (pixel x)"},
    {0x1b20537ff13af6a2ull, "DXBC UI (DataPS cb0[2048] indexed, textures by uv)"},
    {0x379566a82d7ae5a8ull, "DXBC UI"},
    {0x0b964d8b61351ef2ull, "DXBC UI"},
    {0x8bbf4d786e48087bull, "DXBC UI"},
    {0x66edd27d0eee6832ull, "DXBC UI"},
    {0x856a6b7b9b7c29c1ull, "DXBC UI (DataPS cb0[2048] indexed)"},
    {0xc3cdb0ab85bcf8bbull, "DXBC UI"},
};
constexpr uint64_t kKeepPs[] = {
    0xd9f63f9710bd01f4ull, 0x075aac9fb66cc61eull, 0x26b426fb597f330aull, 0x0c077c58c218c591ull, 0x3ce955ee611a18a9ull,
    0xea96138d4f5cc133ull, 0x3a4402865fd0e7eaull, 0x70d989021695dcceull, 0x62af5630733eb56full, 0xbece6ca5657e6fb6ull,
    0x77c0ee0832aff0caull, 0x9fdb2113b0f48e3bull, 0x238e8e095a885a2cull, 0x9ca1098f94c049faull, 0xc42939d8217e535dull,
    0x7afcce3f72bd9f2eull, 0x75b4c8e2a6751b88ull, 0x36c92530328fff4bull, 0x390c2ff1ba39cc92ull, 0x90e32d3dc844dd2full,
    0xc8ace9ad551099c9ull, 0xff49679fc319524bull, 0x72b0d916a7aafd67ull};

// A shader's plan with no root signature (a whole rule or a KEEP finds no cbuffer: none needed).
mv::LivePlan plan_of(const std::vector<mv::LiveRule>& rules, uint64_t hash, uint32_t stage, uint32_t cbv = 0) {
    mv::LiveShader sh;
    sh.hash = hash;
    sh.stage = stage;
    sh.cbvsKnown = true;
    sh.cbvs = {cbv};
    return mv::live_plan(rules, &sh, 1, nullptr);
}

// The held-still decision: a shader with no rule held at 58%, then the slider moved four times (52, 46, 40, 34%):
// no new try (the run made the focus textures and dropped back at each step); a try once the rules or the rooms
// change. Control: the old rule (any new share clears the hold) tries at each step.
void retry_checks() {
    const uint64_t at = mv::live_context(0xA71A5, 3, 7);
    int tries = 0, keeps = 0, oldTries = 0;
    for (int step = 0; step < 4; ++step) {
        const mv::LiveRetry r = mv::live_retry(true, at, mv::live_context(0xA71A5, 3, 7), true);
        tries += r == mv::LiveRetry::kTry ? 1 : 0;
        keeps += r == mv::LiveRetry::kKeep ? 1 : 0;
        oldTries += mv::live_retry(true, 0, 0, true) == mv::LiveRetry::kTry ? 1 : 0;  // (not a still hold: as before)
    }
    const bool quiet = mv::live_retry(true, at, at, false) == mv::LiveRetry::kNone;
    const bool rules = mv::live_retry(true, at, mv::live_context(0xA71A5, 3, 8), false) == mv::LiveRetry::kTry;
    const bool rooms = mv::live_retry(true, at, mv::live_context(0xB0B, 3, 7), true) == mv::LiveRetry::kTry;
    const bool path = mv::live_retry(true, at, mv::live_context(0xA71A5, 4, 7), false) == mv::LiveRetry::kTry;
    const bool none = mv::live_retry(false, at, at, true) == mv::LiveRetry::kNone && at != 0;
    const bool ok = tries == 0 && keeps == 4 && quiet && rules && rooms && path && none;
    std::printf(
        "ace gate live-retry: 4 slider steps on a still hold: tries=%d kept=%d; tried again on rules=%d rooms=%d "
        "path=%d -> %s\n",
        tries, keeps, rules ? 1 : 0, rooms ? 1 : 0, path ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "live retry: a still hold isn't tried at each slider step, only once what it depends on changed");
    std::printf("ace gate live-retry control: a hold that isn't still, 4 slider steps: tries=%d -> %s\n", oldTries,
                oldTries == 4 ? "FAIL as it must" : "CHECK");
    check(oldTries == 4, "live retry: the control: any new share tries again");
}

// Slice-1 mode's decision: served with every stereo draw split (or no doubling at all: the eyes are the game's own
// calls); refused, named, with the doubled route's one call, MSAA rooms, a one-call draw met, the key off. Control:
// without the split's condition a doubled one-call route would be taken as served.
void slice1_checks() {
    const bool served = !mv::live_slice1_refused(true, true, true, false, false) &&
                        !mv::live_slice1_refused(true, false, false, false, false);
    const char* oneCall = mv::live_slice1_refused(true, true, false, false, false);
    const bool refused = oneCall && mv::live_slice1_refused(true, true, true, true, false) &&
                         mv::live_slice1_refused(true, true, true, false, true) &&
                         mv::live_slice1_refused(false, true, true, false, false);
    const bool ok = served && refused;
    std::printf(
        "ace gate live-slice1 decision: split served=%d; one call, MSAA, a one-call draw met, key off "
        "refused=%d (%s) -> %s\n",
        served ? 1 : 0, refused ? 1 : 0, oneCall ? oneCall : "-", ok ? "PASS" : "CHECK");
    check(ok, "live slice 1: served only where every stereo draw is split, refused and named otherwise");
    const bool ctl = !mv::live_slice1_refused(true, false, false, false, false);  // (the split's test left out)
    std::printf(
        "ace gate live-slice1 decision control: the split's condition left out, a doubled one-call route "
        "served=%d -> %s\n",
        ctl ? 1 : 0, ctl ? "FAIL as it must" : "CHECK");
    check(ctl, "live slice 1: the control: without the split's condition the one-call route would be served");
}

// Every rule passes the core's check; each pass outside the eyes plans whole with nothing patched; each pixel shader
// with a KEEP is known with nothing patched. Control: the rules before this change
// leave them all unknown (held: the run's hold).
void plan_checks() {
    const std::vector<mv::LiveRule> rules = ace_rules();
    int bad = 0;
    for (const mv::LiveRule& r : rules) bad += mv::live_rule_bad(r) ? 1 : 0;
    int whole = 0, keep = 0;
    for (const uint64_t h : kWholeCs) {
        const mv::LivePlan p = plan_of(rules, h, mv::kLiveStageCs);
        whole += p.known && p.wholeGroups && p.params.empty() && p.edits.empty() && !p.hold ? 1 : 0;
    }
    for (const uint64_t h : kKeepPs) {  // (b0 or b2 bound: the wildcard's b1 rows aren't theirs)
        const mv::LivePlan p = plan_of(rules, h, mv::kLiveStagePs, 2);
        keep += p.known && !p.wholeGroups && p.params.empty() && !p.hold ? 1 : 0;
    }
    const bool ok =
        bad == 0 && whole == static_cast<int>(std::size(kWholeCs)) && keep == static_cast<int>(std::size(kKeepPs));
    std::printf("ace gate live-rules plans: %zu rules refused=%d; whole cs=%d/%zu; keep ps=%d/%zu -> %s\n",
                rules.size(), bad, whole, std::size(kWholeCs), keep, std::size(kKeepPs), ok ? "PASS" : "CHECK");
    check(ok, "live rules: every pass outside the eyes whole, every pixel shader KEEP");
    const std::vector<mv::LiveRule> before = ace_rules(0, kRulesBefore);
    int unknown = 0;
    for (const uint64_t h : kWholeCs) unknown += plan_of(before, h, mv::kLiveStageCs).known ? 0 : 1;
    for (const uint64_t h : kKeepPs) unknown += plan_of(before, h, mv::kLiveStagePs, 2).known ? 0 : 1;
    const int all = static_cast<int>(std::size(kWholeCs) + std::size(kKeepPs));
    std::printf("ace gate live-rules plans control: the rules before, unknown=%d/%d -> %s\n", unknown, all,
                unknown == all ? "FAIL as it must" : "CHECK");
    check(unknown == all, "live rules: the control: before the rules each of them held the launch size");
}

// ACE's mip chain (0064638f, the generic GenerateMips: srcMipLevel, numMipLevels, texelSize, nonPowerOfTwo) on its
// 1024x1024 texture, mip 1 from mip 0 by the shader's own math (uv = (id + 0.5) x texelSize, a bilinear tap at the
// 2x2 centre), dispatched as the core issues it at 58% (ACE's launch eye 2595x2084 -> 1504x1200): under its whole
// rule the groups as the game gave them and its constants untouched, so every texel equals the launch size's; nothing
// of an eye is written. Control: KEEP alone cuts its groups by the share (the right part of mip 1 never written).
struct MipRun {
    int wrong = 0, unwritten = 0;
};
MipRun mip_run(const mv::LivePlan& plan) {
    constexpr uint32_t kSrc = 1024, kDst = 512, kThreads = 8;
    std::vector<float> src(kSrc * kSrc);
    for (uint32_t y = 0; y < kSrc; ++y)
        for (uint32_t x = 0; x < kSrc; ++x) src[y * kSrc + x] = static_cast<float>((x * 7 + y * 13) % 251);
    // The game's constants (row 0: srcMipLevel 0, numMipLevels 1, texelSize 1/512; row 1: nonPowerOfTwo 0, sRGB 0).
    uint32_t words[8] = {0, 1, 0, 0, 0, 0, 0, 0};
    const float texel = 1.0f / kDst;
    std::memcpy(&words[2], &texel, 4);
    std::memcpy(&words[3], &texel, 4);
    uint32_t live[8];
    std::memcpy(live, words, sizeof(words));
    const mv::LiveFactors f = mv::live_factors(2595, 2084, 1504, 1200);
    for (const mv::LiveParam& p : plan.params) mv::live_apply(p.ops, live, 8, f);
    uint32_t gx = kDst / kThreads, gy = kDst / kThreads;
    if (!plan.wholeGroups) {  // (the core's live_dispatch_groups for a plan that cuts)
        gx = mv::live_groups(gx, kThreads, 2595, 1504, true);
        gy = mv::live_groups(gy, kThreads, 2084, 1200, false);
    }
    float tx = 0, ty = 0;
    std::memcpy(&tx, &live[2], 4);
    std::memcpy(&ty, &live[3], 4);
    std::vector<float> dst(kDst * kDst, -1.0f);
    for (uint32_t y = 0; y < gy * kThreads && y < kDst; ++y)
        for (uint32_t x = 0; x < gx * kThreads && x < kDst; ++x) {
            // (a bilinear tap at uv over the source: its four nearest texels by their weights)
            const float sx = (x + 0.5f) * tx * kSrc - 0.5f, sy = (y + 0.5f) * ty * kSrc - 0.5f;
            const int x0 = static_cast<int>(std::floor(sx)), y0 = static_cast<int>(std::floor(sy));
            const float ax = sx - x0, ay = sy - y0;
            auto at = [&](int u, int v) {
                u = std::clamp(u, 0, static_cast<int>(kSrc) - 1), v = std::clamp(v, 0, static_cast<int>(kSrc) - 1);
                return src[static_cast<size_t>(v) * kSrc + u];
            };
            dst[y * kDst + x] = (at(x0, y0) * (1 - ax) + at(x0 + 1, y0) * ax) * (1 - ay) +
                                (at(x0, y0 + 1) * (1 - ax) + at(x0 + 1, y0 + 1) * ax) * ay;
        }
    MipRun out;
    for (uint32_t y = 0; y < kDst; ++y)
        for (uint32_t x = 0; x < kDst; ++x) {
            const float want = (src[(2 * y) * kSrc + 2 * x] + src[(2 * y) * kSrc + 2 * x + 1] +
                                src[(2 * y + 1) * kSrc + 2 * x] + src[(2 * y + 1) * kSrc + 2 * x + 1]) /
                               4.0f;
            const float got = dst[y * kDst + x];
            if (got == -1.0f)
                ++out.unwritten;
            else if (std::fabs(got - want) > 1e-3f)
                ++out.wrong;
        }
    return out;
}
void mip_checks() {
    const std::vector<mv::LiveRule> rules = ace_rules();
    const mv::LivePlan whole = plan_of(rules, 0x0064638ff1a7e55dull, mv::kLiveStageCs);
    const MipRun run = mip_run(whole);
    const bool ok = whole.wholeGroups && run.wrong == 0 && run.unwritten == 0;
    std::printf("ace gate live-rules mip chain: 1024 -> 512 at 58%%, groups whole=%d, wrong=%d, unwritten=%d -> %s\n",
                whole.wholeGroups ? 1 : 0, run.wrong, run.unwritten, ok ? "PASS" : "CHECK");
    check(ok, "live rules: a pass outside the eyes makes the launch size's output under its whole rule");
    std::vector<mv::LiveRule> keepOnly = rules;
    for (mv::LiveRule& r : keepOnly)
        if (r.shader == 0x0064638ff1a7e55dull) r.op = mv::kLiveKeep;
    const MipRun cut = mip_run(plan_of(keepOnly, 0x0064638ff1a7e55dull, mv::kLiveStageCs));
    std::printf("ace gate live-rules mip chain control: KEEP alone, unwritten=%d of 262144 -> %s\n", cut.unwritten,
                cut.unwritten > 0 ? "FAIL as it must" : "CHECK");
    check(cut.unwritten > 0, "live rules: the control: KEEP alone cuts the mip chain's groups by the share");
}

// The capture of build 27449094 (manifest.csv: digest, bytes, kind, stage; containers\<digest>.dxil, DXBC too): every shader a
// rule names is in it (a typo fails), every shader the run saw write a room or draw into one has a rule (its own, or
// renderPassData's b1 for a pixel shader binding it), every pass of the run's post lines outside the eyes is ruled or
// one of the two left held. Control: the flags shader's KEEP taken out fails the room check.
std::vector<uint8_t> read_all(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
struct Captured {
    uint32_t stage = 0;
    bool bindsB1 = false;
    bool cbvsKnown = false;
    std::vector<uint32_t> cbvs;
};
void capture_checks() {
    char* env = nullptr;
    size_t envLen = 0;
    _dupenv_s(&env, &envLen, "SQVFR_ACE_SHADERS");
    const std::filesystem::path dir = env && *env ? env : "D:/sim-qvfr-builds/ace-shaders/27449094";
    std::free(env);
    std::error_code ec;
    if (!std::filesystem::exists(dir / "manifest.csv", ec)) {
        std::printf("ace gate live-rules capture: %s not on this PC -> SKIP\n", dir.string().c_str());
        return;
    }
    std::map<uint64_t, Captured> shaders;
    std::ifstream m(dir / "manifest.csv");
    std::string line;
    std::getline(m, line);  // (the header)
    while (std::getline(m, line)) {
        std::vector<std::string> f;
        for (size_t p = 0; p <= line.size();) {
            const size_t q = std::min(line.find(',', p), line.size());
            f.push_back(line.substr(p, q - p));
            p = q + 1;
        }
        if (f.size() < 4) continue;
        // (a DXBC container is kept with the .dxil extension too: by its digest)
        std::vector<uint8_t> code = read_all(dir / "containers" / (f[0] + ".dxil"));
        if (code.empty()) code = read_all(dir / "containers" / (f[0] + "." + f[2]));
        if (code.empty()) continue;
        Captured c;
        c.stage = f[3] == "ps" ? mv::kLiveStagePs : f[3] == "cs" ? mv::kLiveStageCs : mv::kLiveStageVs;
        std::vector<uint32_t> cbvs;
        c.cbvsKnown = mv::psv_cbvs(code.data(), code.size(), cbvs);
        c.bindsB1 = c.cbvsKnown && std::find(cbvs.begin(), cbvs.end(), 1u) != cbvs.end();
        c.cbvs = cbvs;
        shaders[mv::live_hash(code.data(), code.size())] = c;
    }
    // The shaders the run saw write rooms (post lines' room UAVs: hiZ, the depth resolves) or draw into them (its
    // per-eye and full-screen lines, the flags pass's object flags).
    constexpr uint64_t kRoomCs[] = {0xb2c420b3fbf33593ull, 0xaf10a15a14178d5aull, 0x83596d6c41a2c1edull};
    constexpr uint64_t kRoomPs[] = {
        0xd9f63f9710bd01f4ull, 0x0c302662ca335cebull, 0x8a58c180e8dc2687ull, 0x144144b747943a21ull,
        0x22a5273b66ab9224ull, 0x23425b0f639f373full, 0x25e607c0c2c8c8c3ull, 0x430f1387e2b49d9cull,
        0x460dd983707f74a8ull, 0x513b4eba5b19acd9ull, 0x72625e1d63352fd9ull, 0x769fb877f2503fcdull,
        0xb24b91ead1b50df5ull, 0xba611956f8a03139ull, 0xcb5f9b27b66d16b7ull, 0xcc7e889f92e82b40ull,
        0xd2074a1413bd7892ull, 0xdfaead1bcb404640ull, 0xe91bc744c33fc74eull, 0xfe2ac43a229e0493ull};
    auto unruled = [&](const std::vector<mv::LiveRule>& rules, int& missing) {
        int n = 0;
        auto ruled = [&](uint64_t h, uint32_t stage) {
            const auto it = shaders.find(h);
            if (it == shaders.end()) return ++missing, false;
            for (const mv::LiveRule& r : rules)
                if (r.shader == h && (r.stage & stage)) return true;
            return stage == mv::kLiveStagePs && it->second.bindsB1;  // (renderPassData's wildcard)
        };
        for (const uint64_t h : kRoomCs) n += ruled(h, mv::kLiveStageCs) ? 0 : 1;
        for (const uint64_t h : kRoomPs) n += ruled(h, mv::kLiveStagePs) ? 0 : 1;
        return n;
    };
    const std::vector<mv::LiveRule> rules = ace_rules();
    int notCaptured = 0;
    for (const mv::LiveRule& r : rules) notCaptured += r.shader && !shaders.count(r.shader) ? 1 : 0;
    int missing = 0;
    const int rooms = unruled(rules, missing);
    int post = 0;
    for (const uint64_t h : kWholeCs) post += plan_of(rules, h, mv::kLiveStageCs).known ? 0 : 1;
    for (const uint64_t h : kChain) post += shaders.count(h) ? 0 : 1;
    const bool ok = !shaders.empty() && notCaptured == 0 && missing == 0 && rooms == 0 && post == 0;
    std::printf(
        "ace gate live-rules capture: %zu shaders hashed, rules naming no captured shader=%d, room writers without a "
        "rule=%d (not captured %d), post passes unruled=%d -> %s\n",
        shaders.size(), notCaptured, rooms, missing, post, ok ? "PASS" : "CHECK");
    check(ok, "live rules: every captured shader known to write rooms has a rule");
    std::vector<mv::LiveRule> lessFlags;
    for (const mv::LiveRule& r : rules)
        if (r.shader != 0xd9f63f9710bd01f4ull) lessFlags.push_back(r);
    int m2 = 0;
    const int ctl = unruled(lessFlags, m2);
    std::printf(
        "ace gate live-rules capture control: the flags shader's rule out, room writers without a rule=%d -> %s\n", ctl,
        ctl == 1 ? "FAIL as it must" : "CHECK");
    check(ctl == 1, "live rules: the control: a room writer without a rule is caught");
    // Every captured pixel shader through the core's plan as a draw into room textures (its CBVs from its PSV0): one
    // that would hold must be on the explained list; one on the list must still hold (a rule added: off the list).
    auto holds = [&](const std::vector<mv::LiveRule>& rs, std::vector<uint64_t>& unexplained) {
        int n = 0;
        for (const auto& [h, c] : shaders) {
            if (c.stage != mv::kLiveStagePs) continue;
            mv::LiveShader sh;
            sh.hash = h;
            sh.stage = mv::kLiveStagePs;
            sh.cbvsKnown = c.cbvsKnown;
            sh.cbvs = c.cbvs;
            if (mv::live_plan(rs, &sh, 1, nullptr).known) continue;
            ++n;
            if (std::none_of(std::begin(kUnruledPs), std::end(kUnruledPs), [&](const Unruled& u) { return u.hash == h; }))
                unexplained.push_back(h);
        }
        return n;
    };
    std::vector<uint64_t> unexplained;
    const int wouldHold = holds(rules, unexplained);
    int listedRuled = 0;
    for (const Unruled& u : kUnruledPs) {
        const auto it = shaders.find(u.hash);
        mv::LiveShader sh;
        sh.hash = u.hash;
        sh.stage = mv::kLiveStagePs;
        if (it != shaders.end()) sh.cbvsKnown = it->second.cbvsKnown, sh.cbvs = it->second.cbvs;
        listedRuled += mv::live_plan(rules, &sh, 1, nullptr).known ? 1 : 0;
    }
    const bool psOk = unexplained.empty() && listedRuled == 0 && wouldHold == static_cast<int>(std::size(kUnruledPs));
    std::printf(
        "ace gate live-rules pixel shaders: would hold as a draw into rooms=%d, explained=%zu, unexplained=%zu, listed "
        "but ruled=%d -> %s\n",
        wouldHold, std::size(kUnruledPs), unexplained.size(), listedRuled, psOk ? "PASS" : "CHECK");
    for (const uint64_t h : unexplained) std::printf("     unexplained: ps %016llx\n", static_cast<unsigned long long>(h));
    check(psOk, "live rules: every captured pixel shader that would hold is on the explained list");
    std::vector<mv::LiveRule> lessVelocity;
    for (const mv::LiveRule& r : rules)
        if (r.shader != 0x7afcce3f72bd9f2eull) lessVelocity.push_back(r);
    std::vector<uint64_t> ctlUnexplained;
    holds(lessVelocity, ctlUnexplained);
    std::printf("ace gate live-rules pixel shaders control: the velocity shader's rule out, unexplained=%zu -> %s\n",
                ctlUnexplained.size(), ctlUnexplained.size() == 1 ? "FAIL as it must" : "CHECK");
    check(ctlUnexplained.size() == 1, "live rules: the control: the run's velocity shader without its rule is caught");
}

// The sky scattering chain as ACE runs it: atmosphericScattering (832bf3b4) fills a 163x131 grid by view ray (a share
// of the frustum: here a smooth function of its uv), its upscaling (447ee44c) blurs it by uv over its own texture to
// 1298x131 then 1298x1042 (out = 1/4 S(uv - d) + 1/2 S(uv) + 1/4 S(uv + d), uv = (id + 0.5) / outputTextureSize, d =
// direction x texelSize), and a scene pixel shader reads it at view uv = (SV_Position - 98.xy) / 98.zw, row 98 patched
// by ACE's rules. At 58% and 25% of a 2595x2084 eye, each region pixel of both eyes must read what a game of the
// region's size reads at that pixel (uv = (x + 0.5) / w): the chain whole (its rule), the reader's uv by the region.
// Controls: the old rule (row 98.zw as 1 / size: x 1/f) and the chain cut to the region's share (its groups by the
// share, the rest of the texture not written) both miss.
struct Tex {
    uint32_t w = 0, h = 0;
    std::vector<float> v;
    float at(int x, int y) const {
        x = std::clamp(x, 0, static_cast<int>(w) - 1), y = std::clamp(y, 0, static_cast<int>(h) - 1);
        return v[static_cast<size_t>(y) * w + x];
    }
    float sample(float u, float t) const {  // (a bilinear tap, clamped, as the sampler)
        const float sx = u * w - 0.5f, sy = t * h - 0.5f;
        const int x0 = static_cast<int>(std::floor(sx)), y0 = static_cast<int>(std::floor(sy));
        const float ax = sx - x0, ay = sy - y0;
        return (at(x0, y0) * (1 - ax) + at(x0 + 1, y0) * ax) * (1 - ay) +
               (at(x0, y0 + 1) * (1 - ax) + at(x0 + 1, y0 + 1) * ax) * ay;
    }
};
// One upscaling pass into `out`, groups of 16x16, `gx` x `gy` of them run (the rest left 0: not written).
void upscale(const Tex& in, Tex& out, float dirX, float dirY, uint32_t gx, uint32_t gy) {
    out.v.assign(static_cast<size_t>(out.w) * out.h, 0.0f);
    const float dx = dirX / in.w, dy = dirY / in.h;
    for (uint32_t y = 0; y < out.h && y < gy * 16; ++y)
        for (uint32_t x = 0; x < out.w && x < gx * 16; ++x) {
            const float u = (x + 0.5f) / out.w, t = (y + 0.5f) / out.h;
            out.v[static_cast<size_t>(y) * out.w + x] =
                0.25f * in.sample(u - dx, t - dy) + 0.5f * in.sample(u, t) + 0.25f * in.sample(u + dx, t + dy);
        }
}
struct ChainRun {
    int wrong = 0, checked = 0;
    double worst = 0;
};
ChainRun chain_run(const std::vector<mv::LiveRule>& rules, double share, bool cutChain) {
    constexpr uint32_t kW = 2595, kH = 2084;
    const mv::LiveEyes le = mv::live_eye_size(kW, kH, share, share);
    const uint32_t w = le.on() ? le.w : kW, h = le.on() ? le.h : kH;
    Tex grid{163, 131, {}};
    for (uint32_t y = 0; y < grid.h; ++y)
        for (uint32_t x = 0; x < grid.w; ++x) {
            const float u = (x + 0.5f) / grid.w, t = (y + 0.5f) / grid.h;  // (the ray's share of the frustum)
            grid.v.push_back(std::sin(3.1f * u) + std::cos(2.3f * t) + 0.7f * u * t);
        }
    // The chain's groups: as given under its whole rule; the control cuts them by the share (by pixel, as a plan
    // without WHOLE_GROUPS would).
    auto groups = [&](uint32_t n, uint32_t launch, uint32_t live, bool x) {
        return cutChain ? mv::live_groups(n, 16, launch, live, x) : n;
    };
    Tex mid{1298, 131, {}}, up{1298, 1042, {}}, ref{1298, 1042, {}}, refMid{1298, 131, {}};
    upscale(grid, mid, 1, 0, groups(82, kW, w, true), groups(9, kH, h, false));
    upscale(mid, up, 0, 1, groups(82, kW, w, true), groups(66, kH, h, false));
    upscale(grid, refMid, 1, 0, 82, 9);  // (the chain as a game whose eye is the region's size runs it: whole)
    upscale(refMid, ref, 0, 1, 82, 66);
    ChainRun out;
    const mv::LiveFactors f = mv::live_factors(kW, kH, w, h);
    for (uint32_t eye = 0; eye < 2; ++eye) {
        // Row 98 as the game writes it for this eye (screenOffset e x W, 0; the view's size), then ACE's rules.
        std::vector<uint32_t> words(128 * 4, 0u);
        const float launch[4] = {static_cast<float>(eye * kW), 0.0f, static_cast<float>(kW), static_cast<float>(kH)};
        std::memcpy(&words[98 * 4], launch, sizeof(launch));
        for (const mv::LiveRule& r : rules)
            if (!r.shader && r.stage == mv::kLiveStagePs && r.row == 98) {
                const mv::LiveOp op{r.row, r.components, r.op, r.type, r.srcRow, r.srcComp, r.coef};
                mv::live_apply({op}, words.data(), 128 * 4, f);
            }
        float row[4];
        std::memcpy(row, &words[98 * 4], sizeof(row));
        for (uint32_t y = 0; y < h; y += 7)
            for (uint32_t x = 0; x < w; x += 7) {
                const float px = eye * w + x + 0.5f, py = y + 0.5f;  // (SV_Position in the eye's region)
                const float got = up.sample((px - row[0]) / row[2], (py - row[1]) / row[3]);
                const float want = ref.sample((x + 0.5f) / w, (y + 0.5f) / h);
                const double d = std::fabs(static_cast<double>(got) - want);
                out.worst = std::max(out.worst, d);
                out.wrong += d > 1e-3 ? 1 : 0;
                ++out.checked;
            }
    }
    return out;
}
void chain_checks() {
    const std::vector<mv::LiveRule> rules = ace_rules();
    bool ok = true;
    for (const double share : {0.58, 0.25}) {
        const ChainRun r = chain_run(rules, share, false);
        const bool pass = r.wrong == 0 && r.checked > 0;
        ok = ok && pass;
        std::printf(
            "ace gate live-rules scattering chain %.0f%%: whole chain, reader by row 98: pixels=%d wrong=%d worst=%.2g "
            "-> %s\n",
            share * 100, r.checked, r.wrong, r.worst, pass ? "PASS" : "CHECK");
    }
    check(ok, "live rules: the scattering chain whole and its reader by the region's view uv match the region's game");
    std::vector<mv::LiveRule> inv = rules;  // (the rule before: 98.zw as 1 / size)
    for (mv::LiveRule& r : inv)
        if (!r.shader && r.row == 98 && (r.components == 4 || r.components == 8))
            r.op = r.components == 4 ? mv::kLiveInvX : mv::kLiveInvY;
    const ChainRun ctlInv = chain_run(inv, 0.58, false);
    const ChainRun ctlCut = chain_run(rules, 0.58, true);
    std::printf(
        "ace gate live-rules scattering chain control: row 98.zw as 1 / size wrong=%d; the chain cut to the region's "
        "share wrong=%d -> %s\n",
        ctlInv.wrong, ctlCut.wrong, ctlInv.wrong > 0 && ctlCut.wrong > 0 ? "FAIL as it must" : "CHECK");
    check(ctlInv.wrong > 0 && ctlCut.wrong > 0, "live rules: the controls: the old row 98 rule and a cut chain miss");
}

// The let-through rule for a dispatch with no rule (live_unruled_verdict), each condition flipped on a harmless pass
// (a 1024x1024 texture and a 1 MB buffer, nothing read) at ACE's launch eye 2595x2084 and a 58% region 1504x1200:
// a room written, a room read, an unbounded or bindless table, a write not seen, an eye-shaped output (the eye, half an
// eye, a 16-pixel tile grid, the live region, half of it) and a buffer of an element a tile all hold; the harmless pass
// is let through. Control: the key off holds it, as before.
void compute_checks() {
    auto harmless = []() {
        mv::LiveDispatchFacts f;
        f.writesKnown = f.readsKnown = true;
        f.outs[0] = {false, 1024, 1024};
        f.outs[1] = {true, 1u << 20, 1};
        f.n = 2;
        f.launchW = 2595, f.launchH = 2084, f.liveW = 1504, f.liveH = 1200;
        return f;
    };
    int shaped = -1;
    const bool passes = mv::live_unruled_verdict(harmless(), shaped) == nullptr;
    struct Case {
        const char* what;
        mv::LiveDispatchFacts f;
    };
    std::vector<Case> cases;
    auto add = [&](const char* what, auto change) {
        mv::LiveDispatchFacts f = harmless();
        change(f);
        cases.push_back({what, f});
    };
    add("a room written", [](mv::LiveDispatchFacts& f) { f.writesRoom = true; });
    add("a write not seen", [](mv::LiveDispatchFacts& f) { f.writesKnown = false; });
    add("a room read", [](mv::LiveDispatchFacts& f) { f.readsRoom = true; });
    add("an unbounded or bindless table", [](mv::LiveDispatchFacts& f) { f.readsKnown = false; });
    add("the eye 2595x2084", [](mv::LiveDispatchFacts& f) { f.outs[0] = {false, 2595, 2084}; });
    add("both eyes 5190x2084", [](mv::LiveDispatchFacts& f) { f.outs[0] = {false, 5190, 2084}; });
    add("half an eye 1298x1042", [](mv::LiveDispatchFacts& f) { f.outs[0] = {false, 1298, 1042}; });
    add("a 16-pixel grid 163x131", [](mv::LiveDispatchFacts& f) { f.outs[0] = {false, 163, 131}; });
    add("the live region 1504x1200", [](mv::LiveDispatchFacts& f) { f.outs[0] = {false, 1504, 1200}; });
    add("half the live region 752x600", [](mv::LiveDispatchFacts& f) { f.outs[0] = {false, 752, 600}; });
    add("64 B a 16-pixel tile", [](mv::LiveDispatchFacts& f) { f.outs[1] = {true, 163ull * 131 * 64, 1}; });
    int held = 0;
    for (const Case& c : cases) {
        const char* why = mv::live_unruled_verdict(c.f, shaped);
        held += why ? 1 : 0;
        std::printf("     %s: %s\n", c.what, why ? why : "let through (CHECK)");
    }
    const bool ok = passes && held == static_cast<int>(cases.size());
    std::printf("ace gate live-compute pass: the harmless pass let through=%d; each condition holds %d/%zu -> %s\n",
                passes ? 1 : 0, held, cases.size(), ok ? "PASS" : "CHECK");
    check(ok, "live compute pass: let through only when every condition is known to hold");
    mv::LiveDispatchFacts off = harmless();
    off.key = false;
    const bool offHeld = mv::live_unruled_verdict(off, shaped) != nullptr;
    std::printf("ace gate live-compute pass control: the key off, the harmless pass held=%d -> %s\n", offHeld ? 1 : 0,
                offHeld ? "FAIL as it must" : "CHECK");
    check(offHeld, "live compute pass: the control: the key off holds every dispatch with no rule");
}

// Every dispatch line of the ACE logs under D:\sim-qvfr-builds (the post stage's: room SRV/UAV counts, tables not
// recorded or unbounded, the first other UAV's size) through the same verdict, with the session's offered eye size:
// how many distinct shaders with no rule would be let through, how many held and why (the first output only: a line
// names one). Skipped where the logs aren't on this PC.
void log_replay_checks() {
    const std::filesystem::path root = "D:/sim-qvfr-builds";
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        std::printf("ace gate live-compute pass logs: %s not on this PC -> SKIP\n", root.string().c_str());
        return;
    }
    std::vector<std::filesystem::path> logs;
    std::vector<std::filesystem::path> dirs{root};
    for (int depth = 0; depth < 4 && !dirs.empty(); ++depth) {
        std::vector<std::filesystem::path> next;
        for (const auto& d : dirs)
            for (const auto& e : std::filesystem::directory_iterator(d, ec)) {
                if (!e.is_directory(ec)) continue;
                const std::filesystem::path logsDir = e.path() / "games" / "ace" / "logs";
                if (std::filesystem::exists(logsDir, ec))
                    for (const auto& f : std::filesystem::directory_iterator(logsDir, ec)) {
                        const std::string n = f.path().filename().string();
                        if (n.rfind("session-", 0) == 0 && f.path().extension() == ".log") logs.push_back(f.path());
                    }
                if (e.path().filename() != "games" && depth < 3) next.push_back(e.path());
            }
        dirs.swap(next);
    }
    std::set<uint64_t> ruled;
    for (const ace::LiveConstRule& r : ace::kLiveConstRules)
        if (r.stage == ace::kRuleCs) ruled.insert(r.shader);
    std::map<uint64_t, std::string> verdict;  // (a shader's: the first held reason seen, else "let through")
    size_t lines = 0;
    auto num = [](const std::string& s, const char* key) {
        const size_t at = s.find(key);
        return at == std::string::npos ? 0ll : std::atoll(s.c_str() + at + std::strlen(key));
    };
    for (const auto& L : logs) {
        std::ifstream in(L);
        uint32_t eyeW = 0, eyeH = 0;
        for (std::string line; std::getline(in, line);) {
            if (const size_t at = line.find("offered view 0 "); at != std::string::npos)
                sscanf_s(line.c_str() + at + 15, "%ux%u", &eyeW, &eyeH);
            const size_t p = line.find("multiview: post: pipeline ");
            if (p == std::string::npos || line.find(" 0000000000000000 dispatch ") == std::string::npos || !eyeW)
                continue;
            ++lines;
            char a[24] = {}, b[24] = {}, c[24] = {};
            if (sscanf_s(line.c_str() + p + 26, "%23s %23s %23s", a, 24u, b, 24u, c, 24u) != 3) continue;
            const uint64_t h = std::strtoull(b, nullptr, 16);
            if (ruled.count(h)) continue;
            mv::LiveDispatchFacts f;
            f.launchW = f.liveW = eyeW, f.launchH = f.liveH = eyeH;
            const long long roomSrv = num(line, "room SRV "), roomUav = num(line, "room UAV "),
                            unrec = num(line, "not recorded "), unb = num(line, "unbounded ");
            const bool heap = line.find("heap indexed yes") != std::string::npos,
                       rootUav = line.find("root UAV yes") != std::string::npos;
            const size_t ub = line.find("(UAV ", line.find("unbounded "));
            const long long unbUav = ub == std::string::npos ? 0 : std::atoll(line.c_str() + ub + 5);
            f.writesRoom = roomUav > 0;
            f.writesKnown = !unrec && !unbUav && !heap && !rootUav;
            f.readsRoom = roomSrv > 0;
            f.readsKnown = !unrec && !unb && !heap;
            if (const size_t o = line.find("; other UAV "); o != std::string::npos) {
                const size_t sp = line.find(' ', o + 12);
                unsigned long long w = 0;
                unsigned hh = 0;
                if (sp != std::string::npos && sscanf_s(line.c_str() + sp + 1, "%llux%u", &w, &hh) == 2) {
                    f.outs[0] = {hh <= 1, w, hh};  // (a buffer prints its bytes x 1)
                    f.n = 1;
                }
            }
            int shaped = -1;
            const char* why = mv::live_unruled_verdict(f, shaped);
            std::string& v = verdict[h];
            if (why && (v.empty() || v == "let through"))
                v = why;
            else if (v.empty())
                v = "let through";
        }
    }
    std::map<std::string, int> counts;
    for (const auto& [h, v] : verdict) ++counts[v];
    std::printf("ace gate live-compute pass logs: %zu logs, %zu dispatch lines, %zu shaders with no rule:\n",
                logs.size(), lines, verdict.size());
    for (const auto& [v, n] : counts) std::printf("     %d: %s\n", n, v.c_str());
    for (const auto& [h, v] : verdict)
        if (v != "let through")
            std::printf("     held: cs %016llx: %s\n", static_cast<unsigned long long>(h), v.c_str());
    std::printf("ace gate live-compute pass logs: read -> %s\n", lines > 0 ? "PASS" : "CHECK");
    check(lines > 0, "live compute pass: the logs' dispatch lines read");
}

// The switch window (ACE's own inputs, games/ace/live_eyes.h, polled every 250 ms as focus_images.cpp's
// live_inputs_now does): how long after the player turns on ACE's FSR or its MSAA the mod still lets the eyes be drawn
// live (90 Hz frames). FSR: DLSS counts as running for 2 s after its last evaluation (live_running's window), so FSR
// is taken only after it. MSAA: its resolves count from their first rise, at the next poll. Printed, not judged: the
// size of the window a fix would close (the core's own holds, a pass of FSR's with no rule or MSAA rooms, come a frame
// after the switch on their own and aren't modelled here). Control: a window of 0 ms (hold at the first sign) gives 0
// frames.
struct SwitchRun {
    int framesLive = 0;
    double ms = 0;
};
SwitchRun switch_window(bool fsr, uint64_t windowMs) {
    ace::LiveSeen evals, resolves;
    uint64_t evalCount = 0, resolveCount = 0;
    ace::LiveEyesInputs in;
    uint64_t polledAt = 0;
    bool polled = false;
    SwitchRun r;
    constexpr uint64_t kSwitchMs = 1000;
    for (uint64_t f = 0; f < 90 * 6; ++f) {
        const uint64_t now = f * 1000 / 90;
        const bool after = now >= kSwitchMs;
        if (!after || !fsr) ++evalCount;    // (ACE's DLAA evaluates every frame until FSR takes over)
        if (after && !fsr) ++resolveCount;  // (MSAA: its resolves from the switch on)
        if (!polled || now - polledAt >= 250) {
            polled = true;
            polledAt = now;
            in = ace::LiveEyesInputs{};
            in.dlssSeen = ace::live_running(evals, evalCount, now, windowMs);
            in.msaa = ace::live_running(resolves, resolveCount, now, windowMs ? windowMs : 1);
            in.fsr = !in.dlssSeen;  // (FSR's DLL loaded with the game)
        }
        const bool held = ace::live_eyes_hold_code(in) != 0;
        if (after && !held) ++r.framesLive;
    }
    r.ms = r.framesLive * 1000.0 / 90;
    return r;
}
void switch_checks() {
    const SwitchRun f = switch_window(true, 2000), m = switch_window(false, 2000);
    std::printf(
        "ace gate live-switch window: after the switch the mod still drew live: FSR %d frames (%.0f ms), MSAA %d "
        "frames (%.0f ms) -> %s\n",
        f.framesLive, f.ms, m.framesLive, m.ms, f.framesLive > 0 ? "PASS (measured)" : "CHECK");
    check(f.framesLive > 0, "live switch: the window measured");
    const SwitchRun f0 = switch_window(true, 1);
    std::printf("ace gate live-switch window control: DLSS taken as stopped at once, FSR %d frames live -> %s\n",
                f0.framesLive, f0.framesLive < f.framesLive ? "FAIL as it must (the window is the 2 s)" : "CHECK");
    check(f0.framesLive < f.framesLive, "live switch: the control: the window comes from the 2 s");
}
}  // namespace

int SIM_QVFR_TEST_MAIN() {
    retry_checks();
    slice1_checks();
    plan_checks();
    mip_checks();
    chain_checks();
    capture_checks();
    compute_checks();
    log_replay_checks();
    switch_checks();
    return test_result();
}
