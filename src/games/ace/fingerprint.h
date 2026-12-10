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
//                         first dispatch or draw, before anything of ours is bound on that root signature.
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

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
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
inline constexpr int kRevision = 4;  // 4: pass_constants (ACE 0.10 moved renderPassData's rows). 3: ACE 0.10 single_pass_stereo as a VR video setting (stereo_flag). 2: root 5 is not the scene's (a table there; deferredShadows' root 5 is pass_layout's)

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
// closes it for good.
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
