// [experiment] ace_multiview_leave_out's pure parts: the key's text read, the frozen list's order and groups, what a
// pipeline's stream says of its outputs (blend, depth writes, targets). Checked offline (tests/multiview/).
// (recon: ace/four-views-shadow-pass-plan)
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <d3d12.h>

namespace simqvfr::mv12 {

// ---- the key's text ----

// What ace_multiview_leave_out names. kNone: off (the key empty); kList: the frozen list written, nothing left out;
// kHalf: group `group` of `groups` of the frozen list; kNumbers: entries of the frozen list (inclusive ranges, from 0);
// kHash: any pipeline with one of these original shader hashes; kBad: nothing left out (`why` says what was wrong).
struct LeaveOutAsk {
    enum Kind : uint8_t { kNone, kList, kHalf, kNumbers, kHash, kBad };
    Kind kind = kNone;
    uint32_t group = 0, groups = 0;
    std::vector<std::pair<uint32_t, uint32_t>> numbers;
    std::vector<uint64_t> hashes;
    std::string why;
    bool needs_list() const { return kind == kList || kind == kHalf || kind == kNumbers; }
    // Exactly one pipeline named (the dump's condition): one hash, or one number.
    bool names_one() const {
        return (kind == kHash && hashes.size() == 1) ||
               (kind == kNumbers && numbers.size() == 1 && numbers[0].first == numbers[0].second);
    }
};

constexpr size_t kLeaveOutMostItems = 256;
constexpr uint32_t kLeaveOutMostNumber = 1000000, kLeaveOutMostGroups = 4096;

inline std::string leave_out_trim(const std::string& t) {
    size_t a = 0, b = t.size();
    while (a < b && std::isspace(static_cast<unsigned char>(t[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(t[b - 1]))) --b;
    return t.substr(a, b - a);
}
// A whole unsigned decimal number below `most`; false: anything else.
inline bool leave_out_number(const std::string& t, uint32_t most, uint32_t& out) {
    if (t.empty() || t.size() > 9) return false;
    uint64_t v = 0;
    for (const char c : t) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v >= most) return false;
    out = static_cast<uint32_t>(v);
    return true;
}
inline bool leave_out_hex(std::string t, uint64_t& out) {
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) t = t.substr(2);
    if (t.empty() || t.size() > 16) return false;
    uint64_t v = 0;
    for (const char c : t) {
        const int d = c >= '0' && c <= '9'   ? c - '0'
                      : c >= 'a' && c <= 'f' ? c - 'a' + 10
                      : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                             : -1;
        if (d < 0) return false;
        v = v << 4 | static_cast<uint64_t>(d);
    }
    if (!v) return false;  // (0 is "not known" in the hash tables: never a name)
    out = v;
    return true;
}
inline std::vector<std::string> leave_out_items(const std::string& t) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= t.size()) {
        const size_t comma = t.find(',', at);
        out.push_back(leave_out_trim(t.substr(at, comma == std::string::npos ? std::string::npos : comma - at)));
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return out;
}
inline LeaveOutAsk parse_leave_out(const std::string& given) {
    LeaveOutAsk a;
    const std::string t = leave_out_trim(given);
    if (t.empty()) return a;
    std::string low = t;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const auto bad = [&](const std::string& why) {
        LeaveOutAsk b;
        b.kind = LeaveOutAsk::kBad;
        b.why = why;
        return b;
    };
    if (low == "list") {
        a.kind = LeaveOutAsk::kList;
        return a;
    }
    const size_t colon = low.find(':');
    if (colon == std::string::npos) return bad("not list, half:<i>/<n>, list:<numbers> or hash:<hashes>");
    const std::string head = leave_out_trim(low.substr(0, colon)), rest = leave_out_trim(t.substr(colon + 1));
    if (head == "half") {
        const size_t slash = rest.find('/');
        uint32_t i = 0, n = 0;
        if (slash == std::string::npos ||
            !leave_out_number(leave_out_trim(rest.substr(0, slash)), kLeaveOutMostGroups, i) ||
            !leave_out_number(leave_out_trim(rest.substr(slash + 1)), kLeaveOutMostGroups + 1, n) || n == 0)
            return bad("half: wants <i>/<n> with n from 1 to 4096");
        if (i >= n) return bad("half: the group i must be below n (groups count from 0)");
        a.kind = LeaveOutAsk::kHalf;
        a.group = i;
        a.groups = n;
        return a;
    }
    if (head == "list") {
        const std::vector<std::string> items = leave_out_items(rest);
        if (items.size() > kLeaveOutMostItems) return bad("list: more than 256 items");
        for (const std::string& x : items) {
            const size_t dash = x.find('-');
            uint32_t lo = 0, hi = 0;
            if (dash == std::string::npos) {
                if (!leave_out_number(x, kLeaveOutMostNumber, lo)) return bad("list: '" + x + "' is not a number");
                hi = lo;
            } else if (!leave_out_number(leave_out_trim(x.substr(0, dash)), kLeaveOutMostNumber, lo) ||
                       !leave_out_number(leave_out_trim(x.substr(dash + 1)), kLeaveOutMostNumber, hi) || hi < lo) {
                return bad("list: '" + x + "' is not a range a-b with a <= b");
            }
            a.numbers.emplace_back(lo, hi);
        }
        a.kind = LeaveOutAsk::kNumbers;
        return a;
    }
    if (head == "hash") {
        const std::vector<std::string> items = leave_out_items(rest);
        if (items.size() > kLeaveOutMostItems) return bad("hash: more than 256 hashes");
        for (const std::string& x : items) {
            uint64_t h = 0;
            if (!leave_out_hex(x, h)) return bad("hash: '" + x + "' is not a hash (1-16 hex digits, not 0)");
            if (std::find(a.hashes.begin(), a.hashes.end(), h) == a.hashes.end()) a.hashes.push_back(h);
        }
        a.kind = LeaveOutAsk::kHash;
        return a;
    }
    return bad("'" + head + ":' is not half:, list: or hash:");
}

