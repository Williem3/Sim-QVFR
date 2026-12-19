// Focus culling's pure parts ([experiment] ace_multiview_focus_cull; d3d12_multiview.cpp "focus culling"), checked
// offline (tests/d3d12_multiview_test.cpp): a game's GPU instance culling found by its shader's reflection, its
// frustums remapped to the focus boxes, and the culled draw commands compared with the game's.
//
// The culling shader is found by names in its own reflection (the disassembly's "Buffer Definitions" and "Resource
// Bindings"), never by a hash or an offset of a build: a cbuffer with viewProjectionTransform,
// mainViewProjectionTransform and dualFrustumCull, and the UAVs instanceOutputs, perActorLodInstanceCount and stats.
// The finalize shader: an SRV perActorLodInstanceCount and a UAV outputCommands whose element holds instanceCount.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace simqvfr::mv12::cull {

struct Bind {
    bool found = false;
    bool uav = false;
    uint32_t reg = 0, space = 0;
};

struct CullShape {
    bool found = false;  // every name below found (hiZ may still refuse it)
    bool hiZ = false;    // it reads a hiZTexture: screen-space occlusion a remapped frustum would read wrong
    std::string why;     // not found: what is missing
    Bind cb;             // the constants' cbuffer
    uint32_t cbBytes = 0;
    int viewProj = -1, mainViewProj = -1, dual = -1;  // byte offsets in it
    Bind instances, counts, stats;
};

struct FinalizeShape {
    bool found = false;
    std::string why;
    Bind counts;    // the SRV it reads the counts from
    Bind commands;  // the UAV it writes
    uint32_t stride = 0;
    int instanceCount = -1;  // byte offset in a command
};

namespace detail {
// The disassembly's comment block that starts at the line holding `head` and ends at the first line "; }" after it.
inline std::string block(const std::string& ir, const std::string& head) {
    const size_t at = ir.find(head);
    if (at == std::string::npos) return {};
    size_t end = ir.find("\n; }", at);
    if (end == std::string::npos) end = ir.size();
    return ir.substr(at, end - at);
}
// The byte offset of field `name` in a reflection block ("<type> name; ; Offset: N"), -1 when not there.
inline int field(const std::string& b, const std::string& name) {
    for (size_t at = b.find(name); at != std::string::npos; at = b.find(name, at + 1)) {
        const char before = at ? b[at - 1] : ' ';
        const size_t after = at + name.size();
        if (before != ' ' || after >= b.size() || b[after] != ';') continue;
        const size_t off = b.find("Offset:", after);
        const size_t eol = b.find('\n', after);
        if (off == std::string::npos || (eol != std::string::npos && off > eol)) continue;
        return std::atoi(b.c_str() + off + 7);
    }
    return -1;
}
// The "Size: N" at the end of a block's outer struct, 0 when not there.
inline uint32_t size_of(const std::string& b) {
    const size_t at = b.rfind("Size:");
    return at == std::string::npos ? 0 : static_cast<uint32_t>(std::atoi(b.c_str() + at + 5));
}
// A row of the "Resource Bindings" table by its name: its type (UAV, texture, cbuffer) and its HLSL bind (u0,
// t6, cb0, u1,space2).
inline Bind binding(const std::string& ir, const std::string& name, std::string* type = nullptr) {
    Bind b;
    const size_t table = ir.find("; Resource Bindings:");
    if (table == std::string::npos) return b;
    // (line by line to the table's end: the first line that isn't a comment)
    for (size_t line = ir.find('\n', table); line != std::string::npos && line + 1 < ir.size();
         line = ir.find('\n', line + 1)) {
        if (ir[line + 1] != ';') return b;
        const size_t eol = ir.find('\n', line + 1);
        std::string row = ir.substr(line + 2, (eol == std::string::npos ? ir.size() : eol) - line - 2);
        if (!row.empty() && row.back() == '\r') row.pop_back();
        std::vector<std::string> t;
        for (size_t p = 0; p < row.size();) {
            while (p < row.size() && row[p] == ' ') ++p;
            const size_t q = row.find(' ', p);
            if (p < row.size()) t.push_back(row.substr(p, (q == std::string::npos ? row.size() : q) - p));
            p = q == std::string::npos ? row.size() : q;
        }
        if (t.size() < 7 || t[0] != name) continue;
        if (type) *type = t[1];
        const std::string& bind = t[t.size() - 2];  // u0, cb0, t6, or u0,space1
        size_t digits = 0;
        while (digits < bind.size() && (bind[digits] < '0' || bind[digits] > '9')) ++digits;
        if (digits == bind.size()) return b;
        b.found = true;
        b.uav = bind[0] == 'u';
        b.reg = static_cast<uint32_t>(std::atoi(bind.c_str() + digits));
        if (const size_t s = bind.find(",space"); s != std::string::npos)
            b.space = static_cast<uint32_t>(std::atoi(bind.c_str() + s + 6));
        return b;
    }
    return b;
}
// The names of every UAV in the "Resource Bindings" table.
inline std::vector<std::string> uav_names(const std::string& ir) {
    std::vector<std::string> out;
    const size_t table = ir.find("; Resource Bindings:");
    if (table == std::string::npos) return out;
    for (size_t line = ir.find('\n', table); line != std::string::npos && line + 1 < ir.size();
         line = ir.find('\n', line + 1)) {
        if (ir[line + 1] != ';') break;
        const size_t eol = ir.find('\n', line + 1);
        std::string row = ir.substr(line + 2, (eol == std::string::npos ? ir.size() : eol) - line - 2);
        std::vector<std::string> t;
        for (size_t p = 0; p < row.size();) {
            while (p < row.size() && (row[p] == ' ' || row[p] == '\r')) ++p;
            size_t q = p;
            while (q < row.size() && row[q] != ' ' && row[q] != '\r') ++q;
            if (q > p) t.push_back(row.substr(p, q - p));
            p = q;
        }
        if (t.size() >= 7 && t[1] == "UAV") out.push_back(t[0]);
    }
    return out;
}
// The first UAV not among `known` (empty: none).
inline std::string other_uav(const std::string& ir, std::initializer_list<const char*> known) {
    for (const std::string& n : uav_names(ir)) {
        bool listed = false;
        for (const char* k : known) listed = listed || n == k;
        if (!listed) return n;
    }
    return {};
}
}  // namespace detail

