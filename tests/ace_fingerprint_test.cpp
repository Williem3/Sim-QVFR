// Offline check of ACE's fingerprints (games/ace/fingerprint.h, fingerprint_gate.h): the matcher on root signature layouts
// as ACE's scene and pass root signatures are laid out, each kind of mismatch, and the gate: pending until every
// fingerprint is known, open when they match, closed (the API path off, a notice) when one fails, and a build Sim-QVFR
// was tested on trusting itself over a wrong expectation; a mismatching pass quarantined on its own, and a failure
// remembered only after two launches in a row. Root signatures are serialized here as ACE's would be and read
// back through D3D12's deserializer (no device: the root signature pointers are only names).
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "games/ace/fingerprint.h"
#include "games/ace/fingerprint_gate.h"
#include "games/ace/replay_rest.h"
#include "games/ace/vr_settings.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
using namespace simqvfr;
using ace_fp::Kind;

namespace {

// A root signature description to build up: parameter i, then serialized as version 1.1.
struct RootDesc {
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges;  // per parameter (tables)

    RootDesc& cbv(UINT reg, UINT space = 0) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p.Descriptor = {reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        params.push_back(p);
        ranges.emplace_back();
        return *this;
    }
    RootDesc& constants(UINT count, UINT reg = 0) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p.Constants = {reg, 0, count};
        params.push_back(p);
        ranges.emplace_back();
        return *this;
    }
    RootDesc& table(D3D12_DESCRIPTOR_RANGE_TYPE type, UINT count, UINT reg, UINT space,
                    UINT offset = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND) {
        D3D12_ROOT_PARAMETER1 p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params.push_back(p);
        ranges.push_back({{type, count, reg, space, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, offset}});
        return *this;
    }
    RootDesc& srv_table(UINT reg = 0, UINT space = 0) { return table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, reg, space); }

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc() {
        for (size_t i = 0; i < params.size(); ++i)
            if (params[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
                params[i].DescriptorTable = {static_cast<UINT>(ranges[i].size()), ranges[i].data()};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        d.Desc_1_1 = {static_cast<UINT>(params.size()), params.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        return d;
    }
    ace_fp::RootLayout layout() { return ace_fp::layout_of(desc()); }
    ComPtr<ID3DBlob> blob() {
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC d = desc();
        ComPtr<ID3DBlob> out, errors;
        if (FAILED(D3D12SerializeVersionedRootSignature(&d, &out, &errors)))
            std::printf("serialize failed: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
        return out;
    }
};

// ACE's scene root signature as the replays bind it (its layout: 22 parameters, root 5 a table): root 0/1
// CBVs, 2-3 tables, 4 the sky's table, more tables to 17, root 18 the bindless range (131,072 SRVs in space 45) and a UAV range after it, then one more.
RootDesc scene() {
    RootDesc r;
    r.cbv(0).cbv(1).srv_table(0).srv_table(1).table(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 10, 3, 0).srv_table(5);
    for (UINT i = 6; i < 18; ++i)
        r.srv_table(i);
    r.table(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, ace_fp::kBindlessDescriptors, 0, ace_fp::kBindlessSpace, 0);
    r.ranges.back().push_back({D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 8, 0, 20, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE,
                               D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});
    r.srv_table(30);
    return r;
}

// tiledCulling's (pass kind 2): a CBV and six tables.
RootDesc tiled_culling() {
    RootDesc r;
    r.cbv(0);
    for (UINT i = 0; i < 6; ++i)
        r.srv_table(i);
    return r;
}

ID3D12RootSignature* fake_root(uintptr_t n) { return reinterpret_cast<ID3D12RootSignature*>(0x10000 + n * 0x100); }

void created(ID3D12RootSignature* root, RootDesc r) {
    ComPtr<ID3DBlob> b = r.blob();
    if (b)
        ace_fingerprint_root_created(root, b->GetBufferPointer(), b->GetBufferSize());
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    SetEnvironmentVariableW(L"SIM_QVFR_LOG", temp_path(L"simqvfr-ace-fingerprint-test.log").c_str());

    // ---- Names and the forced-failure switch
    check(ace_fp::parse_forced(L"stereo_flag") == ace_fp::kStereoFlag &&
              ace_fp::parse_forced(L"Scene_Root_Signature") == ace_fp::kSceneRootSignature &&
              ace_fp::parse_forced(L"pass_layout") == ace_fp::kPassLayout && ace_fp::parse_forced(L"exe") == ace_fp::kExe &&
              ace_fp::parse_forced(L"") == -1 && ace_fp::parse_forced(L"scene") == -1 && ace_fp::parse_forced(nullptr) == -1,
          "names: each fingerprint by its name in any case; a part of one, an empty or no text is none");

    // ---- scene_root_signature: the layout
    {
        ace_fp::RootLayout l = scene().layout();
        check(l.params.size() == 20 && l.params[1].kind == Kind::Cbv && l.params[4].kind == Kind::Table &&
                  l.params[18].ranges.size() == 2 && l.params[18].ranges[0].count == ace_fp::kBindlessDescriptors,
              "layout: read from a 1.1 description, parameters and table ranges as declared");
        check(ace_fp::scene_candidate(l) && ace_fp::scene_mismatch(l).empty(), "scene: ACE's scene layout matches");
        RootDesc v10 = scene();  // the same as version 1.0
        std::vector<D3D12_ROOT_PARAMETER> p0(v10.params.size());
        std::vector<std::vector<D3D12_DESCRIPTOR_RANGE>> r0(v10.params.size());
        for (size_t i = 0; i < p0.size(); ++i) {
            p0[i].ParameterType = v10.params[i].ParameterType;
            if (p0[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
                for (const auto& r : v10.ranges[i])
                    r0[i].push_back({r.RangeType, r.NumDescriptors, r.BaseShaderRegister, r.RegisterSpace,
                                     r.OffsetInDescriptorsFromTableStart});
                p0[i].DescriptorTable = {static_cast<UINT>(r0[i].size()), r0[i].data()};
            } else if (p0[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV) {
                p0[i].Descriptor = {v10.params[i].Descriptor.ShaderRegister, v10.params[i].Descriptor.RegisterSpace};
            }
        }
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d0{};
        d0.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d0.Desc_1_0 = {static_cast<UINT>(p0.size()), p0.data(), 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        check(ace_fp::scene_mismatch(ace_fp::layout_of(d0)).empty(), "scene: a version 1.0 description reads the same");

        RootDesc a = scene();
        a.params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        a.params[1].Constants = {1, 0, 4};
        const std::string whyA = ace_fp::scene_mismatch(a.layout());
        check(whyA.find("root 1: root constants, a CBV expected") != std::string::npos,
              "scene mismatch: the pass constants' root no longer a CBV (named in the reason)");
        RootDesc b = scene();
        b.ranges[18][0].NumDescriptors = 65536;
        check(ace_fp::scene_candidate(b.layout()) && ace_fp::scene_mismatch(b.layout()).find("65536") != std::string::npos,
              "scene mismatch: a smaller bindless range (our descriptors would land inside ACE's)");
        RootDesc c = scene();
        c.ranges[18][0].OffsetInDescriptorsFromTableStart = 1000;
        check(!ace_fp::scene_mismatch(c.layout()).empty(), "scene mismatch: the bindless range not at the table's start");
        RootDesc d = scene();
        d.ranges[18][0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        check(!ace_fp::scene_mismatch(d.layout()).empty(), "scene mismatch: the bindless range of UAVs, not SRVs");
        RootDesc e = scene();
        e.params[4] = e.params[0];  // root 4 a CBV
        e.ranges[4].clear();
        check(ace_fp::scene_mismatch(e.layout()).find("root 4") != std::string::npos,
              "scene mismatch: the sky's root 4 no longer a table");
        RootDesc f = scene();
        f.params.resize(17);
        f.ranges.resize(17);
        check(!ace_fp::scene_candidate(f.layout()) && ace_fp::scene_mismatch(f.layout()).find("missing") != std::string::npos,
              "scene mismatch: too few parameters (no root 18): not a candidate either");
        RootDesc g = scene();
        g.ranges[18][0].RegisterSpace = 44;
        check(!ace_fp::scene_candidate(g.layout()), "scene: a table in another space is not the scene's candidate");
        check(!ace_fp::scene_candidate(tiled_culling().layout()), "scene: a pass's root signature is not a candidate");
    }

    // ---- pass_layout
    {
        check(ace_fp::pass_mismatch(2, tiled_culling().layout()).empty(), "pass: tiledCulling's layout matches");
        RootDesc a = tiled_culling();
        a.params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        a.ranges[0] = {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE,
                        D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND}};
        check(ace_fp::pass_mismatch(2, a.layout()).find("root 0: a descriptor table, a CBV expected") != std::string::npos,
              "pass mismatch: tiledCulling's constants moved into a table");
        RootDesc b = tiled_culling();
        b.params.resize(5);
        b.ranges.resize(5);
        check(ace_fp::pass_mismatch(2, b.layout()).find("root 5: missing") != std::string::npos,
              "pass mismatch: fewer tables than the replay binds");
        RootDesc cull;
        cull.constants(40);
        for (int i = 0; i < 7; ++i)
            cull.srv_table(i);
        check(ace_fp::pass_mismatch(25, cull.layout()).find("at least 52") != std::string::npos,
              "pass mismatch: the visibility pass's root constants fewer than the 52 the replay sets");
        cull.params[0].Constants.Num32BitValues = 52;
        check(ace_fp::pass_mismatch(25, cull.layout()).empty() && ace_fp::pass_mismatch(26, cull.layout()).empty(),
              "pass: the instance visibility passes' layout matches");
        check(ace_fp::pass_expectations(11).empty() && ace_fp::pass_mismatch(11, RootDesc().layout()).empty() &&
                  ace_fp::pass_expectations(0).empty(),
              "pass: kinds the replay binds nothing on have no expectations");
        for (int kind = 1; kind <= 27; ++kind)  // every expectation's parameter within a root signature's 64 DWORDs
            for (const ace_fp::Expect& x : ace_fp::pass_expectations(kind))
                if (x.index >= 64)
                    check(false, "pass: an expectation beyond any root signature");
    }

    // ---- The gate (pure)
    {
        ace_fp::Gate g;
        check(!g.open() && !g.closed() && g.failed() == -1, "gate: pending at first");
        g.set(ace_fp::kExe, true);
        g.set(ace_fp::kStereoFlag, true);
        check(!g.open() && !g.closed(), "gate: still pending without scene_root_signature");
        g.set(ace_fp::kSceneRootSignature, true);
        check(g.open(), "gate: open once exe, stereo_flag and scene_root_signature are OK");
        check(g.set(ace_fp::kPassLayout, false, "x") && g.closed() && !g.open() && g.failed() == ace_fp::kPassLayout,
              "gate: a failure closes it");
        check(!g.set(ace_fp::kPassLayout, true) && g.closed(), "gate: a failure is never undone");
    }

    // ---- The gate at run time: an unverified build
    {
        ace_fingerprints_reset_for_tests(false);
        check(!ace_fingerprints_open() && !ace_fingerprints_closed() && !ace_fingerprint_pass(2, fake_root(1)),
              "run: pending until ACE's scene root signature is made; nothing bound meanwhile");
        created(fake_root(1), tiled_culling());  // not a candidate
        RootDesc wrong = scene();
        wrong.ranges[18][0].NumDescriptors = 65536;
        created(fake_root(2), wrong);  // a candidate that doesn't match: noted, still pending
        check(!ace_fingerprints_open() && !ace_fingerprints_closed() && !ace_fingerprint_scene_root(fake_root(2)),
              "run: a mismatching candidate alone neither opens nor closes the gate");
        created(fake_root(3), scene());
        check(ace_fingerprints_open() && ace_fingerprint_scene_root(fake_root(3)) && !ace_fingerprint_scene_root(fake_root(2)),
              "run: the scene root signature made: open; only it is taken as the scene's");
        check(ace_fingerprint_pass(2, fake_root(1)) && ace_fingerprint_pass(2, fake_root(1)) &&
                  ace_fingerprint_pass(11, fake_root(1)) && ace_fingerprint_pass(2, fake_root(99)),
              "run: a pass whose layout matches may be bound (asked again: the same); a root made before the hook too");
        RootDesc bad = tiled_culling();
        bad.params.resize(3);
        bad.ranges.resize(3);
        created(fake_root(4), bad);
        check(!ace_fingerprints_take_notice(), "run: no notice while open");
        check(!ace_fingerprint_pass(2, fake_root(4)) && ace_fingerprints_closed() && !ace_fingerprints_open(),
              "run: a pass whose layout doesn't match: refused, the gate closed");
        check(ace_fingerprints_take_notice() && !ace_fingerprints_take_notice(), "run: the notice once after it closed");
        check(!ace_fingerprint_pass(2, fake_root(1)), "run: once closed, no pass may be bound");

        ace_fingerprints_reset_for_tests(false);
        created(fake_root(2), wrong);
        ace_fingerprints_frame_end(899);
        check(!ace_fingerprints_closed(), "run: the scene root signature waited for");
        ace_fingerprints_frame_end(900);
        check(ace_fingerprints_closed() && ace_fingerprints_take_notice(),
              "run: no scene root signature that matches in 900 frames: closed, with the notice");

        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(3), tiled_culling());  // the address made again, as another root signature
        check(!ace_fingerprint_scene_root(fake_root(3)), "run: an address made again as another layout is no longer the scene's");

        ace_fingerprints_reset_for_tests(false, ace_fp::kStereoFlag);
        created(fake_root(3), scene());
        check(ace_fingerprints_closed() && !ace_fingerprints_open(), "run: a failed stereo_flag keeps it closed");
    }

    // ---- pass_layout after the game made its pipelines again (a display settings change reloads its PSO cache)
    {
        RootDesc normals;  // normalReconstructionViewSpace's (pass kind 5): two tables and a CBV
        normals.srv_table(0).srv_table(1).cbv(0);

        // A first failure of a kind is about the build: counted for an unverified exe (remembered on the 2nd in a row).
        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(10), tiled_culling());
        check(!ace_fingerprint_pass(5, fake_root(10)) && ace_fingerprints_closed() &&
                  ace_fingerprints_last_failure_remembered_for_tests(),
              "relaunch: a kind's first check failing is remembered for the exe");

        // A kind that passed, then fails on another root signature: off for this launch, not remembered.
        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(11), normals);
        created(fake_root(10), tiled_culling());
        check(ace_fingerprint_pass(5, fake_root(11)), "relaunch: kind 5 passes on its own root signature");
        check(!ace_fingerprint_pass(5, fake_root(10)) && ace_fingerprints_closed() &&
                  !ace_fingerprints_last_failure_remembered_for_tests(),
              "relaunch: kind 5 failing after it passed: the API path off for this launch, nothing remembered");

        // A stale label (a compute pipeline made at a freed kind-5 pipeline's address, its name tiledCulling's): the
        // name read again, the kind replaced, no failure.
        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(11), normals);
        created(fake_root(10), tiled_culling());
        check(ace_fingerprint_pass(5, fake_root(11)), "stale label: kind 5 passes first");
        const auto named_as = [](void* ctx) {
            int* n = static_cast<int*>(ctx);
            ++n[0];
            return n[1];
        };
        int ctx[2] = {0, 2};
        int kind = 5;
        check(ace_fingerprint_pass_labelled(kind, fake_root(10), named_as, ctx) && kind == 2 && ctx[0] == 1 &&
                  ace_fingerprints_open(),
              "stale label: the pipeline now named tiledCulling: checked as kind 2, which fits; the gate stays open");
        ctx[1] = 0;
        kind = 5;
        created(fake_root(12), RootDesc().constants(4));
        check(ace_fingerprint_pass_labelled(kind, fake_root(12), named_as, ctx) && kind == 0 && ace_fingerprints_open(),
              "stale label: a pipeline the replays don't know by name: no kind, nothing checked");
        kind = 2;
        check(ace_fingerprint_pass_labelled(kind, fake_root(10), named_as, ctx) && ctx[0] == 2,
              "stale label: a fitting pass never reads the name again");
        ctx[1] = 5;
        kind = 5;
        check(!ace_fingerprint_pass_labelled(kind, fake_root(12), named_as, ctx) && kind == 5 &&
                  ace_fingerprints_closed() && !ace_fingerprints_last_failure_remembered_for_tests(),
              "stale label: the name still kind 5's: a real mismatch (off), not remembered (kind 5 passed earlier)");

        check(ace_fp::pass_kind_of_name(L"normalReconstructionViewSpace") == 5 &&
                  ace_fp::pass_kind_of_name(L"tiledCulling") == 2 &&
                  ace_fp::pass_kind_of_name(L"vrAntialiasing4x") == 16 &&
                  ace_fp::pass_kind_of_name(L"histogramAverage") == 19 &&
                  ace_fp::pass_kind_of_name(L"histogram") == 18 &&
                  ace_fp::pass_kind_of_name(L"InstanceVisibilityFinalizeDrawCommands") == 27 &&
                  ace_fp::pass_kind_of_name(L"tiledCullingX") == 0 && ace_fp::pass_kind_of_name(L"") == 0 &&
                  ace_fp::pass_kind_of_name(nullptr) == 0,
              "names: pass kinds by pipeline name (exact; vrAntialiasing by prefix)");

        bool roundTrip = true;
        for (const auto& n : ace_fp::kPassNames)
            roundTrip = roundTrip && ace_fp::pass_kind_of_name(ace_fp::pass_name_of_kind(n.kind)) == n.kind;
        check(roundTrip && std::wstring(ace_fp::pass_name_of_kind(0)) == L"none" &&
                  std::wstring(ace_fp::pass_name_of_kind(99)) == L"unknown" &&
                  ace_fp::pass_label(5) == "pass kind 5 (normalReconstructionViewSpace)",
              "names: every kind's name from the one table maps back to its kind; log labels carry the name");
    }

    // ---- A failure remembered for the exe (ace-fingerprints.ini) holds only for the revision that found it
    {
        wchar_t which[64];
        const std::wstring now = std::to_wstring(ace_fp::kRevision) + L" pass_layout";
        check(ace_fp::kRevision >= 5, "remembered: revision 5 or later (4 remembered false pass_layout failures)");
        check(ace_fp::remembered_this_revision(now.c_str(), which) && std::wstring(which) == L"pass_layout",
              "remembered: a line of this revision is honoured");
        check(!ace_fp::remembered_this_revision(L"4 pass_layout", which) &&
                  !ace_fp::remembered_this_revision(L"3 scene_root_signature", which),
              "remembered: a line of an older revision (4's false pass_layout failure) is ignored");
        check(!ace_fp::remembered_this_revision(L"", which) && !ace_fp::remembered_this_revision(nullptr, which) &&
                  !ace_fp::remembered_this_revision(L"garbage", which),
              "remembered: an empty or broken line is ignored");
    }

    // ---- A pass that mismatches is quarantined on its own: optional ones skipped, must-have ones off for the session
    {
        RootDesc normals;  // normalReconstructionViewSpace's (pass kind 5)
        normals.srv_table(0).srv_table(1).cbv(0);
        RootDesc cullBad;  // InstanceVisibilityInstanceCull's with fewer root constants than the 52 the replay sets
        cullBad.constants(40);
        RootDesc cullGood;
        cullGood.constants(52);
        for (int i = 0; i < 7; ++i) {
            cullBad.srv_table(i);
            cullGood.srv_table(i);
        }
        RootDesc finalize;  // InstanceVisibilityFinalizeDrawCommands's: four tables
        for (int i = 0; i < 4; ++i) finalize.srv_table(i);

        check(ace_fp::pass_optional(25) && ace_fp::pass_optional(26) && ace_fp::pass_optional(27) &&
                  !ace_fp::pass_optional(2) && !ace_fp::pass_optional(10) && !ace_fp::pass_optional(13) &&
                  !ace_fp::pass_optional(18) && !ace_fp::pass_optional(0),
              "quarantine: focus culling is optional; lighting, fxaa, CAS and the histogram are must-have");

        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(10), tiled_culling());
        created(fake_root(20), cullBad);
        created(fake_root(21), finalize);
        created(fake_root(22), cullGood);
        check(
            !ace_fingerprint_pass(25, fake_root(20)) && ace_fingerprints_open() && !ace_fingerprints_closed() &&
                !ace_fingerprints_take_notice() && !ace_fingerprints_last_failure_remembered_for_tests() &&
                ace_fingerprints_memory_for_tests().empty(),
            "quarantine: an optional pass that mismatches is refused; the gate stays open, no notice, nothing counted");
        check(ace_fingerprint_pass(2, fake_root(10)) && ace_fingerprint_pass(27, fake_root(21)),
              "quarantine: the other passes still bind (only the quarantined step is skipped)");
        check(!ace_fingerprint_pass(25, fake_root(22)),
              "quarantine: the kind stays quarantined for the session, whatever root signature it comes with");
        ace_fingerprint_pass_new_pipeline(2);  // (another kind's new pipeline lifts nothing)
        check(!ace_fingerprint_pass(25, fake_root(22)), "quarantine: a new pipeline of another kind lifts nothing");
        ace_fingerprint_pass_new_pipeline(25);
        check(ace_fingerprint_pass(25, fake_root(22)) && ace_fingerprints_open(),
              "quarantine: a new pipeline of the kind (a reload): checked again, and it fits now");
        ace_fingerprint_pass_new_pipeline(25);  // not quarantined: nothing to lift
        check(!ace_fingerprint_pass(26, fake_root(20)) && ace_fingerprints_open(),
              "quarantine: another optional kind on a mismatching root signature: quarantined too, still open");

        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(10), tiled_culling());
        created(fake_root(20), cullBad);
        check(!ace_fingerprint_pass(5, fake_root(10)) && ace_fingerprints_closed() && ace_fingerprints_take_notice(),
              "quarantine: a must-have pass that mismatches: the focus views off for the session, with the notice");
        ace_fingerprint_pass_new_pipeline(5);
        check(!ace_fingerprint_pass(5, fake_root(10)) && ace_fingerprints_closed(),
              "quarantine: a must-have pass's new pipeline does not reopen the session");

        // [experiment] ace_fingerprint_quarantine: an optional kind skipped, a must-have one off; neither counted.
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(L"", 25);
        created(fake_root(3), scene());
        created(fake_root(22), cullGood);
        check(!ace_fingerprint_pass(25, fake_root(22)) && ace_fingerprints_open() &&
                  ace_fingerprints_memory_for_tests().empty(),
              "quarantine forced: an optional kind skipped though its layout fits; open, nothing counted");
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(L"", 5);
        created(fake_root(3), scene());
        created(fake_root(11), normals);
        check(!ace_fingerprint_pass(5, fake_root(11)) && ace_fingerprints_closed() &&
                  !ace_fingerprints_last_failure_remembered_for_tests() && ace_fingerprints_memory_for_tests().empty(),
              "quarantine forced: a must-have kind turns the path off, never counted");
        check(ace_fp::parse_forced_pass(L"InstanceVisibilityInstanceCull") == 25 &&
                  ace_fp::parse_forced_pass(L"5") == 5 && ace_fp::parse_forced_pass(L"vrAntialiasing2x") == 16 &&
                  ace_fp::parse_forced_pass(L"99") == 0 && ace_fp::parse_forced_pass(L"0") == 0 &&
                  ace_fp::parse_forced_pass(L"nothing") == 0 && ace_fp::parse_forced_pass(L"") == 0 &&
                  ace_fp::parse_forced_pass(nullptr) == 0,
              "quarantine forced: the pass by its name or kind; an unknown one is none");
    }

    // ---- A failure is remembered after two launches in a row; a passing launch clears it; 7 days expire it
    {
        const long long now = static_cast<long long>(_time64(nullptr));
        const long long day = ace_fp::kSecondsPerDay;
        const std::wstring rev = std::to_wstring(ace_fp::kRevision);
        const auto line = [&](const wchar_t* which, int count, long long at, int kind) {
            return rev + L" " + which + L" " + std::to_wstring(count) + L" " + std::to_wstring(at) + L" " +
                   std::to_wstring(kind);
        };
        ace_fp::Memory m;
        check(ace_fp::parse_memory(line(L"pass_layout", 1, now, 5).c_str(), m) && m.count == 1 && m.kind == 5 &&
                  m.at == now && std::wstring(m.which) == L"pass_layout" &&
                  ace_fp::format_memory(m) == line(L"pass_layout", 1, now, 5),
              "memory: the new line parses and formats back the same");
        check(!ace_fp::parse_memory(L"5 pass_layout", m) && !ace_fp::parse_memory(L"", m) &&
                  !ace_fp::parse_memory(nullptr, m) && !ace_fp::parse_memory(L"5 pass_layout 0 1 0", m),
              "memory: an old-format, empty or zero-count line is not a new one");
        const auto recalled = [&](const std::wstring& text) {
            ace_fp::Memory stored;
            ace_fp::parse_memory(text.c_str(), stored);
            return ace_fp::recall(stored, now);
        };
        check(recalled(line(L"stereo_flag", 1, now, 0)) == ace_fp::Recall::Counted &&
                  recalled(line(L"stereo_flag", 2, now - day, 0)) == ace_fp::Recall::Honoured,
              "memory: one failure is only counted; two launches in a row are honoured");
        check(recalled(line(L"stereo_flag", 2, now - 8 * day, 0)) == ace_fp::Recall::Expired &&
                  recalled(line(L"stereo_flag", 2, now - 6 * day, 0)) == ace_fp::Recall::Honoured &&
                  recalled(line(L"stereo_flag", 2, now + 3 * day, 0)) == ace_fp::Recall::Expired,
              "memory: older than 7 days (or dated days ahead: a clock set back) is ignored");
        const std::wstring older =
            std::to_wstring(ace_fp::kRevision - 1) + L" stereo_flag 2 " + std::to_wstring(now) + L" 0";
        check(recalled(older) == ace_fp::Recall::None, "memory: a line of another revision is ignored");
        const std::wstring oldLine = rev + L" pass_layout";
        check(ace_fp::memory_from_old_line(oldLine.c_str(), now, m) && m.count == 1 &&
                  ace_fp::recall(m, now) == ace_fp::Recall::Counted &&
                  !ace_fp::memory_from_old_line(L"4 pass_layout", now, m),
              "memory: an old-format line of this revision counts as one failure (not honoured); an older one is "
              "ignored");

        ace_fp::Memory prior;
        ace_fp::parse_memory(line(L"pass_layout", 1, now - day, 5).c_str(), prior);
        check(ace_fp::after_failure(prior, "pass_layout", 5, now).count == 2 &&
                  ace_fp::after_failure(prior, "pass_layout", 2, now).count == 1 &&
                  ace_fp::after_failure(prior, "stereo_flag", 0, now).count == 1 &&
                  ace_fp::after_failure(ace_fp::Memory{}, "pass_layout", 5, now).count == 1,
              "memory: the same failure again is 2 in a row; another pass or fingerprint starts again at 1");
        ace_fp::parse_memory(line(L"pass_layout", 1, now - 8 * day, 5).c_str(), prior);
        check(ace_fp::after_failure(prior, "pass_layout", 5, now).count == 1,
              "memory: the same failure after an expired one starts again at 1");

        // The gate: a first failure counted, the same one in the next launch remembered.
        ace_fingerprints_reset_for_tests(false);
        created(fake_root(3), scene());
        created(fake_root(10), tiled_culling());
        check(!ace_fingerprint_pass(5, fake_root(10)) &&
                  ace_fp::parse_memory(ace_fingerprints_memory_for_tests().c_str(), m) && m.count == 1 && m.kind == 5 &&
                  ace_fp::recall(m, now) == ace_fp::Recall::Counted,
              "memory run: a must-have pass's first failure: failure 1 of 2, not honoured at the next start");
        const std::wstring first = ace_fingerprints_memory_for_tests();
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(first.c_str());
        created(fake_root(3), scene());
        created(fake_root(10), tiled_culling());
        check(!ace_fingerprint_pass(5, fake_root(10)) &&
                  ace_fp::parse_memory(ace_fingerprints_memory_for_tests().c_str(), m) && m.count == 2 &&
                  ace_fp::recall(m, now) == ace_fp::Recall::Honoured,
              "memory run: the same failure in the next launch: remembered (honoured at the following start)");

        // A passing launch clears a stored failure; one of a pass only once that pass passed too.
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(line(L"stereo_flag", 1, now, 0).c_str());
        created(fake_root(3), scene());
        ace_fingerprint_pass_constants(true, "test");
        check(ace_fingerprints_memory_for_tests().empty(),
              "memory run: a launch whose fingerprints all pass clears it");
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(line(L"pass_layout", 1, now, 5).c_str());
        RootDesc normals;
        normals.srv_table(0).srv_table(1).cbv(0);
        created(fake_root(3), scene());
        created(fake_root(11), normals);
        ace_fingerprint_pass_constants(true, "test");
        check(!ace_fingerprints_memory_for_tests().empty(),
              "memory run: a pass's stored failure is kept until that pass ran and passed");
        check(ace_fingerprint_pass(5, fake_root(11)) && ace_fingerprints_memory_for_tests().empty(),
              "memory run: ...then cleared");
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(line(L"stereo_flag", 1, now, 0).c_str());
        created(fake_root(3), scene());
        ace_fingerprint_pass_constants(false, "test");
        check(!ace_fingerprints_memory_for_tests().empty(), "memory run: a launch that failed clears nothing");
        ace_fingerprints_reset_for_tests(false);
        ace_fingerprints_set_memory_for_tests(line(L"stereo_flag", 1, now, 0).c_str());
        created(fake_root(3), scene());
        created(fake_root(20), RootDesc().constants(40));
        check(!ace_fingerprint_pass(25, fake_root(20)) && ace_fingerprints_open(),
              "memory run: an optional pass quarantined");
        ace_fingerprint_pass_constants(true, "test");
        check(ace_fingerprints_memory_for_tests().empty(),
              "memory run: a launch with an optional pass quarantined still passes (that quarantine is never "
              "remembered)");
    }

    // ---- Where our replays leave a texture (replay_rest.h): never a state its flags don't allow
    {
        using replay_detail::rest_by_flags;
        const D3D12_RESOURCE_STATES read =
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        check(rest_by_flags(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_DEPTH_WRITE) == read &&
                  rest_by_flags(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET) == read,
              "rest: our R32_FLOAT resolve (UAV only) rests as a shader resource, never DEPTH_WRITE / RENDER_TARGET");
        check(rest_by_flags(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE) ==
                      D3D12_RESOURCE_STATE_DEPTH_WRITE &&
                  rest_by_flags(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET) ==
                      D3D12_RESOURCE_STATE_RENDER_TARGET &&
                  rest_by_flags(D3D12_RESOURCE_FLAG_NONE, read) == read,
              "rest: depth and colour twins rest as their kind; a shader-resource rest is kept");
    }

    // ---- A verified build: a wrong expectation is logged, the path runs as tested; forced failures still fail
    {
        ace_fingerprints_reset_for_tests(true);
        RootDesc wrong = scene();
        wrong.ranges[18][0].NumDescriptors = 65536;
        created(fake_root(5), wrong);
        check(ace_fingerprints_open() && ace_fingerprint_scene_root(fake_root(5)),
              "verified: a scene expectation that doesn't match is trusted (logged): open");
        RootDesc bad = tiled_culling();
        bad.params.resize(3);
        bad.ranges.resize(3);
        created(fake_root(6), bad);
        check(ace_fingerprint_pass(2, fake_root(6)) && ace_fingerprints_open(),
              "verified: a pass expectation that doesn't match is trusted (logged): still open");

        ace_fingerprints_reset_for_tests(true, ace_fp::kPassLayout);
        created(fake_root(7), scene());
        created(fake_root(8), tiled_culling());
        check(ace_fingerprints_open() && !ace_fingerprint_pass(2, fake_root(8)) && ace_fingerprints_closed(),
              "verified, forced pass_layout: the first named pass closes the gate");
        ace_fingerprints_reset_for_tests(true, ace_fp::kSceneRootSignature);
        created(fake_root(7), scene());
        check(!ace_fingerprints_open(), "verified, forced scene_root_signature: never open");
        ace_fingerprints_frame_end(900);
        check(ace_fingerprints_closed(), "verified, forced scene_root_signature: closed after the wait");
        ace_fingerprints_reset_for_tests(true, ace_fp::kExe);
        created(fake_root(7), scene());
        check(ace_fingerprints_closed() && !ace_fingerprints_open(), "verified, forced exe: closed from the start");
    }
    {
        // ACE 0.10's vr.videosettings: field 5 the VR message (pixel_density float 1, quad_views 13, single_pass_stereo
        // 19), field 6 the major version.
        const uint8_t on[] = {0x2A, 0x0A, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x68, 0x01, 0x98, 0x01, 0x01, 0x30, 0x04};
        const ace_vr::VrSettings a = ace_vr::parse(on, sizeof(on));
        check(a.parsed && a.singlePassStereo == 1 && a.quadViews == 1 && a.majorVersion == 4,
              "vr settings: single pass stereo on, quad views on, version 4");
        const uint8_t off[] = {0x2A, 0x05, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x30, 0x04};
        const ace_vr::VrSettings b = ace_vr::parse(off, sizeof(off));
        check(b.parsed && b.singlePassStereo == -1 && b.quadViews == -1, "vr settings: not in the file (off)");
        const uint8_t cut[] = {0x2A, 0x0A, 0x0D, 0x00};
        check(!ace_vr::parse(cut, sizeof(cut)).parsed, "vr settings: a cut file is not parsed");

        // Single pass stereo turned on (the launcher at Launch): appended when absent, set in place when 0, nothing
        // else changed; a file it can't read is left alone.
        std::vector<uint8_t> out;
        const uint8_t appended[] = {0x2A, 0x08, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x98, 0x01, 0x01, 0x30, 0x04};
        check(ace_vr::with_single_pass_stereo(off, sizeof(off), out) &&
                  out == std::vector<uint8_t>(appended, appended + sizeof(appended)) &&
                  ace_vr::parse(out.data(), out.size()).singlePassStereo == 1 &&
                  ace_vr::parse(out.data(), out.size()).majorVersion == 4,
              "vr settings: single pass stereo appended when absent, the message's length re-encoded");
        const uint8_t zero[] = {0x2A, 0x0A, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x68, 0x01, 0x98, 0x01, 0x00, 0x30, 0x04};
        const uint8_t ours[] = {0x2A, 0x0A, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x68, 0x00, 0x98, 0x01, 0x01, 0x30, 0x04};
        check(ace_vr::with_single_pass_stereo(zero, sizeof(zero), out) &&
                  out == std::vector<uint8_t>(ours, ours + sizeof(ours)),
              "vr settings: single pass stereo 0 set to 1 and quad views 1 set to 0, in place, the version kept");
        const uint8_t quadNoStereo[] = {0x2A, 0x07, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x68, 0x01, 0x30, 0x04};
        const uint8_t quadNoStereoOurs[] = {0x2A, 0x0A, 0x0D, 0x00, 0x00, 0xC8, 0x42, 0x68, 0x00, 0x98, 0x01, 0x01, 0x30, 0x04};
        check(ace_vr::with_single_pass_stereo(quadNoStereo, sizeof(quadNoStereo), out) &&
                  out == std::vector<uint8_t>(quadNoStereoOurs, quadNoStereoOurs + sizeof(quadNoStereoOurs)),
              "vr settings: quad views off and single pass stereo appended in one change");
        out.assign(3, 7);
        check(!ace_vr::with_single_pass_stereo(cut, sizeof(cut), out) && out.size() == 3,
              "vr settings: a file it can't read isn't changed");
        // A long message: its length grows from one byte to two
        std::vector<uint8_t> big = {0x2A, 0x7F, 0x0A, 0x7D};  // the message: field 1, 125 bytes (127 in all)
        big.resize(big.size() + 0x7D, 0);
        check(ace_vr::with_single_pass_stereo(big.data(), big.size(), out) && out[1] == 0x82 && out[2] == 0x01 &&
                  ace_vr::parse(out.data(), out.size()).singlePassStereo == 1,
              "vr settings: a 127-byte message grows to 130, its length re-encoded in two bytes");
    }
    return test_result();
}