// ---- the frozen list: its order and groups ----

// A pipeline in the list: its original shaders (vs and ps, or cs and 0) and its outputs' signature (a pipeline made
// again with the same shaders and outputs is the same entry). Ordered by these alone: the same between starts.
struct LeaveOutKey {
    uint64_t a = 0, b = 0, outputs = 0;
    bool operator<(const LeaveOutKey& o) const { return std::tie(a, b, outputs) < std::tie(o.a, o.b, o.outputs); }
    bool operator==(const LeaveOutKey& o) const { return a == o.a && b == o.b && outputs == o.outputs; }
};
// Group `i` of `n` of a list of `size`: the entries [lo, hi). The groups of one `n` cover each entry exactly once.
inline std::pair<uint32_t, uint32_t> leave_out_group(uint32_t i, uint32_t n, uint32_t size) {
    if (!n || i >= n) return {0, 0};
    return {static_cast<uint32_t>(uint64_t{i} * size / n), static_cast<uint32_t>(uint64_t{i + 1} * size / n)};
}
// Whether entry `index` of a frozen list of `size` is named by `a` (half: or list:).
inline bool leave_out_names_index(const LeaveOutAsk& a, uint32_t index, uint32_t size) {
    if (index >= size) return false;
    if (a.kind == LeaveOutAsk::kHalf) {
        const std::pair<uint32_t, uint32_t> g = leave_out_group(a.group, a.groups, size);
        return index >= g.first && index < g.second;
    }
    if (a.kind == LeaveOutAsk::kNumbers)
        for (const auto& [lo, hi] : a.numbers)
            if (index >= lo && index <= hi) return true;
    return false;
}
// Which of a hash: ask's hashes names a pipeline with shader hashes `x`, `y` (-1: none).
inline int leave_out_hash_index(const LeaveOutAsk& a, uint64_t x, uint64_t y) {
    if (a.kind != LeaveOutAsk::kHash) return -1;
    for (size_t i = 0; i < a.hashes.size(); ++i)
        if ((x && a.hashes[i] == x) || (y && a.hashes[i] == y)) return static_cast<int>(i);
    return -1;
}
// How many entries of a frozen list of `size` `a` names.
inline uint32_t leave_out_named_count(const LeaveOutAsk& a, uint32_t size) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < size; ++i) n += leave_out_names_index(a, i, size) ? 1 : 0;
    return n;
}