// A shader's UAV bindings (the "Resource Bindings" rows of type UAV): which are buffers (Dim r/w: raw or structured;
// buf: typed) and which textures; `count` UINT32_MAX for an unbounded (bindless) one.
struct UavBinding {
    uint32_t space = 0, reg = 0, count = 1;
    bool buffer = false;
};
inline std::vector<UavBinding> uav_bindings(const std::string& ir) {
    std::vector<UavBinding> out;
    const size_t table = ir.find("; Resource Bindings:");
    if (table == std::string::npos) return out;
    for (size_t line = ir.find('\n', table); line != std::string::npos && line + 1 < ir.size();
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
        // name, UAV, format, dim, ID, bind, count ("unbounded" for a bindless one; run into the bind when it's long)
        if (t.size() < 6 || t[1] != "UAV" || t[5].empty() || t[5][0] != 'u') continue;
        UavBinding b;
        b.buffer = t[3].rfind("r/w", 0) == 0 || t[3] == "buf";  // (r/w, r/w+cnt: raw or structured; buf: typed)
        b.reg = static_cast<uint32_t>(std::atoi(t[5].c_str() + 1));
        if (const size_t s = t[5].find(",space"); s != std::string::npos)
            b.space = static_cast<uint32_t>(std::atoi(t[5].c_str() + s + 6));
        if (t[5].find("unbounded") != std::string::npos || (t.size() >= 7 && t[6] == "unbounded"))
            b.count = UINT32_MAX;
        else if (t.size() >= 7)
            b.count = static_cast<uint32_t>(std::max(1, std::atoi(t[6].c_str())));
        out.push_back(b);
    }
    return out;
}
// Whether register `reg` of `space` is a buffer UAV of the shader (a texture UAV can't write a buffer's descriptor).
inline bool buffer_uav_at(const std::vector<UavBinding>& bindings, uint32_t space, uint32_t reg) {
    for (const UavBinding& b : bindings)
        if (b.buffer && b.space == space && reg >= b.reg && (b.count == UINT32_MAX || reg - b.reg < b.count))
            return true;
    return false;
}
// The UAVs of a shader named as the culling chain's buffers ("outputCommands perActorLodInstanceCount ..."), empty:
// none. A pipeline with them that isn't the culling or its finalize (ACE's GPU actor culling) writes those buffers in a
// way ours can't follow: a setup it writes isn't culled.
inline std::string chain_uavs(const std::string& ir) {
    std::string out;
    for (const std::string& n : detail::uav_names(ir))
        for (const char* k : {"outputCommands", "clusterTuples", "dispatchArgs", "perActorLodInstanceBase",
                              "perActorLodInstanceCount", "instanceOutputs"})
            if (n == k) out += (out.empty() ? "" : " ") + n;
    return out;
}

