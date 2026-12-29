// Live eyes' constants (SqvfrD3D12MultiView::set_live_constants): the game's shaders read launch-size values from their
// constant buffers; drawn into a smaller region, the eyes' passes need the live ones. The mod hands rules (a shader by
// its bytecode's FNV-1a hash, a cbuffer register, a row, components, an operation); the core gives the eyes' draws and
// dispatches a patched copy of ours and leaves the focus views the values as the game wrote them. Pure logic (no D3D12
// calls): the rules' check, a pipeline's plan against its root signature, the operations (the GPU patch's reference).
// (recon: ace/four-views-live-periphery)
#pragma once

#include <d3d12.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "d3d12_multiview_logic.h"

namespace simqvfr::mv12 {

// (as SQVFR_LIVE_* in mod_api.h)
inline constexpr uint32_t kLiveStageVs = 1, kLiveStagePs = 2, kLiveStageCs = 4;
enum LiveOpKind : uint8_t {
    kLiveKeep = 0,       // reviewed: nothing to change (the pass is known)
    kLiveScaleX = 1,     // v x fx (a width, an x offset of e x the launch width)
    kLiveScaleY = 2,     // v x fy
    kLiveInvX = 3,       // v / fx (a reciprocal width)
    kLiveInvY = 4,       // v / fy
    kLiveScaleArea = 5,  // v x fx x fy (a pixel count)
    kLiveHold = 6,       // the launch size holds while this shader runs (a known blocker)
    // A matrix remapped for the region: v += c x (a source row's value as the game wrote it), c from the x share
    // (AddX) or the y share (AddY); the source a component of its own (srcComp 0-3) or the same one (kLiveSameComp).
    kLiveAddX = 7,
    kLiveAddY = 8,
    kLiveCopy = 9,  // v = the source row's value as the game wrote it (bits)
    // A shader edit, not a value: the eyes' dispatch runs our twin in which the float divisors the shader makes from
    // (row, components) read (srcRow, the same components) instead (the twin made once, used only while live).
    kLiveDivisor = 10,
    kLiveWholeGroups = 11,  // a dispatch that isn't by pixel (by particle, by item): its groups as the game gave them
    // A pass that meters a picture at a mip level by thread id: while live the eyes read k levels finer (k: the list's
    // live_finer_k, set at the MIP_FINER pass's dispatch), so a texel covers the angle it did at the launch size.
    kLiveMipFiner = 12,   // (a uint) v - k (never below 0); srcRow: the SRV register t<srcRow> the level is read from
    kLiveFinerX = 13,     // v x fx x 2^k (a resolution at that level)
    kLiveFinerY = 14,     // v x fy x 2^k
    kLiveFinerArea = 15,  // v x fx x fy x 4^k (a pixel count at that level)
    kLiveFiner = 16,      // v x 2^k (a divisor a COPY before it made)
    kLiveOps = 17,
};
// The coefficient of an add: f - 1, 1 - f, 1 - 1/f, 1/f - 1 (f the axis's share).
enum LiveCoef : uint8_t { kLiveCoefFm1 = 0, kLiveCoef1mF = 1, kLiveCoef1mInv = 2, kLiveCoefInvM1 = 3, kLiveCoefs = 4 };
inline constexpr uint8_t kLiveSameComp = 4;
// A float, an int, a uint (rounded to the nearest), a float holding whole pixels (rounded to the nearest whole).
inline constexpr uint8_t kLiveFloat = 0, kLiveInt = 1, kLiveUint = 2, kLiveFloatPixels = 3;
// A cbuffer's rows at most (64 KB, D3D12's limit for a CBV), and the operations one patch carries (the GPU patch's
// root constants).
inline constexpr uint32_t kLiveMaxRows = 4096;
inline constexpr uint32_t kLiveMaxOps = 24;

struct LiveRule {
    uint32_t stage = 0;
    uint64_t shader = 0;  // 0: every shader of `stage` that binds (space, reg)
    uint32_t space = 0, reg = 0;
    uint32_t rows = 0;
    uint32_t row = 0, components = 0;
    uint8_t op = kLiveKeep, type = kLiveFloat;
    // (kLiveAddX/Y, kLiveCopy, kLiveDivisor) the source row, its component (0-3, kLiveSameComp), the add's coefficient
    uint32_t srcRow = 0;
    uint8_t srcComp = kLiveSameComp, coef = kLiveCoefFm1;
};
inline bool live_op_reads_row(uint8_t op) {
    return op == kLiveAddX || op == kLiveAddY || op == kLiveCopy;
}
// Why a rule can't be taken (null: it can).
inline const char* live_rule_bad(const LiveRule& r) {
    if (!(r.stage & (kLiveStageVs | kLiveStagePs | kLiveStageCs)) || (r.stage & ~7u))
        return "no stage (VS 1, PS 2, CS 4)";
    if ((r.stage & kLiveStageCs) && (r.stage & (kLiveStageVs | kLiveStagePs))) return "CS with VS or PS in one rule";
    if (r.op >= kLiveOps) return "an unknown operation";
    if (r.type > kLiveFloatPixels) return "an unknown value type";
    if (!r.rows || r.rows > kLiveMaxRows) return "rows 0 or past 4096";
    if (r.op != kLiveKeep && r.op != kLiveHold && r.op != kLiveWholeGroups &&
        (r.row >= r.rows || !(r.components & 15) || (r.components & ~15u)))
        return "a row past the cbuffer, or no components (bits 0-3)";
    if ((live_op_reads_row(r.op) || r.op == kLiveDivisor) && (r.srcRow >= r.rows || r.srcComp > kLiveSameComp))
        return "a source row past the cbuffer, or a source component past 4";
    if ((r.op == kLiveAddX || r.op == kLiveAddY) && (r.coef >= kLiveCoefs || r.type != kLiveFloat))
        return "an add's coefficient past 3, or its value not a float";
    if (r.op == kLiveDivisor && r.srcComp != kLiveSameComp) return "a divisor's source is its own components";
    if (r.op == kLiveMipFiner && (r.type != kLiveUint || r.srcRow >= 128))
        return "a finer mip's level not a uint, or its SRV register past t127";
    return nullptr;
}

// FNV-1a 64 of a shader's bytecode: the hash the core's logs print for a pipeline's shaders.
inline uint64_t live_hash(const void* code, size_t size) {
    uint64_t h = 14695981039346656037ull;
    const auto* p = static_cast<const uint8_t*>(code);
    for (size_t i = 0; p && i < size; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// The CBV bindings a shader declares (PSV0's resource bindings, PSVResourceType::CBV), each space << 16 | register.
// False: not known (no PSV0, a DXBC container, one cut short).
inline bool psv_cbvs(const void* code, size_t size, std::vector<uint32_t>& out) {
    out.clear();
    const auto* p = static_cast<const uint8_t*>(code);
    uint32_t parts = 0, total = 0;
    if (!p || size < 32 || std::memcmp(p, "DXBC", 4) != 0 || !read_u32(p, size, 24, total) || total > size ||
        !read_u32(p, size, 28, parts) || parts > 64)
        return false;
    for (uint32_t i = 0; i < parts; ++i) {
        uint32_t at = 0, length = 0;
        if (!read_u32(p, size, 32 + 4 * static_cast<size_t>(i), at) ||
            !read_u32(p, size, static_cast<size_t>(at) + 4, length))
            return false;
        if (std::memcmp(p + at, "PSV0", 4) != 0) continue;
        const size_t base = static_cast<size_t>(at) + 8;
        if (length > size - base) return false;
        const uint8_t* part = p + base;
        uint32_t infoSize = 0, count = 0, entry = 0;
        if (!read_u32(part, length, 0, infoSize) || !read_u32(part, length, 4 + static_cast<size_t>(infoSize), count))
            return false;
        if (!count) return true;
        const size_t first = 8 + static_cast<size_t>(infoSize) + 4;
        if (!read_u32(part, length, first - 4, entry) || entry < 16) return false;
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t type = 0, space = 0, lower = 0, upper = 0;  // (PSVResourceBindInfo0: type, space, bounds)
            const size_t e = first + static_cast<size_t>(k) * entry;
            if (!read_u32(part, length, e, type) || !read_u32(part, length, e + 4, space) ||
                !read_u32(part, length, e + 8, lower) || !read_u32(part, length, e + 12, upper))
                return false;
            if (type != 2) continue;  // PSVResourceType::CBV
            for (uint32_t r = lower; r <= upper && r - lower < 64; ++r) out.push_back(space << 16 | (r & 0xffff));
        }
        return true;
    }
    return false;
}

// A pipeline's shader as the plan sees it.
struct LiveShader {
    uint64_t hash = 0;
    uint32_t stage = 0;  // kLiveStage*
    std::vector<uint32_t> cbvs;
    bool cbvsKnown = false;
    // (kept when a rule names a cbuffer it binds) its bytecode: the size its reflection declares, read when needed
    std::shared_ptr<const std::vector<uint8_t>> code;
};

// One patched operation, packed for the GPU in two words: row (bits 0-11), components (12-15), operation (16-23), type
// (24-31); the source row (0-11), the coefficient (12-13), the source component (14-16).
struct LiveOp {
    uint32_t row = 0, components = 0;
    uint8_t op = kLiveKeep, type = kLiveFloat;
    uint32_t srcRow = 0;
    uint8_t srcComp = kLiveSameComp, coef = kLiveCoefFm1;
    uint32_t packed() const {
        return (row & 0xfff) | (components & 15) << 12 | uint32_t{op} << 16 | uint32_t{type} << 24;
    }
    uint32_t packedSource() const {
        return (srcRow & 0xfff) | uint32_t{coef & 3u} << 12 | uint32_t{srcComp & 7u} << 14;
    }
};
// A root parameter the plan patches: a root CBV (its copy patched on the GPU) or root constants (patched as set).
inline constexpr uint8_t kLiveParamCbv = 1, kLiveParamConsts = 2;
struct LiveParam {
    uint32_t index = 0;
    uint8_t kind = 0;
    uint32_t space = 0, reg = 0;
    uint32_t rows = 0;  // (root CBV) what is copied
    std::vector<LiveOp> ops;
};
// A pipeline's plan: the parameters to patch for its eyes, whether any rule named it (a known pass), and a hold.
struct LivePlan {
    std::vector<LiveParam> params;
    bool known = false;
    bool hold = false;
    std::string why;      // the hold's reason
    uint64_t shader = 0;  // the shader the hold or the match names
    // (kLiveDivisor) the edits the eyes' twin of the shader carries: each (row, components) divisor read from srcRow
    std::vector<LiveOp> edits;
    bool wholeGroups = false;  // (kLiveWholeGroups) its dispatches aren't cut to the region
    // (kLiveMipFiner) the pass meters at a level its grid covers: its dispatch sets the list's k (and its groups);
    // finerSrv: the SRV register (the cbuffer's space) whose view the level is read from
    bool finer = false;
    uint32_t finerSrv = 0, finerSpace = 0;
    bool finerOps = false;  // (kLiveFinerX..kLiveFiner) its values take the list's k
};
// The k for a pass with FINER ops on a list where no metering pass (MIP_FINER) ran: the k the metering pass last used
// at the same region (`lastPack` its live_pack, 0 none), else 0. `same` says whether the region matched.
inline uint32_t live_finer_fallback(uint64_t pack, uint64_t lastPack, uint32_t lastK, bool& same) {
    same = lastPack && pack == lastPack;
    return same ? lastK : 0;
}

// The plan: each shader's own rules (its hash and stage) for the cbuffers they name, and the wildcard rules (hash 0) of
// its stage for every other cbuffer it binds (a shader with rules of its own for one cbuffer still reads the wildcard's
// rows of another it binds); each rule's cbuffer found among the root signature's root CBVs (rows copied: the largest a
// rule gives) or root constants (rows: 32-bit values in fours). A cbuffer reached otherwise (a descriptor table, or not
// in the root signature) holds the launch size: its eyes would read launch-size values.
inline LivePlan live_plan(const std::vector<LiveRule>& rules, const LiveShader* shaders, size_t n,
                          const RootShape* root) {
    LivePlan plan;
    std::vector<const LiveRule*> picked;
    for (size_t s = 0; s < n; ++s) {
        const LiveShader& sh = shaders[s];
        if (!sh.stage) continue;
        std::vector<uint32_t> own;  // (the cbuffers its own rules name: space << 16 | register)
        for (const LiveRule& r : rules)
            if (r.shader && r.shader == sh.hash && (r.stage & sh.stage)) {
                picked.push_back(&r);
                own.push_back(r.space << 16 | (r.reg & 0xffff));
            }
        if (!own.empty() && !plan.shader) plan.shader = sh.hash;
        for (const LiveRule& r : rules) {
            const uint32_t cb = r.space << 16 | (r.reg & 0xffff);
            if (!r.shader && (r.stage & sh.stage) && sh.cbvsKnown &&
                std::find(own.begin(), own.end(), cb) == own.end() &&
                std::find(sh.cbvs.begin(), sh.cbvs.end(), cb) != sh.cbvs.end()) {
                picked.push_back(&r);
                if (!plan.shader) plan.shader = sh.hash;
            }
        }
    }
    plan.known = !picked.empty();
    for (const LiveRule* r : picked) {
        if (r->op == kLiveHold) {
            plan.hold = true;
            plan.why = "its rule holds the launch size";
            continue;
        }
        if (r->op == kLiveKeep) continue;
        if (r->op == kLiveWholeGroups) {
            plan.wholeGroups = true;
            continue;
        }
        if (r->op == kLiveMipFiner) {
            plan.finer = true;
            plan.finerSrv = r->srcRow;
            plan.finerSpace = r->space;
        }
        if (r->op >= kLiveFinerX && r->op <= kLiveFiner) plan.finerOps = true;
        if (r->op == kLiveDivisor) {
            plan.edits.push_back({r->row, r->components, r->op, r->type, r->srcRow, r->srcComp, r->coef});
            continue;
        }
        int found = -1, matches = 0;
        for (size_t i = 0; root && i < root->params.size(); ++i) {
            const TableShape& t = root->params[i];
            const bool cbv = t.rootCbv && t.cbvReg == r->reg && t.cbvSpace == r->space;
            const bool consts =
                t.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && t.reg == r->reg && t.space == r->space;
            if (cbv || consts) found = static_cast<int>(i), ++matches;
        }
        if (matches != 1) {
            plan.hold = true;
            char line[160];
            std::snprintf(line, sizeof(line), "its cbuffer b%u space%u is %s", r->reg, r->space,
                          !root     ? "in a root signature not seen made"
                          : matches ? "named by more than one root parameter"
                                    : "reached through a descriptor table (or not in its root signature): not patched");
            plan.why = line;
            continue;
        }
        const TableShape& t = root->params[static_cast<size_t>(found)];
        const bool consts = !t.rootCbv;
        if (consts && (r->row * 4 >= t.constants || (live_op_reads_row(r->op) && r->srcRow * 4 >= t.constants))) {
            plan.hold = true;
            plan.why = "a rule's row is past its root constants";
            continue;
        }
        LiveParam* p = nullptr;
        for (LiveParam& q : plan.params)
            if (q.index == static_cast<uint32_t>(found)) p = &q;
        if (!p) {
            plan.params.push_back({});
            p = &plan.params.back();
            p->index = static_cast<uint32_t>(found);
            p->kind = consts ? kLiveParamConsts : kLiveParamCbv;
            p->space = r->space;
            p->reg = r->reg;
        }
        p->rows = std::max(p->rows, consts ? (t.constants + 3) / 4 : r->rows);
        if (p->ops.size() >= kLiveMaxOps) {
            plan.hold = true;
            plan.why = "more than 24 patched rows in one cbuffer";
            continue;
        }
        p->ops.push_back({r->row, r->components, r->op, r->type, r->srcRow, r->srcComp, r->coef});
    }
    return plan;
}

// The share each way as floats and their reciprocals (one multiply each, on the CPU and the GPU alike: the same bits).
struct LiveFactors {
    float fx = 1, fy = 1, rx = 1, ry = 1;
    uint32_t fine = 0;  // (the FINER ops) the levels finer the list's metering pass reads at: k
};
inline LiveFactors live_factors(uint32_t launchW, uint32_t launchH, uint32_t w, uint32_t h) {
    LiveFactors f;
    if (!launchW || !launchH || !w || !h) return f;
    f.fx = static_cast<float>(static_cast<double>(w) / launchW);
    f.fy = static_cast<float>(static_cast<double>(h) / launchH);
    f.rx = static_cast<float>(static_cast<double>(launchW) / w);
    f.ry = static_cast<float>(static_cast<double>(launchH) / h);
    return f;
}
// One 32-bit value under an operation (the GPU patch does the same: kLivePatchShader).
inline uint32_t live_apply_value(uint32_t bits, uint8_t op, uint8_t type, const LiveFactors& f) {
    float k = 1;
    switch (op) {
        case kLiveScaleX:
            k = f.fx;
            break;
        case kLiveScaleY:
            k = f.fy;
            break;
        case kLiveInvX:
            k = f.rx;
            break;
        case kLiveInvY:
            k = f.ry;
            break;
        case kLiveScaleArea:
            k = f.fx * f.fy;
            break;
        case kLiveFinerX:
            k = f.fx * static_cast<float>(1u << f.fine);
            break;
        case kLiveFinerY:
            k = f.fy * static_cast<float>(1u << f.fine);
            break;
        case kLiveFinerArea:
            k = f.fx * f.fy * static_cast<float>(1u << (2 * f.fine));
            break;
        case kLiveFiner:
            k = static_cast<float>(1u << f.fine);
            break;
        case kLiveMipFiner:
            return bits - std::min(bits, f.fine);  // (a uint level; the type's check says so)
        default:
            return bits;
    }
    if (type == kLiveFloat || type == kLiveFloatPixels) {
        float v;
        std::memcpy(&v, &bits, 4);
        v = v * k;
        if (type == kLiveFloatPixels) v = std::floor(v + 0.5f);
        std::memcpy(&bits, &v, 4);
        return bits;
    }
    if (type == kLiveInt) {
        int32_t i;
        std::memcpy(&i, &bits, 4);
        i = static_cast<int32_t>(std::floor(static_cast<float>(i) * k + 0.5f));  // (the shader's floor(x + 0.5))
        std::memcpy(&bits, &i, 4);
        return bits;
    }
    return static_cast<uint32_t>(std::floor(static_cast<float>(bits) * k + 0.5f));
}
// An add's coefficient (as the GPU patch makes it: one subtraction of the floats both sides share).
inline float live_coef(uint8_t coef, float f, float r) {
    switch (coef) {
        case kLiveCoefFm1:
            return f - 1.0f;
        case kLiveCoef1mF:
            return 1.0f - f;
        case kLiveCoef1mInv:
            return 1.0f - r;
        default:
            return r - 1.0f;
    }
}
// One value under an add or a copy: `src` the source's bits as the game wrote them.
inline uint32_t live_apply_source(uint32_t bits, uint32_t src, const LiveOp& o, const LiveFactors& f) {
    if (o.op == kLiveCopy) return src;
    const bool x = o.op == kLiveAddX;
    const float c = live_coef(o.coef, x ? f.fx : f.fy, x ? f.rx : f.ry);
    float v, s;
    std::memcpy(&v, &bits, 4);
    std::memcpy(&s, &src, 4);
    const float p = c * s;  // (no fused multiply-add: the GPU patch's `precise` keeps the same two roundings)
    v = v + p;
    std::memcpy(&bits, &v, 4);
    return bits;
}
// The ops over a block of 32-bit values (rows of four), as the GPU patch writes its copy: in their order, a source read
// as the game wrote it (never as an op before changed it).
inline void live_apply(const std::vector<LiveOp>& ops, uint32_t* words, uint32_t count, const LiveFactors& f) {
    const std::vector<uint32_t> game(words, words + count);
    for (const LiveOp& o : ops)
        for (uint32_t c = 0; c < 4; ++c) {
            if (!(o.components >> c & 1) || o.row * 4 + c >= count) continue;
            uint32_t& w = words[o.row * 4 + c];
            if (!live_op_reads_row(o.op)) {
                w = live_apply_value(w, o.op, o.type, f);
                continue;
            }
            const uint32_t at = o.srcRow * 4 + (o.srcComp == kLiveSameComp ? c : o.srcComp);
            if (at < count) w = live_apply_source(w, game[at], o, f);
        }
}

// A by-pixel dispatch of the eyes cut to the region. Its grid (groups x threads, one pixel a thread) is matched to a
// texture made from the targets: one eye or both side by side (x), at the launch size or 1/2, 1/4, 1/8 of it, covered
// once (at most one group past its edge); then as few groups as cover the region's part of that texture. A grid that
// matches none (or threads not known: 0): each axis's groups times the region's share, rounded up. z as it is; one
// group never becomes none.
// `how` (optional): the texture the grid matched, n eyes x 1/k (n << 8 | k); 0: none (cut by the share); UINT32_MAX:
// the axis not cut (one group, or the region at the launch size).
inline uint32_t live_groups(uint32_t groups, uint32_t threads, uint32_t launchEye, uint32_t liveEye, bool xAxis,
                            uint32_t* how = nullptr) {
    if (how) *how = UINT32_MAX;
    if (groups <= 1 || !launchEye || !liveEye || liveEye >= launchEye) return groups;
    if (how) *how = 0;
    if (threads) {
        const uint64_t cover = uint64_t{groups} * threads;
        for (uint32_t n = xAxis ? 2 : 1; n >= 1; --n)
            for (uint32_t k = 1; k <= 8; k *= 2) {
                const uint64_t e = (uint64_t{launchEye} * n + k - 1) / k;
                if (cover < e || cover >= e + threads) continue;
                const uint64_t live = (uint64_t{liveEye} * n + k - 1) / k;
                if (how) *how = n << 8 | k;
                return static_cast<uint32_t>(std::clamp<uint64_t>((live + threads - 1) / threads, 1, groups));
            }
    }
    const double share = static_cast<double>(liveEye) / launchEye;
    const double cut = std::ceil(static_cast<double>(groups) * share - 1e-6);
    return static_cast<uint32_t>(std::clamp(cut, 1.0, static_cast<double>(groups)));
}

// The GPU patch (live_copy): the game's cbuffer rows copied with the ops applied, as live_apply does them (pad.x of P:
// the FINER ops' k).
inline constexpr char kLivePatchShader[] = R"(
cbuffer Src : register(b0) { uint4 src[4096]; };
cbuffer P : register(b1) { float fx; float fy; float rx; float ry; uint rows; uint nOps; uint fine; uint pad; uint4 ops[12]; };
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
        if ((o.x & 0xfff) != i || op == 0 || op == 6 || op == 10 || op == 11 || op > 16) continue;
        if (op == 12) {
            if (comps & 1) v.x -= min(fine, v.x);
            if (comps & 2) v.y -= min(fine, v.y);
            if (comps & 4) v.z -= min(fine, v.z);
            if (comps & 8) v.w -= min(fine, v.w);
            continue;
        }
        if (op >= 7 && op <= 9) {
            if (comps & 1) v.x = source(v.x, op, o, 0);
            if (comps & 2) v.y = source(v.y, op, o, 1);
            if (comps & 4) v.z = source(v.z, op, o, 2);
            if (comps & 8) v.w = source(v.w, op, o, 3);
            continue;
        }
        const float s = float(1u << fine);
        const float f = op == 1 ? fx : op == 2 ? fy : op == 3 ? rx : op == 4 ? ry : op == 5 ? fx * fy
                      : op == 13 ? fx * s : op == 14 ? fy * s : op == 15 ? fx * fy * (s * s) : s;
        if (comps & 1) v.x = value(v.x, f, type);
        if (comps & 2) v.y = value(v.y, f, type);
        if (comps & 4) v.z = value(v.z, f, type);
        if (comps & 8) v.w = value(v.w, f, type);
    }
    dst.Store4(i * 16, v);
})";

