// Whether ACE's API path can run on the build of ACE in use: structural fingerprints of what the API path relies on,
// checked at run time, in place of one exe SHA-256 (a game update changes the hash whether or not it changes anything
// the API path uses). Each one is checked before the API path writes, hooks into or binds anything that depends on it;
// any that does not match turns the API path off (the game renders as without Sim-QVFR) with a log line naming it.
//
//   exe                   the process is AssettoCorsaEVO.exe (game.h).
//   stereo_flag           ACE's single_pass_stereo engine flag found by its name and registered as a bool (stereo_flag.h):
//                         without it ACE draws no stereo lists for the focus replays to take. Checked at instance
//                         creation, before the flag is written and before the eyes' sizes are given to ACE.
//   scene_root_signature  ACE's scene root signature (the one whose table 18 holds the bindless range the tile lists and
//                         our own descriptors live in) as the replays bind it: root 0 and 1 constant buffer views (the
//                         frame data, the 2 KB pass constants), root 4 a table (the sky's), root 18 a table whose first range is 131,072 SRVs in space 45 (replay_shaders.h
//                         kBindlessRange: our descriptors take the top of it). Read from each root signature ACE makes
//                         (ID3D12Device::CreateRootSignature, its serialized blob), before any of ACE's lists is recorded.
//   pass_layout           each of ACE's passes the replays recognise by pipeline name (replay_probe.cpp pso_kind) and
//                         bind on ACE's own root signature: the root parameters they set are of the kinds they set them
//                         as (pass_expectations below, taken from the replay code's bindings). Checked at the pass's
//                         first dispatch or draw, before anything of ours is bound on that root signature. A mismatch
//                         quarantines that pass kind (pass_optional below): an optional one is skipped, a must-have
//                         one turns the API path off for the session.
//   pass_constants        ACE's pass constants (renderPassData, root 1) in the row layout the replays use for this ACE
//                         (0.9's or 0.10's, replay_const_dump.cpp): read back from the first stereo scene list, each
//                         projection's w row (0,0,-1,0), singlePassStereoPS 1 and eyeHalfWidthPixels the viewport row's
//                         width. Checked a few frames after the first stereo list: an ACE update that moves them again
//                         turns the API path off instead of drawing with wrong rows.
//
// The exe's SHA-256 stays only as a label in the log: a build Sim-QVFR was tested on ("verified build") or not
// ("unverified build, running on its fingerprints"). Pure (no D3D12 device, no game): tests/ace_fingerprint_test.cpp.
#pragma once

#include <d3d12.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <string>
#include <vector>