// A compute shader's disassembly: ACE-style instance culling, or not (why).
inline CullShape cull_shape(const std::string& ir) {
    CullShape c;
    const std::string g = detail::block(ir, "; cbuffer visibilityGlobals");
    if (g.empty()) return c.why = "no cbuffer visibilityGlobals", c;
    c.viewProj = detail::field(g, "viewProjectionTransform");
    c.mainViewProj = detail::field(g, "mainViewProjectionTransform");
    c.dual = detail::field(g, "dualFrustumCull");
    c.cbBytes = detail::size_of(g);
    if (c.viewProj < 0 || c.mainViewProj < 0 || c.dual < 0 || !c.cbBytes)
        return c.why =
                   "visibilityGlobals without viewProjectionTransform, mainViewProjectionTransform or "
                   "dualFrustumCull",
               c;
    if (c.viewProj % 16 || c.mainViewProj % 16 || c.dual % 4 || c.cbBytes % 4 || c.cbBytes > 256)
        return c.why = "visibilityGlobals laid out off its registers (or past 64 constants)", c;
    std::string type;
    c.cb = detail::binding(ir, "visibilityGlobals", &type);
    if (!c.cb.found || type != "cbuffer") return c.why = "visibilityGlobals not bound as a cbuffer", c;
    c.instances = detail::binding(ir, "instanceOutputs");
    c.counts = detail::binding(ir, "perActorLodInstanceCount");
    c.stats = detail::binding(ir, "stats");
    if (!c.instances.uav || !c.counts.uav || !c.stats.uav)
        return c.why = "no UAV instanceOutputs, perActorLodInstanceCount or stats", c;
    // (any other UAV: a write our dispatch would make into the game's buffer)
    if (const std::string o = detail::other_uav(ir, {"instanceOutputs", "perActorLodInstanceCount", "stats"});
        !o.empty())
        return c.why = "a UAV beyond instanceOutputs, perActorLodInstanceCount and stats: " + o, c;
    c.hiZ = detail::binding(ir, "hiZTexture").found;
    c.found = true;
    return c;
}

// A compute shader's disassembly: the finalize pass (counts in, draw commands out), or not (why).
inline FinalizeShape finalize_shape(const std::string& ir) {
    FinalizeShape f;
    f.counts = detail::binding(ir, "perActorLodInstanceCount");
    f.commands = detail::binding(ir, "outputCommands");
    if (!f.counts.found || f.counts.uav || !f.commands.uav)
        return f.why = "no SRV perActorLodInstanceCount and UAV outputCommands", f;
    if (const std::string o = detail::other_uav(ir, {"outputCommands"}); !o.empty())
        return f.why = "a UAV beyond outputCommands: " + o, f;
    const std::string b = detail::block(ir, "; Resource bind info for outputCommands");
    f.instanceCount = detail::field(b, "instanceCount");
    f.stride = detail::size_of(b);
    if (f.instanceCount < 0 || !f.stride || f.instanceCount + 4 > static_cast<int>(f.stride))
        return f.why = "outputCommands without an instanceCount in its element", f;
    f.found = true;
    return f;
}

// One 4x4 block of the constants (4 registers, column_major: register k holds input k's share of clip x, y, z, w)
// remapped to a focus box: clip.xy' = (clip.xy * scale + offset * clip.w) / margin (`remap`: scale.xy, offset.xy as
// the focus views' rows 0/1). A margin above 1 widens the box.
inline void remap_matrix(uint32_t* m, const float (&remap)[4], float margin) {
    float v[16];
    std::memcpy(v, m, sizeof(v));
    for (int k = 0; k < 4; ++k) {
        const float x = v[4 * k], y = v[4 * k + 1], w = v[4 * k + 3];
        v[4 * k] = (x * remap[0] + remap[2] * w) / margin;
        v[4 * k + 1] = (y * remap[1] + remap[3] * w) / margin;
    }
    std::memcpy(m, v, sizeof(v));
}

// Our dispatch's constants from the game's (all of them, `n` = the cbuffer's dwords): a dual-frustum dispatch's two
// frustums remapped to the left and right focus boxes; any other dispatch (and every one with `identity`, the proof's
// mode) as the game's.
inline bool dual_of(const uint32_t* game, const CullShape& c) {
    return game[c.dual / 4] != 0;
}
inline void cull_constants(const uint32_t* game, uint32_t n, const CullShape& c, const float (&left)[4],
                           const float (&right)[4], float margin, bool identity, uint32_t* out) {
    std::memcpy(out, game, n * 4);
    if (identity || !dual_of(game, c)) return;
    remap_matrix(out + c.viewProj / 4, left, margin);
    remap_matrix(out + c.mainViewProj / 4, right, margin);
}