// ---- the finer mip (kLiveMipFiner): a metering pass's level while live ----
// The levels finer for a region: round(log2(1 / share)), the share the area's (its square root per axis), so each
// texel at the finer level covers the angle a texel did at the launch size within a mip step (x 0.71 to 1.41); 0 at
// the launch size; at most `most`.
inline uint32_t live_finer_want(float fx, float fy, uint32_t most = 15) {
    const double share = std::sqrt(static_cast<double>(fx) * fy);
    if (!(share > 0) || share >= 1) return 0;
    const double k = std::floor(std::log2(1.0 / share) + 0.5);
    return static_cast<uint32_t>(std::clamp(k, 0.0, static_cast<double>(most)));
}
// The level a by-pixel grid (groups x threads, a thread a texel) covers of a texture texW x texH with `mips` levels:
// on both axes at least the level's size and less than one group past it. False: none (k stays 0).
inline bool live_finer_level(uint32_t gx, uint32_t gy, uint32_t tx, uint32_t ty, uint32_t texW, uint32_t texH,
                             uint32_t mips, uint32_t& level) {
    if (!tx || !ty || !texW || !texH) return false;
    for (uint32_t l = 0; l < mips && l < 16; ++l) {
        const uint64_t w = std::max(1u, texW >> l), h = std::max(1u, texH >> l);
        const uint64_t cx = uint64_t{gx} * tx, cy = uint64_t{gy} * ty;
        if (cx >= w && cx < w + tx && cy >= h && cy < h + ty) {
            level = l;
            return true;
        }
    }
    return false;
}
// k for one dispatch: `want` at most the cbuffer's level as the view sees it (the grid's level less the view's first
// mip), and 0 when the view doesn't hold that level (the grid is then not the cbuffer's level).
inline uint32_t live_finer_k(uint32_t want, uint32_t level, uint32_t viewFirst, uint32_t viewMips) {
    if (level < viewFirst || level - viewFirst >= viewMips) return 0;
    return std::min(want, level - viewFirst);
}
// Its groups at the finer level: the region (n eyes side by side, n = texW / launchW, of liveW x liveH each) at level
// - k, each axis rounded up to whole texels and groups; may exceed the game's groups (the finer level is larger).
// False: a texture that isn't n launch eyes wide or one high (the groups then as live_groups cuts them, k 0).
inline bool live_finer_groups(uint32_t tx, uint32_t ty, uint32_t texW, uint32_t texH, uint32_t launchW,
                              uint32_t launchH, uint32_t liveW, uint32_t liveH, uint32_t level, uint32_t k,
                              uint32_t& gx, uint32_t& gy) {
    if (!tx || !ty || !launchW || !launchH || k > level || texH != launchH || (texW != launchW && texW != 2 * launchW))
        return false;
    const uint64_t n = texW / launchW, at = level - k;
    const uint64_t w = (n * liveW + (1ull << at) - 1) >> at, h = (uint64_t{liveH} + (1ull << at) - 1) >> at;
    gx = static_cast<uint32_t>(std::max<uint64_t>(1, (w + tx - 1) / tx));
    gy = static_cast<uint32_t>(std::max<uint64_t>(1, (h + ty - 1) / ty));
    return true;
}

}  // namespace simqvfr::mv12

