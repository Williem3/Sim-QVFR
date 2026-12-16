// Offline check of ACE's focus screen-space shadow (games/ace/screen_shadow.h): replay_screen_shadow's values, the A/B,
// the stereo-or-per-eye call on ACE's map, the resample's mapping; and the two shaders it touches (kPatchShader with
// its new sssSrv parameter, kScreenShadowShader) compiled with ACE 0.9's and 0.10's rows, their parameters where the
// C++ side puts them (kPatchParams, kPatchSssSrv, kScreenShadowParams).
#include <windows.h>

#include <d3d12.h>
#include <d3d12shader.h>
#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "games/ace/index_remap.h"
#include "games/ace/replay_shaders.h"
#include "games/ace/screen_shadow.h"
#include "test_util.h"

namespace {

using namespace simqvfr::replay_detail;

// pass_rows_macros' two layouts (replay_const_dump.cpp kRows09 / kRows010).
const D3D_SHADER_MACRO kRows09[] = {{"R_VP", "84"},     {"R_JIT", "85"},   {"R_MIP", "90"},   {"R_HALF", "112"},
                                    {"R_ATMO", "73"},   {"R_SKY", "75"},   {"R_MAPS", "76"},  {"R_RVIEW", "91"},
                                    {"R_RPVIEW", "99"}, {"R_RPROJ", "95"}, {"R_RUNJ", "103"}, {"R_RPREV", "107"},
                                    {"ACE_010", "0"},   {nullptr, nullptr}};
const D3D_SHADER_MACRO kRows010[] = {{"R_VP", "98"},      {"R_JIT", "99"},    {"R_MIP", "105"},  {"R_HALF", "127"},
                                     {"R_ATMO", "87"},    {"R_SKY", "89"},    {"R_MAPS", "90"},  {"R_RVIEW", "106"},
                                     {"R_RPVIEW", "114"}, {"R_RPROJ", "110"}, {"R_RUNJ", "118"}, {"R_RPREV", "122"},
                                     {"ACE_010", "1"},    {nullptr, nullptr}};

// The shader compiled, and its cbuffer `cb`'s size and the offset of `field` in it (-1: none).
bool compile(const char* source, size_t length, const D3D_SHADER_MACRO* macros, const char* target, UINT flags,
             const char* cb, const char* field, UINT& size, int& offset) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr =
        D3DCompile(source, length, "screen-shadow-test", macros, nullptr, "main", target, flags, 0, &code, &errors);
    if (FAILED(hr)) {
        std::printf("     %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "(no message)");
        if (errors) errors->Release();
        return false;
    }
    if (errors) errors->Release();
    size = 0;
    offset = -1;
    ID3D12ShaderReflection* reflection = nullptr;
    if (SUCCEEDED(D3DReflect(code->GetBufferPointer(), code->GetBufferSize(), IID_PPV_ARGS(&reflection)))) {
        if (ID3D12ShaderReflectionConstantBuffer* b = reflection->GetConstantBufferByName(cb)) {
            D3D12_SHADER_BUFFER_DESC d{};
            if (SUCCEEDED(b->GetDesc(&d))) {
                size = d.Size;
                if (ID3D12ShaderReflectionVariable* v = b->GetVariableByName(field)) {
                    D3D12_SHADER_VARIABLE_DESC vd{};
                    if (SUCCEEDED(v->GetDesc(&vd))) offset = static_cast<int>(vd.StartOffset);
                }
            }
        }
        reflection->Release();
    }
    code->Release();
    return true;
}

// replay_screen_shadow as focus_images.cpp reads it: [experiment], default 1, through screen_shadow_mode.
int read_mode(const wchar_t* ini) {
    return screen_shadow_mode(GetPrivateProfileIntW(L"experiment", L"replay_screen_shadow", 1, ini));
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    // The setting: 0, 1, 2 as written, the default and anything else 1.
    check(screen_shadow_mode(0) == 0 && screen_shadow_mode(1) == 1 && screen_shadow_mode(2) == 2,
          "replay_screen_shadow 0, 1, 2 taken as written");
    check(screen_shadow_mode(3) == 1 && screen_shadow_mode(99) == 1,
          "replay_screen_shadow 3 and above: the default (1)");
    const std::wstring ini = temp_path(L"sim_qvfr_ace_screen_shadow_test.ini");
    DeleteFileW(ini.c_str());
    check(read_mode(ini.c_str()) == 1, "no ini key: ours (1)");
    const wchar_t* values[3] = {L"0", L"1", L"2"};
    for (int v = 0; v < 3; ++v) {
        WritePrivateProfileStringW(L"experiment", L"replay_screen_shadow", values[v], ini.c_str());
        char what[64];
        std::snprintf(what, sizeof(what), "ini replay_screen_shadow=%d read as %d", v, v);
        check(read_mode(ini.c_str()) == v, what);
    }
    WritePrivateProfileStringW(L"experiment", L"replay_screen_shadow", L"7", ini.c_str());
    check(read_mode(ini.c_str()) == 1, "ini replay_screen_shadow=7: the default (1)");
    DeleteFileW(ini.c_str());

    // The A/B: 0 never ours, 1 always, 2 ours at even sample counts (samples 1, 3, ...).
    check(!screen_shadow_ours(0, 0) && !screen_shadow_ours(0, 1), "mode 0: ACE's map every sample");
    check(screen_shadow_ours(1, 0) && screen_shadow_ours(1, 1), "mode 1: ours every sample");
    check(screen_shadow_ours(2, 0) && !screen_shadow_ours(2, 1) && screen_shadow_ours(2, 2),
          "mode 2: ours, ACE's, ours, ...");

    // Stereo or per eye: by the map's shape against the stereo target's and one eye's.
    check(screen_shadow_stereo(4000, 2000, 4000, 2000, 2000, 2000), "a map the stereo target's size: both eyes");
    check(screen_shadow_stereo(2000, 1000, 4000, 2000, 2000, 2000), "half the stereo target's size: both eyes");
    check(!screen_shadow_stereo(2000, 2000, 4000, 2000, 2000, 2000), "one eye's size: per eye");
    check(!screen_shadow_stereo(1000, 1000, 4000, 2000, 2000, 2000), "half an eye's size: per eye");
    check(screen_shadow_stereo(3000, 1000, 0, 0, 0, 0) && !screen_shadow_stereo(1000, 1000, 0, 0, 0, 0),
          "no rows known: by the width against 1.5 x the height");
    check(!screen_shadow_stereo(0, 0, 4000, 2000, 2000, 2000), "no map: not stereo");

    // The mapping (kScreenShadowShader's arithmetic).
    float su = 0, sv = 0;
    ScreenShadowMapping m;
    m.box = m.boxY = 1;
    screen_shadow_source_uv(m, 0.3f, 0.7f, su, sv);
    check(close_to(su, 0.3, 1e-6) && close_to(sv, 0.7, 1e-6), "box 1 at the eye's centre: the same uv");
    m.stereo = true;
    screen_shadow_source_uv(m, 0.75f, 0.25f, su, sv);
    check(close_to(su, 0.75, 1e-6) && close_to(sv, 0.25, 1e-6), "stereo, box 1: the same uv in the right half");
    m.box = 0.25f;
    m.boxY = 0.2f;
    m.cx[0] = 0.1f;
    m.cy[0] = -0.2f;
    m.cx[1] = -0.3f;
    m.cy[1] = 0.4f;
    m.stereo = false;
    screen_shadow_source_uv(m, 0.5f, 0.5f, su, sv);
    check(close_to(su, 0.55, 1e-6) && close_to(sv, 0.6, 1e-6),
          "the box's centre reads the eye at its centre (0.1, -0.2)");
    screen_shadow_source_uv(m, 0.0f, 0.0f, su, sv);
    check(close_to(su, 0.425, 1e-6) && close_to(sv, 0.5, 1e-6), "the box's top-left corner: centre - box");
    m.stereo = true;
    screen_shadow_source_uv(m, 0.25f, 0.5f, su, sv);
    check(close_to(su, 0.275, 1e-6) && close_to(sv, 0.6, 1e-6),
          "stereo: the left half's centre in the left eye's half");
    screen_shadow_source_uv(m, 0.75f, 0.5f, su, sv);
    check(close_to(su, (0.35 + 1) / 2, 1e-6) && close_to(sv, 0.3, 1e-6),
          "stereo: the right half's centre through the right eye's own box");
    m.ux = 0.5f;
    m.uy = 0.8f;
    screen_shadow_source_uv(m, 0.75f, 0.5f, su, sv);
    check(close_to(su, 0.5 * (0.35 + 1) / 2, 1e-6) && close_to(sv, 0.8 * 0.3, 1e-6),
          "the live periphery: the region in use");

    // The screen-shaped gate: ACE's 1x1 placeholder (black_pixel, 2026-12-12 run) stays ACE's.
    check(!screen_shadow_screen_shaped(1, 1, false, 2000, 2000), "a 1x1 map (black_pixel): not a screen map");
    check(screen_shadow_screen_shaped(4000, 2000, true, 2000, 2000), "a stereo map the target's size: a screen map");
    check(screen_shadow_screen_shaped(2000, 1000, true, 2000, 2000), "a stereo map at half size: a screen map");
    check(!screen_shadow_screen_shaped(1000, 1000, true, 2000, 2000), "a stereo map under half an eye wide: not one");
    check(screen_shadow_screen_shaped(1000, 1000, false, 2000, 2000), "a per-eye map at half the eye: a screen map");
    check(!screen_shadow_screen_shaped(512, 512, false, 2000, 2000), "a 512x512 texture: not a screen map");
    check(screen_shadow_screen_shaped(256, 256, false, 0, 0) && !screen_shadow_screen_shaped(16, 16, false, 0, 0),
          "no eye size known: 64 texels each way");

    // The index remap (kPatchShader's pairs): an unused pair (from -1) never matches ACE's -1 (the 2026-12-12 run's
    // row 91.y = -1 came out 0 in the focus copy before the fix).
    const uint32_t none = kNoIndexPair;
    const uint32_t from[8] = {10, 11, 12, 13, 160, none, none, none};
    const uint32_t to[8] = {131000, 131001, 131002, 131003, 131013, 0, 0, 0};
    check(remap_index(none, from, to) == none, "ACE's -1 stays -1 (unused pairs skipped)");
    check(remap_index(11, from, to) == 131001 && remap_index(160, from, to) == 131013, "used pairs map game -> ours");
    check(remap_index(93, from, to) == 93 && remap_index(0, from, to) == 0, "other indices stay");
    const uint32_t allNone[8] = {none, none, none, none, none, none, none, none};
    const uint32_t zeros[8] = {};
    check(remap_index(none, allNone, zeros) == none, "no pairs at all: -1 stays -1");
    // the shader carries the same skip
    check(std::strstr(kPatchShader, "if (from[k] == 0xffffffff) continue;") != nullptr,
          "kPatchShader skips unused pairs (from 0xffffffff)");

    // The shaders, with both layouts.
    const D3D_SHADER_MACRO* layouts[2] = {kRows09, kRows010};
    const char* names[2] = {"0.9", "0.10"};
    for (int k = 0; k < 2; ++k) {
        UINT size = 0;
        int offset = -1;
        char what[160];
        const bool patch =
            compile(kPatchShader, sizeof(kPatchShader) - 1, layouts[k], "cs_5_0", 0, "Params", "sssSrv", size, offset);
        std::snprintf(what, sizeof(what), "kPatchShader compiles with ACE %s's rows", names[k]);
        check(patch, what);
        std::snprintf(what, sizeof(what),
                      "kPatchShader (%s): Params %u B = kPatchParams x 4, sssSrv at %d = kPatchSssSrv x 4", names[k],
                      size, offset);
        check(size == kPatchParams * 4 && offset == static_cast<int>(kPatchSssSrv * 4), what);
        const bool resample = compile(kScreenShadowShader, sizeof(kScreenShadowShader) - 1, layouts[k], "cs_5_1",
                                      D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES, "P", "uy", size, offset);
        std::snprintf(what, sizeof(what), "kScreenShadowShader compiles with ACE %s's rows", names[k]);
        check(resample, what);
        std::snprintf(what, sizeof(what), "kScreenShadowShader (%s): P %u B = kScreenShadowParams x 4, uy last (%d)",
                      names[k], size, offset);
        check(size == kScreenShadowParams * 4 && offset == static_cast<int>((kScreenShadowParams - 1) * 4), what);
    }
    // Our two descriptors inside our block at the bindless range's top.
    check(kScreenShadowSrv < kTileSlots && kScreenShadowUav < kTileSlots && kScreenShadowSrv != kScreenShadowUav,
          "the screen-space shadow's slots are inside our block");
    return test_result();
}
