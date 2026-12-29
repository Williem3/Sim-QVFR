// Offline check of ACE's exposure under live eyes (games/ace/live_exposure.h) and the core's finer mip
// (engine/d3d12_multiview_live_consts.h): at ACE's 1444x1160 launch (atlas 2888x1160, its histogram over mip 3 in
// 23x10 groups of 16x16) and shares 100, 60, 30%, the eyes' constants and groups cover the region exactly once and
// meter the same angle a texel within a mip step; with the key off the rules are ACE's as before; on WARP the GPU
// patch with the finer ops matches the CPU reference, and with no finer op it writes what the patch before wrote, byte
// for byte; the exposure line and the probe's slot read back. Each rung prints its verdict line; each control shows
// what it replaces failing. (recon: ace/four-views-live-exposure)
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "engine/d3d12_multiview_live_consts.h"
#include "engine/d3d12_multiview_live_eyes.h"
#include "engine/d3d12_multiview_probe.h"
#include "games/ace/live_exposure.h"
#include "test_util.h"

namespace {

namespace mv = simqvfr::mv12;
using Microsoft::WRL::ComPtr;

mv::LiveRule core_rule(const ace::LiveConstRule& r) {
    mv::LiveRule m;
    m.stage = r.stage, m.shader = r.shader, m.reg = r.reg, m.rows = r.rows, m.row = r.row;
    m.components = r.components, m.op = static_cast<uint8_t>(r.op), m.type = static_cast<uint8_t>(r.type);
    m.srcRow = r.srcRow, m.srcComp = static_cast<uint8_t>(r.srcComp), m.coef = static_cast<uint8_t>(r.coef);
    return m;
}
std::vector<mv::LiveRule> core_rules(bool fix) {
    std::vector<mv::LiveRule> out;
    for (const ace::LiveConstRule& r : ace::live_rules(fix)) out.push_back(core_rule(r));
    return out;
}
uint32_t fbits(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}
// The plan's ops for one of ACE's compute shaders, its b0 a root CBV.
std::vector<mv::LiveOp> ops_of(const std::vector<mv::LiveRule>& rules, uint64_t shader, mv::LivePlan* out = nullptr) {
    mv::RootShape root;
    root.params.resize(1);
    root.params[0].type = D3D12_ROOT_PARAMETER_TYPE_CBV, root.params[0].rootCbv = true, root.params[0].cbvReg = 0;
    mv::LiveShader sh;
    sh.hash = shader, sh.stage = mv::kLiveStageCs, sh.cbvsKnown = true, sh.cbvs = {0u};
    const mv::LivePlan p = mv::live_plan(rules, &sh, 1, &root);
    if (out) *out = p;
    return p.params.empty() ? std::vector<mv::LiveOp>{} : p.params[0].ops;
}

// Key off: the rules handed to the core are ACE's table as it was; on: every rule passes the core's check, the
// histogram's plan meters finer from t0 with its COPY before its FINER. Control: the fix's rules differ.
void rule_checks() {
    const std::vector<ace::LiveConstRule> off = ace::live_rules(false), on = ace::live_rules(true);
    bool same = off.size() == ace::kLiveConstRuleCount;
    for (size_t i = 0; same && i < off.size(); ++i) {
        const ace::LiveConstRule &a = off[i], &b = ace::kLiveConstRules[i];
        same = a.stage == b.stage && a.shader == b.shader && a.reg == b.reg && a.rows == b.rows && a.row == b.row &&
               a.components == b.components && a.op == b.op && a.type == b.type && a.srcRow == b.srcRow &&
               a.srcComp == b.srcComp && a.coef == b.coef;
    }
    int bad = 0;
    for (const mv::LiveRule& r : core_rules(true)) bad += mv::live_rule_bad(r) ? 1 : 0;
    mv::LivePlan hp, hpOff;
    const std::vector<mv::LiveOp> hOps = ops_of(core_rules(true), ace::kHistogramCs, &hp);
    ops_of(core_rules(false), ace::kHistogramCs, &hpOff);
    size_t copyAt = 99, finerAt = 0;
    for (size_t i = 0; i < hOps.size(); ++i) {
        if (hOps[i].op == mv::kLiveCopy) copyAt = i;
        if (hOps[i].op == mv::kLiveFiner) finerAt = i;
    }
    const bool plan = hp.finer && hp.finerSrv == 0 && !hp.hold && hOps.size() == 5 && copyAt < finerAt &&
                      hp.edits.size() == 1 && !hpOff.finer;
    const bool ok = same && bad == 0 && plan && on.size() == off.size() + 2;
    std::printf(
        "ace_live_exposure gate rules: key off same as ACE's table=%d (%zu rules); key on %zu rules refused=%d; "
        "histogram finer=%d from t%u, ops=%zu, COPY at %zu before FINER at %zu; key off finer=%d -> %s\n",
        same ? 1 : 0, off.size(), on.size(), bad, hp.finer ? 1 : 0, hp.finerSrv, hOps.size(), copyAt, finerAt,
        hpOff.finer ? 1 : 0, ok ? "PASS" : "CHECK");
    check(ok, "exposure rules: key off ACE's table as before; key on the finer mip taken by the core's check");
    size_t differ = 0;
    for (size_t i = 0; i < off.size() && i < on.size(); ++i) differ += off[i].op != on[i].op ? 1 : 0;
    std::printf("ace_live_exposure gate rules control: the fix's rules against the table, ops differing=%zu -> %s\n",
                differ, differ ? "FAIL as it must" : "CHECK");
    check(differ > 0, "exposure rules: the control: the fix changes the histogram's rules");
}

// One share at ACE's launch: the eyes' constants (the plan's ops on the game's words), groups, and what they meter.
struct Meter {
    mv::LiveEyes le;
    uint32_t k = 0, gx = 0, gy = 0, res[2] = {}, mip = 0, pad[2] = {}, count = 0;
    double fx = 1, fy = 1;
};
constexpr uint32_t kLaunchW = 1444, kLaunchH = 1160, kAtlasW = 2 * kLaunchW, kGameMip = 3, kGx = 23, kGy = 10;
constexpr uint32_t kGameRes[2] = {361, 145};
Meter meter(double share, bool fix, bool gameGroups = false) {
    Meter m;
    m.le = mv::live_eye_size(kLaunchW, kLaunchH, share, share);
    const uint32_t w = m.le.on() ? m.le.w : kLaunchW, h = m.le.on() ? m.le.h : kLaunchH;
    mv::LiveFactors f = mv::live_factors(kLaunchW, kLaunchH, w, h);
    m.fx = f.fx, m.fy = f.fy;
    uint32_t level = 0;
    const bool grid = mv::live_finer_level(kGx, kGy, 16, 16, kAtlasW, kLaunchH, 12, level);
    m.k = fix && grid ? mv::live_finer_k(mv::live_finer_want(f.fx, f.fy), level, 0, 12) : 0;
    if (m.k && !gameGroups &&
        mv::live_finer_groups(16, 16, kAtlasW, kLaunchH, kLaunchW, kLaunchH, w, h, level, m.k, m.gx, m.gy)) {
    } else {
        m.gx = mv::live_groups(kGx, 16, kLaunchW, w, true);
        m.gy = mv::live_groups(kGy, 16, kLaunchH, h, false);
    }
    f.fine = m.k;
    uint32_t hw[8] = {fbits(-8.0f), fbits(1.0f / 16), kGameRes[0], kGameRes[1], kGameMip, 1, 0, 0};
    if (m.le.on()) mv::live_apply(ops_of(core_rules(fix), ace::kHistogramCs), hw, 8, f);
    uint32_t aw[12] = {kGameRes[0] * kGameRes[1], fbits(-8.0f), fbits(16.0f), fbits(3.0f), fbits(1.0f), 0, 0, 0};
    if (m.le.on()) mv::live_apply(ops_of(core_rules(fix), ace::kHistogramAverageCs), aw, 12, f);
    m.res[0] = hw[2], m.res[1] = hw[3], m.mip = hw[4], m.pad[0] = hw[6], m.pad[1] = hw[7], m.count = aw[0];
    if (!m.le.on()) m.pad[0] = kGameRes[0], m.pad[1] = kGameRes[1];  // (the game's shader: no twin at the launch size)
    return m;
}
// What the histogram reads with those constants: each thread below the resolution loads texel (x, y) of `mip` once;
// the texels it covers against the region's at that mip, and its flags uv (x / the divisor) against the region's.
struct Seen {
    int dup = 0, missing = 0, past = 0;
    uint64_t read = 0;
    double flagsMax = 0, angle = 0, countErr = 0;
};
Seen seen(const Meter& m) {
    Seen s;
    const uint32_t w = m.le.on() ? m.le.w : kLaunchW, h = m.le.on() ? m.le.h : kLaunchH;
    const uint32_t mw = std::max(1u, kAtlasW >> m.mip), mh = std::max(1u, kLaunchH >> m.mip);
    const uint32_t regW = (2 * w + (1u << m.mip) - 1) >> m.mip, regH = (h + (1u << m.mip) - 1) >> m.mip;
    std::vector<uint8_t> hits(static_cast<size_t>(mw) * mh, 0);
    for (uint32_t y = 0; y < m.gy * 16; ++y)
        for (uint32_t x = 0; x < m.gx * 16; ++x) {
            if (x >= m.res[0] || y >= m.res[1]) continue;
            if (x >= mw || y >= mh) {
                ++s.past;
                continue;
            }
            ++hits[static_cast<size_t>(y) * mw + x];
            ++s.read;
            s.flagsMax = std::max(s.flagsMax, static_cast<double>(x) / m.pad[0]);
        }
    for (uint32_t y = 0; y < mh; ++y)
        for (uint32_t x = 0; x < mw; ++x) {
            const uint8_t n = hits[static_cast<size_t>(y) * mw + x];
            const bool inside = x < regW && y < regH, wholeInside = x + 1 <= (2 * w >> m.mip) && y + 1 <= (h >> m.mip);
            if (n > 1) ++s.dup;
            if (wholeInside && !n) ++s.missing;
            if (!inside && n) ++s.past;
        }
    s.angle = std::ldexp(1.0, static_cast<int>(m.mip) - static_cast<int>(kGameMip)) / std::sqrt(m.fx * m.fy);
    s.countErr = std::fabs(static_cast<double>(m.count) - static_cast<double>(s.read)) / static_cast<double>(s.read);
    return s;
}
void meter_checks() {
    for (const double share : {1.0, 0.6, 0.3}) {
        const Meter m = meter(share, true);
        const Seen s = seen(m);
        const uint32_t w = m.le.on() ? m.le.w : kLaunchW;
        const bool flagsIn = s.flagsMax < m.fx + 1e-9 && std::floor(s.flagsMax * kAtlasW) < 2.0 * w;
        const bool angleIn = s.angle > 0.7071 - 1e-6 && s.angle < 1.4143;
        const bool ok = s.dup == 0 && s.missing == 0 && s.past == 0 && flagsIn && angleIn && s.countErr < 0.015 &&
                        (m.gx - 1) * 16 < m.res[0] && (m.gy - 1) * 16 < m.res[1];
        std::printf(
            "ace_live_exposure gate meter %.0f%%: region %ux%u, k %u: mip %u, resolution %ux%u, groups %ux%u, flags "
            "divisor %ux%u (uv max %.4f of share %.4f), texels read %llu once (dup %d, missing %d, past %d), angle a "
            "texel x%.3f of the launch's, pixelCount %u (off %.2f%%) -> %s\n",
            share * 100, m.le.on() ? m.le.w : kLaunchW, m.le.on() ? m.le.h : kLaunchH, m.k, m.mip, m.res[0], m.res[1],
            m.gx, m.gy, m.pad[0], m.pad[1], s.flagsMax, m.fx, static_cast<unsigned long long>(s.read), s.dup, s.missing,
            s.past, s.angle, m.count, s.countErr * 100, ok ? "PASS" : "CHECK");
        check(ok, "exposure meter: the region covered once at the finer mip, the same angle a texel within a step");
    }
    // Control: the key off at 30%: the game's mip, each texel 1 / share more angle (outside the step).
    const Seen off = seen(meter(0.3, false));
    std::printf("ace_live_exposure gate meter control: key off at 30%%, angle a texel x%.3f -> %s\n", off.angle,
                off.angle > 1.4143 ? "FAIL as it must" : "CHECK");
    check(off.angle > 1.4143, "exposure meter: the control: the game's mip at 30% meters 3.3x the angle a texel");
    // Control: the finer constants with the groups the game's grid cut to the share: the region's texels missed.
    const Seen cut = seen(meter(0.3, true, true));
    std::printf("ace_live_exposure gate meter groups control: the finer mip in the share's groups, missing=%d -> %s\n",
                cut.missing, cut.missing > 0 ? "FAIL as it must" : "CHECK");
    check(cut.missing > 0, "exposure meter: the control: the finer level needs more groups than the share's cut");
    // The view holds no finer level (its first mip at the grid's): k 0; a grid of no level: none.
    uint32_t level = 0;
    const bool noLevel = !mv::live_finer_level(kGx + 2, kGy, 16, 16, kAtlasW, kLaunchH, 12, level);
    const bool kept = mv::live_finer_k(2, 3, 3, 1) == 0 && mv::live_finer_k(2, 3, 2, 2) == 1 &&
                      mv::live_finer_k(2, 3, 0, 3) == 0 && noLevel;
    std::printf(
        "ace_live_exposure gate finer limits: a view from mip 3 k=%u, from mip 2 k=%u, holding mips 0-2 k=%u, "
        "a grid past a level found=%d -> %s\n",
        mv::live_finer_k(2, 3, 3, 1), mv::live_finer_k(2, 3, 2, 2), mv::live_finer_k(2, 3, 0, 3), noLevel ? 0 : 1,
        kept ? "PASS" : "CHECK");
    check(kept, "finer mip: k at most the cbuffer's level in the view, none without a level the grid covers");
}

// The exposure line from two shots, and a probe slot read back by its markers (a stale serial reads nothing).
void line_checks() {
    SqvfrDispatchProbeShot s[2] = {};
    s[0].size = s[1].size = sizeof(SqvfrDispatchProbeShot);
    s[1].probe = 1;
    for (auto& one : s) one.launchW = 1444, one.launchH = 1160, one.liveW = 864, one.liveH = 688, one.finer = 1;
    s[0].got = 1, s[0].groups[0] = 28, s[0].groups[1] = 11;
    const uint32_t hist[8] = {fbits(-8.0f), fbits(0.0625f), 433, 172, 2, 1, 722, 290};
    std::memcpy(s[0].eyes, hist, sizeof(hist));
    s[0].game[2] = 361, s[0].game[3] = 145, s[0].game[4] = 3;
    s[1].got = 1 | 2 | 4 | 8;
    s[1].eyes[0] = 74476, s[1].game[0] = 52345, s[1].before[0] = 1200;
    s[1].eyes[7] = fbits(0.5f), s[1].eyes[8] = fbits(0.95f);
    s[1].after[0] = fbits(0.182f), s[1].after[1] = fbits(2.25f);
    const std::string line = ace::exposure_line(s, 2);
    const bool ok = line.find("resolution 433x172 (game 361x145), mipLevel 2 (game 3)") != std::string::npos &&
                    line.find("pixelCount 74476 (game 52345), skipped 1200 -> metered 73276") != std::string::npos &&
                    line.find("finer k 1 (histogram) 1 (average);") != std::string::npos &&
                    line.find("luminance 0.18200, exposure 2.25000") != std::string::npos;
    std::printf("ace_live_exposure gate line: %s -> %s\n", line.c_str(), ok ? "PASS" : "CHECK");
    check(ok, "exposure line: the rows, the skipped count and the outputs named");
    // The shots as a newer core would hand them (each 64 bytes longer): stepped by shots[0].size, the same line; the
    // second's k changed: named as differing. Control: stepped by the struct's size, the second shot is lost.
    std::vector<uint8_t> wide(2 * (sizeof(SqvfrDispatchProbeShot) + 64), 0);
    for (int i = 0; i < 2; ++i) {
        SqvfrDispatchProbeShot c = s[i];
        c.size = sizeof(SqvfrDispatchProbeShot) + 64;
        std::memcpy(wide.data() + i * c.size, &c, sizeof(c));
    }
    const auto* w = reinterpret_cast<const SqvfrDispatchProbeShot*>(wide.data());
    const bool stepped = ace::exposure_line(w, 2) == line;
    s[1].finer = 0;
    const bool differ = ace::exposure_line(s, 2).find("finer k 1 (histogram) 0 (average) DIFFER") != std::string::npos;
    std::printf(
        "ace_live_exposure gate line stride: 64 bytes longer shots, the same line=%d; k differing named=%d -> %s\n",
        stepped ? 1 : 0, differ ? 1 : 0, stepped && differ ? "PASS" : "CHECK");
    check(stepped && differ, "exposure line: shots stepped by their size; differing k named");
    const bool lost = w[1].probe != 1;  // (the struct's stride lands inside the first shot's tail)
    std::printf(
        "ace_live_exposure gate line stride control: stepped by sizeof, the second shot's probe read=%u -> %s\n",
        w[1].probe, lost ? "FAIL as it must" : "CHECK");
    check(lost, "exposure line: the control: the struct's own stride misreads a newer core's shots");
    uint32_t slot[64] = {};
    for (uint32_t i = 0; i < 16; ++i) slot[i] = 100 + i;
    slot[mv::kProbeBeforeAt / 4] = 7;
    slot[mv::kProbeAfterAt[0] / 4] = 8, slot[mv::kProbeAfterAt[1] / 4] = 9;
    slot[mv::kProbeMarkBefore / 4] = 5, slot[mv::kProbeMarkAfter / 4] = 4;  // (the after marker an older round's)
    mv::DispatchProbeShot shot;
    mv::probe_unpack(slot, 5, mv::kProbeGotRows | mv::kProbeGotBefore | mv::kProbeGotAfter0, shot);
    const bool unpacked = shot.got == (mv::kProbeGotRows | mv::kProbeGotBefore) && shot.game[3] == 103 &&
                          shot.before[0] == 7 && shot.after[0][0] == 0;
    std::printf("ace_live_exposure gate probe slot: got %u (rows, before; the after stale), before %u -> %s\n",
                shot.got, shot.before[0], unpacked ? "PASS" : "CHECK");
    check(unpacked, "probe slot: only what this round's markers say was written is taken");
}

// ---- WARP: the GPU patch ----
// The patch shader as it was before the finer ops (engine/multiview/live_consts.cpp at 6f5c4201): the control.
constexpr char kPatchBefore[] = R"(
cbuffer Src : register(b0) { uint4 src[4096]; };
cbuffer P : register(b1) { float fx; float fy; float rx; float ry; uint rows; uint nOps; uint2 pad; uint4 ops[12]; };
RWByteAddressBuffer dst : register(u0);
uint value(uint b, float f, uint type) {
    if (type == 0) return asuint(asfloat(b) * f);
    if (type == 3) return asuint(floor(asfloat(b) * f + 0.5));
    if (type == 1) return asuint(int(floor(float(asint(b)) * f + 0.5)));
    return uint(floor(float(b) * f + 0.5));
}
uint pick(uint4 v, uint c) { return c == 0 ? v.x : c == 1 ? v.y : c == 2 ? v.z : v.w; }
uint add(uint b, float c, uint s) {
    precise float p = c * asfloat(s);
    precise float r = asfloat(b) + p;
    return asuint(r);
}
uint source(uint b, uint op, uint2 o, uint j) {
    const uint4 s = src[o.y & 0xfff];
    const uint sc = (o.y >> 14) & 7;
    const uint v = pick(s, sc == 4 ? j : sc);
    if (op == 9) return v;
    const float f = op == 7 ? fx : fy, r = op == 7 ? rx : ry;
    const uint k = (o.y >> 12) & 3;
    const float c = k == 0 ? f - 1.0 : k == 1 ? 1.0 - f : k == 2 ? 1.0 - r : r - 1.0;
    return add(b, c, v);
}
[numthreads(64, 1, 1)] void main(uint i : SV_DispatchThreadID) {
    if (i >= rows) return;
    uint4 v = src[i];
    for (uint k = 0; k < nOps; ++k) {
        const uint4 q = ops[k >> 1];
        const uint2 o = (k & 1) ? q.zw : q.xy;
        const uint op = (o.x >> 16) & 255, type = o.x >> 24, comps = (o.x >> 12) & 15;
        if ((o.x & 0xfff) != i || op == 0 || op == 6 || op > 9) continue;
        if (op >= 7) {
            if (comps & 1) v.x = source(v.x, op, o, 0);
            if (comps & 2) v.y = source(v.y, op, o, 1);
            if (comps & 4) v.z = source(v.z, op, o, 2);
            if (comps & 8) v.w = source(v.w, op, o, 3);
            continue;
        }
        const float f = op == 1 ? fx : op == 2 ? fy : op == 3 ? rx : op == 4 ? ry : fx * fy;
        if (comps & 1) v.x = value(v.x, f, type);
        if (comps & 2) v.y = value(v.y, f, type);
        if (comps & 4) v.z = value(v.z, f, type);
        if (comps & 8) v.w = value(v.w, f, type);
    }
    dst.Store4(i * 16, v);
})";
struct Warp {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12RootSignature> root;
    uint64_t value = 0;
    bool make() {
        ComPtr<IDXGIFactory4> f;
        ComPtr<IDXGIAdapter> a;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&a))) ||
            FAILED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return false;
        const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) ||
            FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                             IID_PPV_ARGS(&list))) ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            return false;
        list->Close();
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[0].Descriptor = {0, 0};
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {1, 0, 8 + 2 * mv::kLiveMaxOps};
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 0};
        const D3D12_ROOT_SIGNATURE_DESC rd{3, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob, err;
        return SUCCEEDED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)) &&
               SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                     IID_PPV_ARGS(&root)));
    }
    ComPtr<ID3D12PipelineState> pso(const char* src, size_t n) {
        ComPtr<ID3DBlob> code, err;
        ComPtr<ID3D12PipelineState> p;
        if (FAILED(D3DCompile(src, n, "patch", nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &err))) return p;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&p));
        return p;
    }
    ComPtr<ID3D12Resource> buffer(D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                                  D3D12_RESOURCE_STATES st) {
        const D3D12_HEAP_PROPERTIES hp{heap};
        const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0,    bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                     D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  flags};
        ComPtr<ID3D12Resource> r;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    }
    // The patch of `words` (rows of four) under `ops` and `f`, as live_copy records it.
    std::vector<uint32_t> run(ID3D12PipelineState* p, const std::vector<uint32_t>& words,
                              const std::vector<mv::LiveOp>& ops, const mv::LiveFactors& f) {
        const uint32_t rows = static_cast<uint32_t>(words.size() / 4);
        ComPtr<ID3D12Resource> up = buffer(D3D12_HEAP_TYPE_UPLOAD, 65536, D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_GENERIC_READ),
                               dst = buffer(D3D12_HEAP_TYPE_DEFAULT, rows * 16,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
                               rb = buffer(D3D12_HEAP_TYPE_READBACK, rows * 16, D3D12_RESOURCE_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_COPY_DEST);
        void* m = nullptr;
        up->Map(0, nullptr, &m);
        std::memset(m, 0, 65536);
        std::memcpy(m, words.data(), words.size() * 4);
        up->Unmap(0, nullptr);
        uint32_t c[8 + 2 * mv::kLiveMaxOps] = {};
        std::memcpy(c + 0, &f.fx, 4);
        std::memcpy(c + 1, &f.fy, 4);
        std::memcpy(c + 2, &f.rx, 4);
        std::memcpy(c + 3, &f.ry, 4);
        c[4] = rows;
        c[5] = static_cast<uint32_t>(ops.size());
        c[6] = f.fine;
        for (size_t i = 0; i < ops.size(); ++i) c[8 + 2 * i] = ops[i].packed(), c[9 + 2 * i] = ops[i].packedSource();
        alloc->Reset();
        list->Reset(alloc.Get(), p);
        list->SetComputeRootSignature(root.Get());
        list->SetComputeRootConstantBufferView(0, up->GetGPUVirtualAddress());
        list->SetComputeRoot32BitConstants(1, 8 + 2 * mv::kLiveMaxOps, c, 0);
        list->SetComputeRootUnorderedAccessView(2, dst->GetGPUVirtualAddress());
        list->Dispatch((rows + 63) / 64, 1, 1);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {dst.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &b);
        list->CopyResource(rb.Get(), dst.Get());
        list->Close();
        ID3D12CommandList* l[] = {list.Get()};
        queue->ExecuteCommandLists(1, l);
        queue->Signal(fence.Get(), ++value);
        while (fence->GetCompletedValue() < value) Sleep(1);
        std::vector<uint32_t> out(words.size());
        rb->Map(0, nullptr, &m);
        std::memcpy(out.data(), m, out.size() * 4);
        rb->Unmap(0, nullptr);
        return out;
    }
};
void warp_checks() {
    Warp w;
    if (!w.make()) {
        std::printf("ace_live_exposure gate warp: no WARP device -> CHECK (not run)\n");
        check(false, "patch on WARP: a device");
        return;
    }
    ComPtr<ID3D12PipelineState> now = w.pso(mv::kLivePatchShader, sizeof(mv::kLivePatchShader) - 1),
                                before = w.pso(kPatchBefore, sizeof(kPatchBefore) - 1);
    if (!now || !before) {
        std::printf("ace_live_exposure gate warp: a patch shader didn't compile -> CHECK\n");
        check(false, "patch on WARP: both shaders made");
        return;
    }
    // Rows of floats, whole numbers where an op reads one (words 0, 1, 8), and the histogram's and histogramAverage's
    // rows (5-7: a pixel count, a resolution, a mip): no denormal or out-of-range value, which a GPU and a CPU treat
    // differently.
    std::vector<uint32_t> words(32);
    for (uint32_t i = 0; i < 32; ++i) words[i] = fbits(1.5f + 0.37f * static_cast<float>(i));
    words[0] = 100, words[1] = 107, words[8] = 156;
    const uint32_t rows57[12] = {fbits(0.25f), fbits(2.5f), 0, 0, 52345, fbits(1.0f), 361, 145, 3, 1, 361, 145};
    std::memcpy(&words[20], rows57, sizeof(rows57));
    std::vector<mv::LiveOp> old;
    auto op = [](uint32_t row, uint32_t comps, uint8_t o, uint8_t type, uint32_t src = 0, uint8_t comp = 4,
                 uint8_t coef = 0) {
        mv::LiveOp x;
        x.row = row, x.components = comps, x.op = o, x.type = type, x.srcRow = src, x.srcComp = comp, x.coef = coef;
        return x;
    };
    old.push_back(op(0, 1, mv::kLiveScaleX, mv::kLiveUint));
    old.push_back(op(0, 2, mv::kLiveScaleY, mv::kLiveInt));
    old.push_back(op(1, 3, mv::kLiveInvX, mv::kLiveFloat));
    old.push_back(op(1, 12, mv::kLiveInvY, mv::kLiveFloatPixels));
    old.push_back(op(2, 1, mv::kLiveScaleArea, mv::kLiveUint));
    old.push_back(op(3, 15, mv::kLiveAddX, mv::kLiveFloat, 4, 4, 0));
    old.push_back(op(4, 15, mv::kLiveAddY, mv::kLiveFloat, 5, 1, 3));
    old.push_back(op(5, 12, mv::kLiveCopy, mv::kLiveUint, 6));
    old.push_back(op(6, 15, mv::kLiveKeep, mv::kLiveFloat));
    int differBefore = 0, differCpu = 0, controlDiffer = 0;
    for (const double share : {0.6, 0.45, 0.3}) {
        mv::LiveFactors f =
            mv::live_factors(1444, 1160, static_cast<uint32_t>(1444 * share), static_cast<uint32_t>(1160 * share));
        const std::vector<uint32_t> a = w.run(before.Get(), words, old, f), b = w.run(now.Get(), words, old, f);
        for (size_t i = 0; i < a.size(); ++i) differBefore += a[i] != b[i] ? 1 : 0;
        // The finer ops at k 0-3 (and the old ones among them) against the CPU reference.
        for (uint32_t k = 0; k <= 3; ++k) {
            std::vector<mv::LiveOp> fine = old;
            fine.push_back(op(7, 4, mv::kLiveFinerX, mv::kLiveUint));
            fine.push_back(op(7, 8, mv::kLiveFinerY, mv::kLiveUint));
            fine.push_back(op(7, 1, mv::kLiveMipFiner, mv::kLiveUint));
            fine.push_back(op(6, 1, mv::kLiveFinerArea, mv::kLiveUint));
            fine.push_back(op(5, 12, mv::kLiveFiner, mv::kLiveUint));  // (after the COPY on 5.zw above)
            fine.push_back(op(2, 4, mv::kLiveFinerX, mv::kLiveFloat));
            f.fine = k;
            words[28] = k ? 1 : 7;  // (row 7.x, a mip of 1: k past it stops at 0)
            const std::vector<uint32_t> g = w.run(now.Get(), words, fine, f);
            std::vector<uint32_t> cpu = words;
            mv::live_apply(fine, cpu.data(), static_cast<uint32_t>(cpu.size()), f);
            for (size_t i = 0; i < g.size(); ++i) differCpu += g[i] != cpu[i] ? 1 : 0;
            if (k) {
                mv::LiveFactors none = f;
                none.fine = 0;
                std::vector<uint32_t> ref = words;
                mv::live_apply(fine, ref.data(), static_cast<uint32_t>(ref.size()), none);
                for (size_t i = 0; i < g.size(); ++i) controlDiffer += g[i] != ref[i] ? 1 : 0;
            }
            f.fine = 0;
        }
    }
    const bool ok = differBefore == 0 && differCpu == 0;
    std::printf(
        "ace_live_exposure gate warp patch: no finer op, words differing from the patch before=%d; finer ops at k "
        "0-3 against the CPU reference differing=%d (3 shares) -> %s\n",
        differBefore, differCpu, ok ? "PASS" : "CHECK");
    check(ok, "patch on WARP: byte for byte as before without the finer ops, the finer ops as the CPU reference");
    std::printf("ace_live_exposure gate warp patch control: the reference with k 0, words differing=%d -> %s\n",
                controlDiffer, controlDiffer ? "FAIL as it must" : "CHECK");
    check(controlDiffer > 0, "patch on WARP: the control: k changes what the finer ops write");
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    rule_checks();
    meter_checks();
    line_checks();
    warp_checks();
    return test_result();
}