// ---- a pipeline's outputs, from its stream ----

// What a graphics pipeline writes: its targets' formats and blending, its depth writes. A left-out pass that overwrites
// its target (no blending) leaves the previous contents there, so the list says which do.
struct PipeOutputs {
    bool known = false;
    uint32_t rtN = 0;
    DXGI_FORMAT rt[8] = {};
    bool blend[8] = {};
    uint8_t writeMask[8] = {};
    DXGI_FORMAT ds = DXGI_FORMAT_UNKNOWN;
    bool depthWrite = false;
    // Its vertex and pixel shaders' hashes (FNV-1a 64 of their bytecode, as the service names pipelines; 0: none):
    // the list's key without the census's hash table. Not part of the signature.
    uint64_t vs = 0, ps = 0;
    uint64_t signature() const {
        uint64_t h = 14695981039346656037ull;
        const auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
        mix(known), mix(rtN), mix(ds), mix(depthWrite);
        for (uint32_t i = 0; i < 8; ++i) mix(rt[i]), mix(blend[i]), mix(writeMask[i]);
        return h;
    }
};
// A graphics pipeline stream's outputs (D3D12's defaults where a subobject is absent: blending off, depth on and
// written, no targets). False: a subobject type it doesn't know (nothing after it can be found).
inline bool pipe_outputs(const uint8_t* p, size_t total, PipeOutputs& out) {
    out = {};
    if (!p || !total) return false;
    D3D12_BLEND_DESC blend{};
    blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    bool depthEnable = true;
    D3D12_DEPTH_WRITE_MASK depthMask = D3D12_DEPTH_WRITE_MASK_ALL;
    D3D12_RT_FORMAT_ARRAY rts{};
    auto up = [](size_t v, size_t a) { return (v + a - 1) / a * a; };
    size_t at = 0;
    while (at + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= total) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
        std::memcpy(&type, p + at, sizeof(type));
        size_t size = 0, align = 0;
        switch (type) {
#define SQ_OUT(t, T)                              \
    case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##t: \
        size = sizeof(T);                         \
        align = alignof(T);                       \
        break;
            SQ_OUT(ROOT_SIGNATURE, ID3D12RootSignature*)
            SQ_OUT(VS, D3D12_SHADER_BYTECODE)
            SQ_OUT(PS, D3D12_SHADER_BYTECODE)
            SQ_OUT(DS, D3D12_SHADER_BYTECODE)
            SQ_OUT(HS, D3D12_SHADER_BYTECODE)
            SQ_OUT(GS, D3D12_SHADER_BYTECODE)
            SQ_OUT(CS, D3D12_SHADER_BYTECODE)
            SQ_OUT(STREAM_OUTPUT, D3D12_STREAM_OUTPUT_DESC)
            SQ_OUT(BLEND, D3D12_BLEND_DESC)
            SQ_OUT(SAMPLE_MASK, UINT)
            SQ_OUT(RASTERIZER, D3D12_RASTERIZER_DESC)
            SQ_OUT(DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC)
            SQ_OUT(INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC)
            SQ_OUT(IB_STRIP_CUT_VALUE, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)
            SQ_OUT(PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE)
            SQ_OUT(RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY)
            SQ_OUT(DEPTH_STENCIL_FORMAT, DXGI_FORMAT)
            SQ_OUT(SAMPLE_DESC, DXGI_SAMPLE_DESC)
            SQ_OUT(NODE_MASK, UINT)
            SQ_OUT(CACHED_PSO, D3D12_CACHED_PIPELINE_STATE)
            SQ_OUT(FLAGS, D3D12_PIPELINE_STATE_FLAGS)
            SQ_OUT(DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1)
            SQ_OUT(VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC)
            SQ_OUT(AS, D3D12_SHADER_BYTECODE)
            SQ_OUT(MS, D3D12_SHADER_BYTECODE)
            SQ_OUT(DEPTH_STENCIL2, D3D12_DEPTH_STENCIL_DESC2)
            SQ_OUT(RASTERIZER1, D3D12_RASTERIZER_DESC1)
            SQ_OUT(RASTERIZER2, D3D12_RASTERIZER_DESC2)
#undef SQ_OUT
            default:
                return false;
        }
        const size_t inner = up(at + sizeof(type), align);
        if (inner + size > total) return false;
        const uint8_t* s = p + inner;
        switch (type) {
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS: {
                D3D12_SHADER_BYTECODE b;
                std::memcpy(&b, s, sizeof(b));
                uint64_t h = 0;
                if (b.pShaderBytecode && b.BytecodeLength) {
                    h = 14695981039346656037ull;
                    const auto* c = static_cast<const uint8_t*>(b.pShaderBytecode);
                    for (size_t i = 0; i < b.BytecodeLength; ++i) h = (h ^ c[i]) * 1099511628211ull;
                }
                (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS ? out.vs : out.ps) = h;
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND:
                std::memcpy(&blend, s, sizeof(blend));
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: {
                D3D12_DEPTH_STENCIL_DESC d;
                std::memcpy(&d, s, sizeof(d));
                depthEnable = d.DepthEnable != FALSE, depthMask = d.DepthWriteMask;
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
                D3D12_DEPTH_STENCIL_DESC1 d;
                std::memcpy(&d, s, sizeof(d));
                depthEnable = d.DepthEnable != FALSE, depthMask = d.DepthWriteMask;
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: {
                D3D12_DEPTH_STENCIL_DESC2 d;
                std::memcpy(&d, s, sizeof(d));
                depthEnable = d.DepthEnable != FALSE, depthMask = d.DepthWriteMask;
                break;
            }
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS:
                std::memcpy(&rts, s, sizeof(rts));
                break;
            case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT:
                std::memcpy(&out.ds, s, sizeof(out.ds));
                break;
            default:
                break;
        }
        at = up(inner + size, sizeof(void*));
    }
    out.known = true;
    out.rtN = std::min<UINT>(rts.NumRenderTargets, 8);
    for (uint32_t i = 0; i < out.rtN; ++i) {
        const D3D12_RENDER_TARGET_BLEND_DESC& b = blend.RenderTarget[blend.IndependentBlendEnable ? i : 0];
        out.rt[i] = rts.RTFormats[i];
        out.blend[i] = b.BlendEnable || b.LogicOpEnable;
        out.writeMask[i] = b.RenderTargetWriteMask;
    }
    out.depthWrite = out.ds != DXGI_FORMAT_UNKNOWN && depthEnable && depthMask == D3D12_DEPTH_WRITE_MASK_ALL;
    return true;
}
// "2 target(s): fmt 10 blend off (overwrites), fmt 28 blend on; depth fmt 40 written": the list line's outputs.
inline std::string pipe_outputs_text(const PipeOutputs& o) {
    if (!o.known) return "outputs not known (its stream wasn't read)";
    std::string t = std::to_string(o.rtN) + " target(s)";
    for (uint32_t i = 0; i < o.rtN; ++i) {
        char one[96];
        std::snprintf(one, sizeof(one), "%s fmt %d blend %s%s", i ? "," : ":", static_cast<int>(o.rt[i]),
                      o.blend[i] ? "on" : "off",
                      o.blend[i] || !o.writeMask[i] ? (o.writeMask[i] ? "" : " (writes none)") : " (overwrites)");
        t += one;
    }
    char d[64];
    if (o.ds == DXGI_FORMAT_UNKNOWN)
        std::snprintf(d, sizeof(d), "; no depth");
    else
        std::snprintf(d, sizeof(d), "; depth fmt %d %s", static_cast<int>(o.ds),
                      o.depthWrite ? "written" : "not written");
    return t + d;
}

}  // namespace simqvfr::mv12