namespace simqvfr::ace_fp {

enum Id : int { kExe, kStereoFlag, kSceneRootSignature, kPassLayout, kPassConstants, kCount };

inline const char* name(int id) {
    switch (id) {
    case kExe: return "exe";
    case kStereoFlag: return "stereo_flag";
    case kSceneRootSignature: return "scene_root_signature";
    case kPassLayout: return "pass_layout";
    case kPassConstants: return "pass_constants";
    default: return "?";
    }
}
// [experiment] ace_fingerprint_fail=<name> (a test): the fingerprint to act as failed; -1 for none or an unknown name.
inline int parse_forced(const wchar_t* text) {
    if (!text)
        return -1;
    for (int id = 0; id < kCount; ++id) {
        const char* n = name(id);
        size_t i = 0;
        while (n[i] && text[i] && static_cast<wchar_t>(n[i]) == towlower(text[i]))
            ++i;
        if (!n[i] && !text[i])
            return id;
    }
    return -1;
}

// Bump when the expectations below change: a failure remembered for an exe (fingerprint.cpp) holds only for the
// revision that found it.
// 5: a pass_layout failure from a pipeline made again at a freed one's address (revision 4 remembered such false ones).
// 4: pass_constants (ACE 0.10 moved renderPassData's rows). 3: ACE 0.10 single_pass_stereo as a VR video setting
// (stereo_flag). 2: root 5 is not the scene's (a table there; deferredShadows' root 5 is pass_layout's).
inline constexpr int kRevision = 5;

// A failure remembered for an exe (ace-fingerprints.ini, "<revision> <fingerprint name>"): true and its name in `which`
// when it was found by this revision; a line of an older revision is ignored (its expectations may have been wrong).
inline bool remembered_this_revision(const wchar_t* line, wchar_t (&which)[64]) {
    which[0] = 0;
    int revision = 0;
    return line && line[0] &&
           swscanf_s(line, L"%d %63ls", &revision, which, static_cast<unsigned>(std::size(which))) == 2 &&
           revision == kRevision;
}

// ---- A failure remembered across launches ---------------------------------------------------------------------------
// A build-level failure is honoured at the start only after the same failure in two launches in a row; one launch whose
// fingerprints all pass, a kRevision change or kMemoryDays clear it (recon: ace/replay-self-repair-design).
// ace-fingerprints.ini [failures] <exe sha>="<revision> <fingerprint> <count> <unix seconds> <pass kind>". Older cores
// read only [failed] ("<revision> <fingerprint>", honoured after one failure): they never see these lines.

inline constexpr long long kMemoryDays = 7;
inline constexpr long long kSecondsPerDay = 86400;
inline constexpr int kLaunchesInARow = 2;

struct Memory {
    int revision = 0;
    wchar_t which[64] = {};  // the fingerprint's name
    int count = 0;           // launches in a row with this failure (kLaunchesInARow: honoured)
    long long at = 0;        // the last of them, seconds since 1970
    int kind = 0;            // pass_layout: the pass kind; else 0
};

inline bool parse_memory(const wchar_t* line, Memory& m) {
    m = Memory{};
    if (!line || !line[0] ||
        swscanf_s(line, L"%d %63ls %d %lld %d", &m.revision, m.which, static_cast<unsigned>(std::size(m.which)),
                  &m.count, &m.at, &m.kind) != 5 ||
        m.count < 1) {
        m = Memory{};
        return false;
    }
    return true;
}

inline std::wstring format_memory(const Memory& m) {
    wchar_t text[160];
    swprintf_s(text, L"%d %ls %d %lld %d", m.revision, m.which, m.count, m.at, m.kind);
    return text;
}

// An old-format [failed] line of this revision: counted as one failure at `now`, never honoured on its own (an older
// core remembered after one failure; nobody stays off because of it).
inline bool memory_from_old_line(const wchar_t* line, long long now, Memory& m) {
    wchar_t which[64];
    m = Memory{};
    if (!remembered_this_revision(line, which)) return false;
    m.revision = kRevision;
    wcscpy_s(m.which, which);
    m.count = 1;
    m.at = now;
    return true;
}

enum class Recall : uint8_t { None, Counted, Honoured, Expired };

// What a stored failure means at a launch's start: Counted (one launch: this one runs), Honoured (in a row: off),
// Expired (older than kMemoryDays, or dated more than a day ahead: a clock set back must not keep it), None.
inline Recall recall(const Memory& m, long long now) {
    if (m.count < 1 || m.revision != kRevision || !m.which[0]) return Recall::None;
    if (now - m.at > kMemoryDays * kSecondsPerDay || m.at - now > kSecondsPerDay) return Recall::Expired;
    return m.count >= kLaunchesInARow ? Recall::Honoured : Recall::Counted;
}

// The stored failure after this launch failed with `name` (and pass `kind`): one more in a row when it is the same
// failure as the stored one, else the first.
inline Memory after_failure(const Memory& prior, const char* name, int kind, long long now) {
    Memory m;
    m.revision = kRevision;
    for (size_t i = 0; name && name[i] && i + 1 < std::size(m.which); ++i) m.which[i] = static_cast<wchar_t>(name[i]);
    m.kind = kind;
    m.at = now;
    const Recall r = recall(prior, now);
    const bool same =
        (r == Recall::Counted || r == Recall::Honoured) && std::wcscmp(prior.which, m.which) == 0 && prior.kind == kind;
    m.count = same ? std::min(prior.count + 1, kLaunchesInARow) : 1;
    return m;
}

// ---- Root signature layouts -----------------------------------------------------------------------------------------

enum class Kind : uint8_t { Table, Constants, Cbv, Srv, Uav };

inline const char* kind_name(Kind k) {
    switch (k) {
    case Kind::Table: return "a descriptor table";
    case Kind::Constants: return "root constants";
    case Kind::Cbv: return "a CBV";
    case Kind::Srv: return "an SRV";
    case Kind::Uav: return "a UAV";
    }
    return "?";
}

struct Range {
    D3D12_DESCRIPTOR_RANGE_TYPE type = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    UINT count = 0, reg = 0, space = 0, offset = 0;  // offset: D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND or the table offset
};
struct Param {
    Kind kind = Kind::Table;
    UINT constants = 0;  // Kind::Constants: how many 32-bit values
    std::vector<Range> ranges;
};
struct RootLayout {
    std::vector<Param> params;
};

// The layout of a deserialized root signature (version 1.0 or 1.1).
inline RootLayout layout_of(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC& d) {
    RootLayout out;
    const auto add = [&](D3D12_ROOT_PARAMETER_TYPE type, UINT constants, auto ranges, UINT rangeCount) {
        Param p;
        switch (type) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: p.kind = Kind::Table; break;
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: p.kind = Kind::Constants; break;
        case D3D12_ROOT_PARAMETER_TYPE_CBV: p.kind = Kind::Cbv; break;
        case D3D12_ROOT_PARAMETER_TYPE_SRV: p.kind = Kind::Srv; break;
        default: p.kind = Kind::Uav; break;
        }
        p.constants = constants;
        for (UINT r = 0; ranges && r < rangeCount; ++r)
            p.ranges.push_back({ranges[r].RangeType, ranges[r].NumDescriptors, ranges[r].BaseShaderRegister,
                                ranges[r].RegisterSpace, ranges[r].OffsetInDescriptorsFromTableStart});
        out.params.push_back(std::move(p));
    };
    if (d.Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
        for (UINT i = 0; i < d.Desc_1_0.NumParameters && d.Desc_1_0.pParameters; ++i) {
            const D3D12_ROOT_PARAMETER& p = d.Desc_1_0.pParameters[i];
            const bool table = p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            add(p.ParameterType, p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 0,
                table ? p.DescriptorTable.pDescriptorRanges : nullptr, table ? p.DescriptorTable.NumDescriptorRanges : 0);
        }
    } else {
        for (UINT i = 0; i < d.Desc_1_1.NumParameters && d.Desc_1_1.pParameters; ++i) {
            const D3D12_ROOT_PARAMETER1& p = d.Desc_1_1.pParameters[i];
            const bool table = p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            add(p.ParameterType, p.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? p.Constants.Num32BitValues : 0,
                table ? p.DescriptorTable.pDescriptorRanges : nullptr, table ? p.DescriptorTable.NumDescriptorRanges : 0);
        }
    }
    return out;
}