namespace simqvfr::mv12 {
// The rows the cbuffer at register(b<reg>, space<space>) declares, from a shader's disassembly (its reflection: the
// "Resource Bindings" row that binds it, then that cbuffer's "Size: N" in "Buffer Definitions"), rounded up to whole
// rows. 0: not found. The game's shader reads that much at the address it binds, so the game allocated at least that
// much there: the bound of our patch's read where the buffer's own allocation wasn't seen.
inline uint32_t cbuffer_declared_rows(const std::string& ir, uint32_t space, uint32_t reg) {
    const size_t table = ir.find("; Resource Bindings:");
    if (table == std::string::npos) return 0;
    std::string name;
    for (size_t line = ir.find('\n', table); line != std::string::npos && line + 1 < ir.size() && name.empty();
         line = ir.find('\n', line + 1)) {
        if (ir[line + 1] != ';') break;
        const size_t eol = ir.find('\n', line + 1);
        const std::string row = ir.substr(line + 2, (eol == std::string::npos ? ir.size() : eol) - line - 2);
        std::vector<std::string> t;
        for (size_t p = 0; p < row.size();) {
            while (p < row.size() && (row[p] == ' ' || row[p] == '\r')) ++p;
            size_t q = p;
            while (q < row.size() && row[q] != ' ' && row[q] != '\r') ++q;
            if (q > p) t.push_back(row.substr(p, q - p));
            p = q;
        }
        if (t.size() < 7 || t[1] != "cbuffer") continue;
        const std::string& bind = t[t.size() - 2];  // cb0, or cb1,space2
        if (bind.size() < 3 || bind.compare(0, 2, "cb") != 0) continue;
        const uint32_t r = static_cast<uint32_t>(std::strtoul(bind.c_str() + 2, nullptr, 10));
        const size_t sp = bind.find(",space");
        const uint32_t s =
            sp == std::string::npos ? 0 : static_cast<uint32_t>(std::strtoul(bind.c_str() + sp + 6, nullptr, 10));
        if (r == reg && s == space) name = t[0];
    }
    if (name.empty()) return 0;
    const std::string head = "; cbuffer " + name + "\n";
    size_t at = ir.find(head);
    if (at == std::string::npos) at = ir.find("; cbuffer " + name + "\r\n");
    if (at == std::string::npos) return 0;
    size_t end = ir.find("\n; }", at);
    if (end == std::string::npos) end = ir.size();
    const size_t size = ir.rfind("Size:", end);
    if (size == std::string::npos || size < at) return 0;
    const unsigned long bytes = std::strtoul(ir.c_str() + size + 5, nullptr, 10);
    return bytes ? static_cast<uint32_t>((bytes + 15) / 16) : 0;
}
}  // namespace simqvfr::mv12