// The game's commands against ours, command by command (`bytes` of each, `stride` apart, instanceCount at `at`).
struct Compare {
    uint32_t commands = 0;
    uint32_t equal = 0;    // byte for byte
    uint32_t greater = 0;  // our instanceCount above the game's
    uint32_t culled = 0;   // ours 0 where the game's isn't
    uint64_t gameInstances = 0, ourInstances = 0;
    int firstDiffer = -1;
};
inline Compare compare(const uint8_t* game, const uint8_t* ours, size_t bytes, uint32_t stride, int at) {
    Compare c;
    if (!stride || at < 0) return c;
    for (size_t o = 0; o + stride <= bytes; o += stride) {
        uint32_t g = 0, m = 0;
        std::memcpy(&g, game + o + at, 4);
        std::memcpy(&m, ours + o + at, 4);
        ++c.commands;
        if (!std::memcmp(game + o, ours + o, stride))
            ++c.equal;
        else if (c.firstDiffer < 0)
            c.firstDiffer = static_cast<int>(o / stride);
        if (m > g) ++c.greater;
        if (!m && g) ++c.culled;
        c.gameInstances += g;
        c.ourInstances += m;
    }
    return c;
}
// The proofs: identity matrices give the game's commands byte for byte; focus matrices never more instances.
inline bool identity_pass(const Compare& c) {
    return c.commands && c.equal == c.commands;
}
inline bool focus_pass(const Compare& c) {
    return c.commands && !c.greater;
}

// The guard on our culled commands, after each finalize of ours: no culling can list more instances than its
// visible-instances buffer holds (4 bytes an instance at least), so an instanceCount above that is not a culling's
// output (garbage, a buffer not ours): every command's instanceCount is set to 0 (the focus views draw none of them, a
// GPU never handed a draw that runs for seconds) and the guard's slot counted; the CPU then refuses the setup (its
// focus draws read the game's commands). `guard_commands` is the shader's reference: 1 when it zeroed them.
inline uint64_t instance_bound(uint64_t instancesBytes) {
    return instancesBytes / 4;
}
inline uint32_t guard_commands(uint8_t* ours, uint64_t bytes, uint32_t stride, int at, uint64_t bound) {
    if (!stride || at < 0 || static_cast<uint64_t>(at) + 4 > stride) return 0;
    bool bad = false;
    for (uint64_t o = 0; o + stride <= bytes; o += stride) {
        uint32_t n = 0;
        std::memcpy(&n, ours + o + at, 4);
        bad = bad || n > bound;
    }
    if (!bad) return 0;
    for (uint64_t o = 0; o + stride <= bytes; o += stride) std::memset(ours + o + at, 0, 4);
    return 1;
}
// Whether a focus ExecuteIndirect's arguments (`maxCommands` commands `stride` apart, the last one's `commandBytes`)
// read from `offset` stay inside our commands buffer of `oursBytes`.
inline bool args_fit(uint64_t offset, uint32_t maxCommands, uint32_t stride, uint32_t commandBytes,
                     uint64_t oursBytes) {
    if (!maxCommands) return true;
    if (!stride || commandBytes > stride) return false;
    const uint64_t end = offset + uint64_t(maxCommands - 1) * stride + commandBytes;
    return end >= offset && end <= oursBytes;
}
// u0 our commands, u1 the guard's counters (one a setup slot); b0: commands, stride, instanceCount's byte offset, the
// bound, the slot, a test value written into the first command's instanceCount first (0: none).
inline constexpr char kGuardCs[] = R"(
RWByteAddressBuffer ours : register(u0);
RWByteAddressBuffer guard : register(u1);
cbuffer K : register(b0) { uint commands; uint stride; uint at; uint bound; uint slot; uint poison; };
groupshared uint bad;
[numthreads(64, 1, 1)] void main(uint t : SV_GroupIndex) {
    if (t == 0) bad = 0;
    GroupMemoryBarrierWithGroupSync();
    if (poison && t == 0 && commands) ours.Store(at, poison);
    for (uint c = t; c < commands; c += 64)
        if (ours.Load(c * stride + at) > bound) InterlockedOr(bad, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (bad == 0) return;
    for (uint z = t; z < commands; z += 64) ours.Store(z * stride + at, 0u);
    if (t == 0) {
        uint was;
        guard.InterlockedAdd(slot * 4, 1u, was);
    }
})";

}  // namespace simqvfr::mv12::cull