// What the replays bind on one of ACE's root signatures: parameter `index` set as `kind` (constants: at least
// `constants` values).
struct Expect {
    UINT index;
    Kind kind;
    UINT constants = 0;
};

// One parameter against what is bound there; "" when it fits.
inline std::string param_mismatch(const RootLayout& l, const Expect& e) {
    char text[160];
    if (e.index >= l.params.size()) {
        std::snprintf(text, sizeof(text), "root %u: missing (%zu parameters), %s expected", e.index, l.params.size(),
                      kind_name(e.kind));
        return text;
    }
    const Param& p = l.params[e.index];
    if (p.kind != e.kind) {
        std::snprintf(text, sizeof(text), "root %u: %s, %s expected", e.index, kind_name(p.kind), kind_name(e.kind));
        return text;
    }
    if (e.kind == Kind::Constants && p.constants < e.constants) {
        std::snprintf(text, sizeof(text), "root %u: %u root constants, at least %u expected", e.index, p.constants,
                      e.constants);
        return text;
    }
    return {};
}

// ---- scene_root_signature -------------------------------------------------------------------------------------------

inline constexpr UINT kBindlessRoot = 18, kBindlessSpace = 45, kBindlessDescriptors = 131072;

// A root signature that looks like ACE's scene one: a table with a range in the bindless space. Only these are
// compared with the scene layout (ACE makes many root signatures; the others are none of the scene check's business).
inline bool scene_candidate(const RootLayout& l) {
    for (const Param& p : l.params)
        if (p.kind == Kind::Table)
            for (const Range& r : p.ranges)
                if (r.space == kBindlessSpace)
                    return true;
    return false;
}

// "" when `l` is ACE's scene root signature as the replays bind it, else what differs.
inline std::string scene_mismatch(const RootLayout& l) {
    static const Expect kScene[] = {{0, Kind::Cbv}, {1, Kind::Cbv}, {4, Kind::Table}, {kBindlessRoot, Kind::Table}};
    for (const Expect& e : kScene)
        if (std::string why = param_mismatch(l, e); !why.empty())
            return why;
    const Param& t = l.params[kBindlessRoot];
    char text[200];
    if (t.ranges.empty())
        return "root 18: an empty table, the bindless range expected";
    const Range& r = t.ranges[0];
    const bool atStart = r.offset == 0 || r.offset == D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    if (r.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || r.space != kBindlessSpace || r.count != kBindlessDescriptors || !atStart) {
        std::snprintf(text, sizeof(text),
                      "root 18's first range: %s x %u in space %u at offset %u, %u SRVs in space %u at the table's start "
                      "expected",
                      r.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? "SRV" : r.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? "UAV"
                      : r.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV ? "CBV" : "sampler",
                      r.count, r.space, r.offset, kBindlessDescriptors, kBindlessSpace);
        return text;
    }
    return {};
}

// ---- pass_layout ----------------------------------------------------------------------------------------------------

// The root parameters the replays (and the live periphery's patches of ACE's own lists) set on the root signature of
// each pass kind (replay_probe.cpp pso_kind numbers), from their Set*Root* calls. Kinds the replays only re-emit as
// ACE recorded them, or only resize (dispatch counts), bind nothing of their own and have none.
inline std::vector<Expect> pass_expectations(int kind) {
    using K = Kind;
    const auto tables = [](std::vector<Expect> v, UINT from, UINT to) {
        for (UINT i = from; i <= to; ++i)
            v.push_back({i, K::Table});
        return v;
    };
    switch (kind) {
    case 1: return {{0, K::Constants, 20}, {1, K::Table}};                       // tileFrustums
    case 2: return tables({{0, K::Cbv}}, 1, 6);                                  // tiledCulling
    case 3: return tables({{0, K::Cbv}}, 1, 5);                                  // volumetricFogLightInjection
    case 4: return tables({{0, K::Cbv}}, 1, 2);                                  // volumetricFogScatter
    case 5: return {{0, K::Table}, {1, K::Table}, {2, K::Cbv}};                  // normalReconstructionViewSpace
    case 6: return tables({{5, K::Cbv}}, 0, 4);                                  // deferredShadows (graphics)
    case 8: return {{0, K::Constants, 8}, {1, K::Table}, {2, K::Table}};         // atmosphericScatteringUpscaling
    case 9: return tables({{6, K::Cbv}}, 0, 5);                                  // tonemap (graphics)
    case 10: return {{0, K::Constants, 8}, {1, K::Table}};                       // fxaa (graphics)
    case 12: return tables({{0, K::Cbv}}, 1, 4);                                 // VelocityAndDepthPacking
    case 13: return {{0, K::Constants, 1}, {1, K::Table}, {2, K::Table}};        // contrastAdaptiveSharpen
    case 14: return tables({}, 0, 1);                                            // resolveDepthCompute
    case 15: return tables({}, 0, 3);                                            // resolveDepthVelocityCompute
    case 16: return tables({{6, K::Cbv}}, 0, 5);                                 // vrAntialiasing
    case 17: return tables({{0, K::Cbv}, {1, K::Cbv}}, 2, 8);                    // atmosphericScattering
    case 18: return {{4, K::Cbv}};                                               // histogram
    case 19: return {{3, K::Cbv}};                                               // histogramAverage
    case 25: case 26: return tables({{0, K::Constants, 52}}, 1, 7);              // InstanceVisibilityInstanceCull(...)
    case 27: return tables({}, 0, 3);                                            // InstanceVisibilityFinalizeDrawCommands
    default: return {};
    }
}

// The pass kinds (replay_probe.cpp pso_kind) by pipeline debug name: the one list of them.
struct PassName {
    const wchar_t* name;
    int kind;
};
inline constexpr PassName kPassNames[] = {{L"tileFrustums", 1},
                                          {L"tiledCulling", 2},
                                          {L"volumetricFogLightInjection", 3},
                                          {L"volumetricFogScatter", 4},
                                          {L"normalReconstructionViewSpace", 5},
                                          {L"deferredShadows", 6},
                                          {L"oitComposite", 7},
                                          {L"atmosphericScatteringUpscaling", 8},
                                          {L"tonemap", 9},
                                          {L"fxaa", 10},
                                          {L"gaussianBlur3x3Float4", 11},
                                          {L"VelocityAndDepthPacking", 12},
                                          {L"contrastAdaptiveSharpen", 13},
                                          {L"resolveDepthCompute", 14},
                                          {L"resolveDepthVelocityCompute", 15},
                                          {L"vrAntialiasing", 16},  // (and its variants by MSAA level, by prefix)
                                          {L"atmosphericScattering", 17},
                                          {L"histogram", 18},
                                          {L"histogramAverage", 19},
                                          {L"gaussianBlur3x3Float3", 20},
                                          {L"veilLumaDownsample", 21},
                                          {L"veilDownsample", 22},
                                          {L"veilUpsample", 23},
                                          {L"hiZGeneration", 24},
                                          {L"InstanceVisibilityInstanceCull", 25},
                                          {L"InstanceVisibilityInstanceCullForDirectionalShadowDepth", 26},
                                          {L"InstanceVisibilityFinalizeDrawCommands", 27}};

// The pass kind of a pipeline by its debug name; 0 for none of them.
inline int pass_kind_of_name(const wchar_t* name) {
    if (!name || !name[0]) return 0;
    for (const auto& n : kPassNames)
        if (std::wcscmp(name, n.name) == 0) return n.kind;
    return std::wcsncmp(name, L"vrAntialiasing", 14) == 0 ? 16 : 0;
}

// A pass kind's pipeline name, for log lines: "none" for 0, "unknown" for a kind not in the list.
inline const wchar_t* pass_name_of_kind(int kind) {
    if (kind == 0) return L"none";
    for (const auto& n : kPassNames)
        if (n.kind == kind) return n.name;
    return L"unknown";
}

// "pass kind 5 (normalReconstructionViewSpace)": a kind as log lines name it (the names are ASCII).
inline std::string pass_label(int kind) {
    std::string s = "pass kind " + std::to_string(kind) + " (";
    for (const wchar_t* c = pass_name_of_kind(kind); *c; ++c) s.push_back(static_cast<char>(*c));
    return s + ")";
}

// A pass whose pass_layout mismatches is quarantined for the session (recon: ace/replay-self-repair-design). Optional:
// only that step is skipped (the pass left as ACE made it), the focus views stay. Every other kind is must-have: the
// focus views go off for the session, as a failed fingerprint does (a missing step is a wrong focus image).
//   25, 26, 27  instance visibility (focus culling, performance only): without this frame's culling the focus replays
//               draw whole with ACE's eye buffers, as every frame before culling is ready (replay_focus.cpp).
// Must-have, though some look cosmetic:
//   10 fxaa             the focus post is replayed through it; its fxaa-less path is for menus, where the game's own
//                       tonemap writes the final image (its output encoding with fxaa after it is not proven the same).
//   13 CAS, 18/19 histogram  the live periphery limits them to the region in use: left whole, CAS writes invalid values
//                       outside it (bloom spreads them) and the histogram meters stale pixels (the exposure).
//   1-6, 8, 9, 12, 14-17 lighting, fog, atmosphere, tonemap, depth resolves, velocity packing, MSAA's antialiasing.
// (7, 11, 20-24 have no expectations: pass_layout never fails them.)
inline bool pass_optional(int kind) {
    return kind >= 25 && kind <= 27;
}

// [experiment] ace_fingerprint_quarantine=<pass name or kind> (a test): that pass kind's pass_layout acts as mismatched
// (quarantine, never remembered); 0 for none or an unknown pass.
inline int parse_forced_pass(const wchar_t* text) {
    if (!text || !text[0]) return 0;
    wchar_t* end = nullptr;
    const long n = std::wcstol(text, &end, 10);
    if (end && *end == 0)
        return n > 0 && n < 32 && std::wcscmp(pass_name_of_kind(static_cast<int>(n)), L"unknown") != 0
                   ? static_cast<int>(n)
                   : 0;
    return pass_kind_of_name(text);
}

// "" when pass `kind`'s root signature `l` takes what the replays bind on it, else what differs.
inline std::string pass_mismatch(int kind, const RootLayout& l) {
    for (const Expect& e : pass_expectations(kind))
        if (std::string why = param_mismatch(l, e); !why.empty())
            return why;
    return {};
}

// ---- The gate -------------------------------------------------------------------------------------------------------

enum class State : uint8_t { Unknown, Ok, Failed };

// The fingerprints' results so far. Open (the API path may record and bind) once exe, stereo_flag and
// scene_root_signature are Ok and none has failed; pass_layout is checked pass by pass while open, and a failure of any
// recorded here closes it for good (an optional pass's mismatch is quarantined by the caller, not recorded).
struct Gate {
    State state[kCount] = {};
    std::string detail[kCount];

    // False when it was already decided (the first result of a fingerprint stands; a failure is never undone).
    bool set(int id, bool ok, std::string why = {}) {
        if (id < 0 || id >= kCount || state[id] == State::Failed || (state[id] == State::Ok && ok))
            return false;
        state[id] = ok ? State::Ok : State::Failed;
        detail[id] = std::move(why);
        return true;
    }
    bool closed() const {
        for (State s : state)
            if (s == State::Failed)
                return true;
        return false;
    }
    bool open() const {
        return !closed() && state[kExe] == State::Ok && state[kStereoFlag] == State::Ok &&
               state[kSceneRootSignature] == State::Ok;
    }
    // The first failed fingerprint, -1 for none.
    int failed() const {
        for (int id = 0; id < kCount; ++id)
            if (state[id] == State::Failed)
                return id;
        return -1;
    }
};

}  // namespace simqvfr::ace_fp
