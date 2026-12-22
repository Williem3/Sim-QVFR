// Offline check of the D3D12 multi-view service (engine/d3d12_multiview.h), gate F1a of the four-view stereo route:
//  - its pure parts: which textures get the room slice, the focus size within the room, the remap constants against
//    an independent projection, the four viewports, a pipeline stream's deep copy;
//  - the root signature append (budget and space refusals) and the twin shaders' disk cache;
//  - the service end to end on WARP: its hooks on, a stereo pipeline's twin made by its worker, an eye-atlas render
//    target and depth made with a second slice (GetDesc still one), one stereo draw recorded as a game would: slice 0
//    holds the eyes as drawn, slice 1 the two focus views where the remap puts them, their pixel shader seeing its
//    eye's pixels. Control: the same draw in a one-viewport pass leaves slice 1 empty, and the check fails as it must.
//
//   sim_qvfr_tests d3d12_multiview_test [--pairs <a shader_dump run's logs\shaders folder> <its session log>]
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <dbghelp.h>

#include "engine/d3d12_focus_cull_logic.h"
#include "engine/d3d12_gpu_profile.h"
#include "engine/d3d12_multiview.h"
#include "engine/dxil_rewrite.h"
#include "engine/shader_dump.h"
#include "engine/fsr_upscale.h"
#include "engine/ghost_probe_logic.h"
#include "log.h"
#include "quad/focus_images.h"
#include "quad/focus_turn.h"
#include "test_util.h"

using Microsoft::WRL::ComPtr;
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dbghelp.lib")
namespace mv = simqvfr::mv12;
namespace dxil = simqvfr::dxil;
namespace prof = simqvfr::mv12::prof;

namespace {

// A crash in the test process: its stack printed (symbols from the PDBs beside the binary) before the process ends,
// so a fault seen once in a run says where it was.
LONG WINAPI crash_stack(EXCEPTION_POINTERS* e) {
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409 &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION)
        return EXCEPTION_CONTINUE_SEARCH;
    static LONG once = 0;
    if (InterlockedExchange(&once, 1)) return EXCEPTION_CONTINUE_SEARCH;
    std::printf("CRASH 0x%08lx at %p (thread %lu)", code, e->ExceptionRecord->ExceptionAddress, GetCurrentThreadId());
    if (code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2)
        std::printf(" %s %p", e->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
                    reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]));
    std::printf("\n");
    const HANDLE p = GetCurrentProcess();
    SymInitialize(p, nullptr, TRUE);
    CONTEXT c = *e->ContextRecord;
    STACKFRAME64 f{};
    f.AddrPC = {c.Rip, 0, AddrModeFlat};
    f.AddrFrame = {c.Rbp, 0, AddrModeFlat};
    f.AddrStack = {c.Rsp, 0, AddrModeFlat};
    for (int i = 0; i < 40 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, p, GetCurrentThread(), &f, &c, nullptr,
                                          SymFunctionTableAccess64, SymGetModuleBase64, nullptr);
         ++i) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256] = {};
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 off = 0;
        IMAGEHLP_LINE64 line{sizeof(line)};
        DWORD lineOff = 0;
        const bool named = SymFromAddr(p, f.AddrPC.Offset, &off, sym);
        const bool lined = SymGetLineFromAddr64(p, f.AddrPC.Offset, &lineOff, &line);
        std::printf("CRASH   #%02d %p %s+0x%llx %s:%lu\n", i, reinterpret_cast<void*>(f.AddrPC.Offset),
                    named ? sym->Name : "?", static_cast<unsigned long long>(off), lined ? line.FileName : "",
                    lined ? line.LineNumber : 0ul);
    }
    std::fflush(stdout);
    return EXCEPTION_CONTINUE_SEARCH;
}

// A folder of this test process's own under the temp folder (its id in the name): two runs at once never empty or
// half-write each other's caches. Removed at the end of the run.
std::wstring proc_temp(const wchar_t* name) {
    return temp_path(name) + L"-" + std::to_wstring(GetCurrentProcessId());
}

// The lines of this run's log that hold `needle` (the log is written at once in a test).
int log_count(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) ++n;
    return n;
}
// ... written on this thread only (its lines carry its id: a log file may hold an earlier run's lines too; the draws
// of these tests are recorded on it).
int log_count_here(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    char tag[32];
    std::snprintf(tag, sizeof(tag), "[%lu]", static_cast<unsigned long>(GetCurrentThreadId()));
    int n = 0;
    for (std::string line; std::getline(f, line);)
        n += line.find(needle) != std::string::npos && line.find(tag) != std::string::npos ? 1 : 0;
    return n;
}
// The last line of the log that holds `needle` (empty: none), shown under a gate line.
std::string log_last(const char* needle) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const size_t at = text.rfind(needle);
    if (at == std::string::npos) return {};
    const size_t from = text.rfind('\n', at), to = text.find('\n', at);
    const size_t start = from == std::string::npos ? 0 : from + 1;
    return text.substr(start, (to == std::string::npos ? text.size() : to) - start);
}
// The log's lines holding `needle` from the `skip`th on, printed under a gate (what the service decided, and why).
int log_print(const char* needle, int skip = 0) {
    std::ifstream f(simqvfr::log_file(), std::ios::binary);
    int n = 0;
    for (std::string line; std::getline(f, line);)
        if (line.find(needle) != std::string::npos && n++ >= skip) std::printf("     log: %s\n", line.c_str());
    return n;
}

// ---- pure parts ----

void logic_checks() {
    D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                          0,
                          4152,
                          1667,
                          1,
                          1,
                          DXGI_FORMAT_R11G11B10_FLOAT,
                          {1, 0},
                          D3D12_TEXTURE_LAYOUT_UNKNOWN,
                          D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    check(mv::room_verdict(d, 4152, 1667) == mv::RoomVerdict::kRoom, "room: an eye-atlas render target gets the slice");
    D3D12_RESOURCE_DESC x = d;
    x.Width = 2076;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kNotAtlasSize, "room: a per-eye size doesn't");
    x = d;
    x.Flags = D3D12_RESOURCE_FLAG_NONE;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kRoom,
          "room: a plain atlas texture (a copy destination) gets the slice");
    x.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kRoom,
          "room: an atlas UAV texture (a compute post's) too");
    check(mv::room_verdict(x, 4152, 1667, false) == mv::RoomVerdict::kNotTarget &&
              mv::room_verdict(d, 4152, 1667, false) == mv::RoomVerdict::kRoom,
          "room: ace_multiview_rooms_extra=0, render targets and depth only (a UAV atlas texture doesn't)");
    x.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kNotTarget, "room: a cross-adapter texture doesn't");
    x = d;
    x.Format = DXGI_FORMAT_R24G8_TYPELESS;
    x.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kPlanar, "room: a depth with a stencil plane doesn't");
    x.Format = DXGI_FORMAT_R32_TYPELESS;
    check(mv::room_verdict(x, 4152, 1667) == mv::RoomVerdict::kRoom, "room: a depth without one does");

    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.23;
    mv::focus_size(g, 2.75, 0);
    check(!g.capped && g.focusW == 1312 && g.focusH == 1054 && g.focusW % 2 == 0,
          ("focus size: box 23% at 2.75 per eye pixel: " + std::to_string(g.focusW) + "x" + std::to_string(g.focusH))
              .c_str());
    {  // a NaN or 0 density never reaches a cast: the smallest size, within the eye
        mv::Geometry n = g;
        mv::focus_size(n, std::nan(""), std::nan(""));
        mv::Geometry z = g;
        mv::focus_size(z, 0.0, -1.0);
        check(n.focusW >= 16 && n.focusW <= n.eyeW && n.focusH >= 16 && z.focusW >= 16 && z.focusH <= z.eyeH,
              "focus size: a NaN or 0 density gives a size within the eye, never a cast of a NaN");
        std::string why;
        mv::Geometry b = g;
        const bool okBox = mv::geometry_usable(g, 2.75, 0, &why);
        b.box = 0;
        const bool zeroBox = mv::geometry_usable(b, 2.75, 0, &why);
        b.box = std::nan("");
        const bool nanBox = mv::geometry_usable(b, 2.75, 0, &why);
        b = g;
        b.centre[1][0] = std::numeric_limits<float>::infinity();
        const bool infCentre = mv::geometry_usable(b, 2.75, 0, &why);
        const bool nanScale = mv::geometry_usable(g, std::nan(""), 0, &why);
        check(okBox && !zeroBox && !nanBox && !infCentre && !nanScale,
              "geometry: a box of 0 or NaN, an infinite centre or a NaN density are refused");
        check(mv::colour_rank(DXGI_FORMAT_R11G11B10_FLOAT) > mv::colour_rank(DXGI_FORMAT_R16G16B16A16_FLOAT) &&
                  mv::colour_rank(DXGI_FORMAT_R16G16B16A16_FLOAT) > mv::colour_rank(DXGI_FORMAT_R8G8B8A8_UNORM) &&
                  mv::colour_rank(DXGI_FORMAT_R8G8B8A8_UNORM) > 0 && mv::colour_rank(DXGI_FORMAT_R8_UINT) == 0 &&
                  mv::colour_rank(DXGI_FORMAT_R16G16_FLOAT) == 0 && mv::colour_rank(DXGI_FORMAT_R32_FLOAT) == 0,
              "colour rank: the lit colour formats first; flags, velocity and depth copies never the debug source");
        check(mv::subresource(0, 1, 0, 1, 2) == 1 && mv::subresource(2, 1, 0, 4, 2) == 6 &&
                  mv::subresource(1, 0, 0, 4, 2) == 1,
              "subresource: slice 1's mip m is m + mips (as D3D12 numbers them)");
    }
    mv::focus_size(g, 6.0, 0);  // 2865 wide: past the room
    check(g.capped && g.focusW <= g.eyeW && g.focusH <= g.eyeH,
          "focus size: a density past the room is scaled down and flagged");

    // The remap against the projection itself: a point at eye NDC (x, y) inside eye e's box lands in its focus view at
    // NDC (x - c) / b, and the pixel map takes that focus pixel back to the eye pixel of (x, y).
    g = {};
    g.eyeW = 2000;
    g.eyeH = 1600;
    g.box = 0.25;
    g.boxY = 0.2;
    g.centre[0][0] = 0.1f;
    g.centre[0][1] = -0.05f;
    g.centre[1][0] = -0.08f;
    g.centre[1][1] = 0.12f;
    mv::focus_size(g, 2.0, 0);
    float rows[mv::kRows * 4];
    mv::remap_rows(g, true, rows);
    bool ok = rows[24] == 1.0f;
    for (int e = 0; e < 2; ++e) {
        const double nx = g.centre[e][0] + 0.1, ny = g.centre[e][1] - 0.07, w = 3.0;  // a clip point (w 3)
        const double fx = (nx * w * rows[4 * e] + rows[4 * e + 2] * w) / w,
                     fy = (ny * w * rows[4 * e + 1] + rows[4 * e + 3] * w) / w;
        ok = ok && close_to(fx, (nx - g.centre[e][0]) / g.box, 1e-5) &&
             close_to(fy, (ny - g.centre[e][1]) / g.boxY, 1e-5);
        const D3D12_VIEWPORT v = mv::focus_viewport(g, e);
        const double px = v.TopLeftX + (fx + 1) * v.Width / 2,
                     py = v.TopLeftY + (1 - fy) * v.Height / 2;  // focus pixel
        const float* m = rows + 8 + 8 * e;
        const double ex = m[2] + (px - m[0]) * m[4], ey = m[3] + (py - m[1]) * m[5];
        ok = ok && close_to(ex, e * g.eyeW + (nx + 1) * g.eyeW / 2, 1e-2) && close_to(ey, (1 - ny) * g.eyeH / 2, 1e-2);
    }
    check(
        ok,
        "remap rows: clip remap and pixel map agree with the projection (both eyes, off-centre boxes, row 6 the flag)");
    mv::remap_rows(g, false, rows);
    check(rows[24] == 0.0f, "remap rows: the eye pass's flag 0");

    D3D12_VIEWPORT eyes[2] = {{0, 0, 2000, 1600, 0, 1}, {2000, 0, 2000, 1600, 0, 1}};
    check(mv::stereo_viewports(2, eyes), "viewports: two side by side from the left are a stereo pass");
    D3D12_VIEWPORT shifted[2] = {eyes[0], eyes[1]};
    shifted[1].TopLeftX = 2010;
    check(!mv::stereo_viewports(2, shifted) && !mv::stereo_viewports(1, eyes),
          "viewports: a gap or one viewport is not");
    D3D12_VIEWPORT four[4];
    D3D12_RECT rects[4];
    mv::four_views(g, eyes, four, rects, nullptr);
    check(four[2].TopLeftX == 0 && four[3].TopLeftX == g.focusW && four[3].Width == g.focusW &&
              rects[3].right == LONG(2 * g.focusW) && rects[1].left == 2000,
          "viewports: the focus views follow the eyes, side by side in slice 1");

    // A graphics desc as a stream, copied deep: the input layout and its names point into the copy's own store.
    D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"INSTANCE_OUTPUT", 0, DXGI_FORMAT_R32_UINT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2}};
    const uint8_t fakeVs[64] = {'D', 'X', 'B', 'C'};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.VS = {fakeVs, sizeof(fakeVs)};
    pd.InputLayout = {layout, 2};
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
    pd.SampleDesc.Count = 1;
    const std::vector<uint8_t> stream = mv::stream_of_desc(pd);
    mv::StreamCopy c;
    const bool copied = mv::copy_stream(stream.data(), stream.size(), c);
    D3D12_INPUT_LAYOUT_DESC got{};
    if (copied && c.layoutAt != SIZE_MAX) std::memcpy(&got, c.bytes.data() + c.layoutAt, sizeof(got));
    check(copied && got.NumElements == 2 && got.pInputElementDescs != layout &&
              std::strcmp(got.pInputElementDescs[1].SemanticName, "INSTANCE_OUTPUT") == 0 &&
              got.pInputElementDescs[1].SemanticName != layout[1].SemanticName &&
              got.pInputElementDescs[1].InstanceDataStepRate == 2 && c.vsAt != SIZE_MAX && c.psAt == SIZE_MAX,
          "stream copy: a graphics desc as a stream, its layout and names copied (step rates kept)");
    std::vector<uint8_t> bad = stream;
    const int unknown = 999;
    std::memcpy(bad.data(), &unknown, sizeof(unknown));
    const bool refused = !mv::copy_stream(bad.data(), bad.size(), c);
    check(refused && c.why.find("999") != std::string::npos,
          ("stream copy: an unknown subobject refuses: " + c.why).c_str());

    // The coverage gate, as F1a run 4's launch went: twins landing over 20 s (1179 draws waiting, then fewer).
    {
        mv::CoverageGate gate;  // 99.5% for 30 frames
        bool early = false;
        early |= gate.step(0, 0) != mv::CoverageGate::Step::kSame || gate.on;  // a menu: nothing
        early |= gate.step(0, 1179) != mv::CoverageGate::Step::kSame || gate.on;
        early |= gate.step(5000, 26000) != mv::CoverageGate::Step::kSame || gate.on;
        for (int i = 0; i < 29; ++i) early |= gate.step(30000, 100) != mv::CoverageGate::Step::kSame;  // 99.67%
        early |= gate.on || gate.step(0, 0) != mv::CoverageGate::Step::kSame;  // a loading screen: streak kept
        const bool opened = gate.step(30000, 0) == mv::CoverageGate::Step::kOn && gate.on;
        const bool dropped = gate.step(30000, 400) == mv::CoverageGate::Step::kOff && !gate.on;  // 98.7%: new pipelines
        bool reopened = true;
        for (int i = 0; i < 29; ++i) reopened &= gate.step(30000, 0) == mv::CoverageGate::Step::kSame;
        reopened &= gate.step(30000, 0) == mv::CoverageGate::Step::kOn;
        const bool gated = !early && opened && dropped && reopened;
        check(gated,
              "coverage gate: off while twins land, on after 30 covered frames, off when draws wait again, back on");
        std::printf("d3d12 multiview gate F1a coverage: early=%d opened=%d dropped=%d reopened=%d -> %s\n",
                    early ? 1 : 0, opened ? 1 : 0, dropped ? 1 : 0, reopened ? 1 : 0,
                    gated ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: run 4's first frames (no twin for most stereo draws) through a gate of no bar show the focus views
        // at once, half built.
        mv::CoverageGate none;
        none.share = 0;
        none.frames = 1;
        const bool shown = none.step(0, 1179) == mv::CoverageGate::Step::kOn;
        std::printf("d3d12 multiview gate F1a coverage control: no bar, 0 of 1179 draws covered: %s -> %s\n",
                    shown ? "shown" : "held", shown ? "FAIL as it must" : "CHECK (the control didn't fail)");
    }

    // The compositor's rule against a stale focus image (F1b run 6 A2: the focus froze on its last image).
    {
        simqvfr::FreshFocus f;
        using S = simqvfr::FreshFocus::Step;
        const bool freshOk = f.step(0) == S::kCompose && f.step(0) == S::kCompose && f.step(5) == S::kCompose &&
                             f.step(5) == S::kWentStale && f.step(5) == S::kStale && f.step(6) == S::kFreshAgain &&
                             f.step(7) == S::kCompose && f.staleFrames == 2;
        check(freshOk,
              "fresh focus: an unchanged serial composes nothing, a new one composes again; serial 0 as before");
        std::printf("d3d12 multiview gate F1b fresh: stale frames=%llu -> %s\n",
                    static_cast<unsigned long long>(f.staleFrames), freshOk ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: a provider without serials (0, a mod built before them) repeats its image: composed every frame.
        simqvfr::FreshFocus old;
        const bool shown = old.step(0) == S::kCompose && old.step(0) == S::kCompose;
        std::printf("d3d12 multiview gate F1b fresh control: no serial, the same image twice: %s -> %s\n",
                    shown ? "composed" : "held", shown ? "FAIL as it must" : "CHECK (the control didn't fail)");
    }

    // The stale focus image held, faded out and in (f1d13: ACE's settings apply hitched about 1 s with a frame or two
    // without a new focus image, and the runtime showed that eyes-alone frame the whole second). Stale runs of 1, 2, 5
    // and 30 frames, each followed by new images until opaque again.
    {
        using S = simqvfr::FocusHold::Step;
        struct Run {
            int stale;
            std::vector<float> staleOpacity, backOpacity;  // expected per stale frame, then per new frame
        };
        const Run runs[] = {
            {1, {1}, {1}},
            {2, {1, 1}, {1}},
            {5, {1, 1, 0.75f, 0.5f, 0.25f}, {0.5f, 0.75f, 1}},
            {30, {}, {0.25f, 0.5f, 0.75f, 1}},
        };
        // A run through a hold of `hold` and fade of `fade`: whether every frame matched, and the frames that went out
        // with no focus at all (kGone, or an opacity that jumped by more than one fade step).
        auto play = [&](int hold, int fade, const Run& r, int& gone, int& jumps) {
            simqvfr::FocusHold h;
            h.hold = hold;
            h.fade = fade;
            uint64_t serial = 1;
            bool ok = h.step(serial).step == S::kCompose && h.step(++serial).step == S::kCompose;
            float prev = 1;
            const float stepSize = 0.25f;  // a fade over about four frames, whatever the rule under test
            auto see = [&](const simqvfr::FocusHold::Out& o) {
                if (o.step == S::kGone) ++gone;
                if (std::fabs(o.opacity - prev) > stepSize + 1e-4f) ++jumps;
                prev = o.opacity;
            };
            for (int i = 0; i < r.stale; ++i) {
                const simqvfr::FocusHold::Out o = h.step(serial);
                see(o);
                if (r.stale == 30) {  // a long run: held 2, faded over 4, then gone
                    const float want = i < 2 ? 1.0f : i < 6 ? 1.0f - 0.25f * static_cast<float>(i - 1) : 0.0f;
                    ok = ok && close_to(o.opacity, want, 1e-4) && (o.step == S::kGone) == (want == 0.0f);
                } else if (static_cast<size_t>(i) < r.staleOpacity.size()) {
                    ok = ok && close_to(o.opacity, r.staleOpacity[i], 1e-4) && o.step != S::kGone;
                }
            }
            for (size_t i = 0; i < 6; ++i) {
                const simqvfr::FocusHold::Out o = h.step(++serial);
                see(o);
                const float want = i < r.backOpacity.size() ? r.backOpacity[i] : 1.0f;
                ok = ok && close_to(o.opacity, want, 1e-4) && o.step != S::kGone;
                if (i == 0) ok = ok && o.event == simqvfr::FocusHold::Event::kFreshAgain;
            }
            return ok && h.opacity() == 1.0f && h.run == 0 && h.lastRun == static_cast<uint64_t>(r.stale);
        };
        bool all = true;
        int goneShort = 0, jumpsAll = 0;
        for (const Run& r : runs) {
            int gone = 0, jumps = 0;
            const bool runOk = play(2, 4, r, gone, jumps);
            check(runOk, ("focus hold: a stale run of " + std::to_string(r.stale) +
                          " frame(s) held, faded and back to opaque as expected")
                             .c_str());
            all = all && runOk;
            if (r.stale <= 2) goneShort += gone;
            jumpsAll += jumps;
        }
        // Serial 0 (a provider without serials): always composed, opaque.
        simqvfr::FocusHold none;
        const simqvfr::FocusHold::Out z0 = none.step(0), z1 = none.step(0);
        const bool noSerial = z0.step == S::kCompose && z1.step == S::kCompose && z1.opacity == 1.0f;
        check(noSerial, "focus hold: serial 0 always composed, opaque");
        // 0/0: the old rule exactly (FreshFocus): the eyes alone from the first stale frame, the focus back at once.
        simqvfr::FocusHold legacy;
        legacy.hold = 0;
        legacy.fade = 0;
        simqvfr::FreshFocus fresh;
        bool same = true;
        const uint64_t serials[] = {5, 5, 5, 6, 7, 7, 8};
        for (uint64_t s : serials) {
            const simqvfr::FocusHold::Out o = legacy.step(s);
            const simqvfr::FreshFocus::Step f = fresh.step(s);
            const bool freshStale =
                f == simqvfr::FreshFocus::Step::kStale || f == simqvfr::FreshFocus::Step::kWentStale;
            same = same && (o.step == S::kGone) == freshStale && o.opacity == (freshStale ? 0.0f : 1.0f);
        }
        check(same, "focus hold: hold 0 / fade 0 is the old stale rule frame for frame");
        const bool pass = all && noSerial && same && goneShort == 0 && jumpsAll == 0;
        std::printf(
            "d3d12 multiview gate F1d hold: runs=1,2,5,30 short_runs_gone=%d opacity_jumps=%d serial0=%d "
            "legacy=%d -> %s\n",
            goneShort, jumpsAll, noSerial ? 1 : 0, same ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: the old rule (0/0) through the same short runs: the focus vanishes at once (an eyes-alone frame that
        // the runtime then shows while the game hitches), and comes back in one jump.
        int gone = 0, jumps = 0;
        for (const Run& r : runs)
            if (r.stale <= 2) play(0, 0, r, gone, jumps);
        const bool vanished = gone > 0 && jumps > 0;
        std::printf(
            "d3d12 multiview gate F1d hold control: hold 0 / fade 0, stale runs of 1 and 2: %d eyes-alone "
            "frame(s), %d jump(s) -> %s\n",
            gone, jumps, vanished ? "FAIL as it must" : "CHECK (the control didn't fail)");
    }

    // The launch verdict (F1a run 3's D launch: 32 s to the first frame, 1084 pipelines).
    check(mv::launch_verdict(5000, 1000, 32000) == mv::LaunchVerdict::kOurs, "launch: ours past a tenth: ours");
    check(mv::launch_verdict(50, 25000, 32000) == mv::LaunchVerdict::kPipelinesCompiled,
          "launch: D3D12's pipeline time past half: compiled");
    check(mv::launch_verdict(50, 1000, 32000) == mv::LaunchVerdict::kGameLoading, "launch: else the game's loading");
}

// ---- the focus views where the compositor places them ----

// How far (in tangents) points of the scene land from where they are, through the service's focus render (its clip
// remap, rows 0/1, and its pixel map back to the eye, rows 2-5) and the compositor's placement of the focus image
// (offset_focus_tangents over each eye's half of the image), both eyes, a grid over each box.
struct Drift {
    double compose = 0, pixelMap = 0;
};
Drift drift_of(const mv::Geometry& g, const float (&tan)[2][4], const float (&offset)[2][2]) {
    Drift d;
    float rows[mv::kRows * 4];
    mv::remap_rows(g, true, rows);
    for (int e = 0; e < 2; ++e) {
        const float (&t)[4] = tan[e];
        float placed[4];
        simqvfr::offset_focus_tangents(t, g.box, g.boxY > 0 ? g.boxY : g.box, offset[e], placed);
        for (int i = 0; i <= 8; ++i)
            for (int j = 0; j <= 8; ++j) {
                // A scene direction inside the composed box, as tangents of the eye.
                const double tx = placed[0] + (placed[1] - placed[0]) * (0.05 + 0.9 * i / 8.0);
                const double ty = placed[3] + (placed[2] - placed[3]) * (0.05 + 0.9 * j / 8.0);
                // The eye's projection, then the focus pass's remap (clip.xy * scale + offset * w, w = 1).
                const double nx = (2 * tx - (t[1] + t[0])) / (t[1] - t[0]),
                             ny = (2 * ty - (t[2] + t[3])) / (t[2] - t[3]);
                const double fx = nx * rows[4 * e] + rows[4 * e + 2], fy = ny * rows[4 * e + 1] + rows[4 * e + 3];
                const double u = (fx + 1) / 2, v = (1 - fy) / 2;  // in the focus view (its half of the image)
                // The compositor: that half over the placed box.
                const double cx = placed[0] + u * (placed[1] - placed[0]), cy = placed[2] - v * (placed[2] - placed[3]);
                d.compose = std::max({d.compose, std::fabs(cx - tx), std::fabs(cy - ty)});
                // The pixel shader's map back: focus pixel -> eye pixel -> the eye's tangents.
                const float* m = rows + 8 + 8 * e;
                const double px = m[0] + u * g.focusW, py = m[1] + v * g.focusH;
                const double ex = m[2] + (px - m[0]) * m[4] - e * g.eyeW, ey = m[3] + (py - m[1]) * m[5];
                const double bx = t[0] + ex / g.eyeW * (t[1] - t[0]), by = t[2] - ey / g.eyeH * (t[2] - t[3]);
                d.pixelMap = std::max({d.pixelMap, std::fabs(bx - tx), std::fabs(by - ty)});
            }
    }
    return d;
}

void placement_checks() {
    // A Pimax Dream Air's eyes as located (canted: asymmetric left/right), a box wider than tall, the gaze off centre
    // and converged (each eye's own offset).
    const float tan[2][4] = {{-1.4335f, 1.0175f, 0.9845f, -0.9845f}, {-1.0175f, 1.4335f, 0.9845f, -0.9845f}};
    const float offset[2][2] = {{0.31f, -0.22f}, {0.24f, -0.22f}};
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.23;
    g.boxY = 0.20;
    std::memcpy(g.centre, offset, sizeof(offset));
    std::memcpy(g.given, offset, sizeof(offset));
    g.offAxis = true;
    mv::place_off_axis(g, tan);
    mv::focus_size(g, 2.75, 2.75);
    const Drift d = drift_of(g, tan, offset);
    float drawn[2][4], placed[2][4];
    double most = 0;
    for (int e = 0; e < 2; ++e) {
        mv::rendered_tangents(g, e, drawn[e]);
        simqvfr::offset_focus_tangents(tan[e], g.box, g.boxY, offset[e], placed[e]);
        for (int i = 0; i < 4; ++i) most = std::max(most, static_cast<double>(std::fabs(drawn[e][i] - placed[e][i])));
    }
    // 1e-4 tangents: under a tenth of a focus pixel at this density (a focus pixel ~4.5e-4 tangents here).
    const bool aligned = d.compose < 1e-4 && d.pixelMap < 1e-4 && most < 1e-4;
    check(aligned,
          "placement: the focus render lands where the compositor places it (both eyes, off-centre, 23% x 20%)");
    std::printf("d3d12 multiview gate F1a placement: drift compose=%.2e pixel_map=%.2e rect=%.2e (tangents) -> %s\n",
                d.compose, d.pixelMap, most, aligned ? "PASS" : "CHECK (see the FAIL lines)");
    // Control: the centres taken as NDC (run 3 A's placement): each eye off by its axis's NDC.
    mv::Geometry old = g;
    std::memcpy(old.centre, offset, sizeof(offset));
    const Drift o = drift_of(old, tan, offset);
    std::printf("d3d12 multiview gate F1a placement control: centres as NDC, drift compose=%.4f (tangents) -> %s\n",
                o.compose, o.compose > 1e-3 ? "FAIL as it must" : "CHECK (the control didn't fail)");
    // A symmetric eye: its axis is NDC 0, the two readings agree (a mod's NDC centres keep working).
    const float sym[2][4] = {{-1.2f, 1.2f, 1.0f, -1.0f}, {-1.2f, 1.2f, 1.0f, -1.0f}};
    mv::Geometry s = g;
    std::memcpy(s.given, offset, sizeof(offset));
    mv::place_off_axis(s, sym);
    check(s.centre[0][0] == offset[0][0] && s.centre[1][1] == offset[1][1],
          "placement: a symmetric FOV's axis is NDC 0 (off-axis and NDC centres agree)");
}

// ---- F1b stage 1 (post): the pure parts ----

void post_logic_checks() {
    // Dispatch cuts: ACE's 519x209 at 8x8 over 4152x1667 (a thread a pixel); 65x27 at 8x8 (8 pixels a thread each
    // way); ACE's 65x53 (8 pixels a thread across, 4 down: one eye at 4 each way fits it better: refused); one eye at a
    // thread a pixel (260x209); one eye at 8 pixels a thread (33x27: the atlas at 16 across, 8 down: refused).
    const uint32_t eight[3] = {8, 8, 1};
    mv::DispatchCut cut;
    const uint32_t full[3] = {519, 209, 1}, coarse[3] = {65, 27, 1}, ace65[3] = {65, 53, 1}, eye[3] = {260, 209, 1},
                   eye8[3] = {33, 27, 1};
    const bool a = mv::dispatch_cut(full, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.groups[0] == 350 &&
                   cut.groups[1] == 138 && cut.groups[2] == 1 && cut.perThread[0] == 1;
    const bool b = mv::dispatch_cut(coarse, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.perThread[0] == 8 &&
                   cut.perThread[1] == 8 && cut.groups[0] == 44 && cut.groups[1] == 18;
    const bool refused = !mv::dispatch_cut(eye, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.why;
    const bool refused8 = !mv::dispatch_cut(eye8, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.why;
    const bool refused65 = !mv::dispatch_cut(ace65, eight, 4152, 1667, 2 * 1400, 1100, cut) && cut.why;
    const uint32_t zero[3] = {0, 8, 1};
    const bool noThreads = !mv::dispatch_cut(full, zero, 4152, 1667, 2 * 1400, 1100, cut);
    check(a && b && refused && refused8 && refused65 && noThreads,
          "post: dispatch cuts by numthreads (a thread a pixel; 8 pixels a thread each way); per-eye dispatches at 1 "
          "and 8 pixels a thread refused, and one that fits an eye better than the atlas");
    // Control: the per-eye dispatch at 8 pixels a thread, taken as the atlas at 16 (the old rule), covers 2112 of the
    // focus views' 2800 pixels: half done, the other eye's constants.
    const uint64_t covered = 33ull * 8 * 8;
    std::printf(
        "d3d12 multiview gate F1b post cut: full=%ux%u coarse=%ux%u eye_refused=%d eye8_refused=%d "
        "ace65_refused=%d -> %s\n",
        350u, 138u, 44u, 18u, refused ? 1 : 0, refused8 ? 1 : 0, refused65 ? 1 : 0,
        a && b && refused && refused8 && refused65 && noThreads ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate F1b post cut control: the 8-pixel per-eye dispatch taken as the atlas covers %llu of "
        "2800 focus pixels -> %s\n",
        static_cast<unsigned long long>(covered), covered < 2800 ? "FAIL as it must" : "CHECK");
    // Veils: half to 1/32 of the atlas (either rounding), a per-eye texture and the atlas itself aren't.
    check(mv::veil_level(2076, 834, 4152, 1667) == 1 && mv::veil_level(2076, 833, 4152, 1667) == 1 &&
              mv::veil_level(519, 209, 4152, 1667) == 3 && mv::veil_level(2076, 1667, 4152, 1667) == 0 &&
              mv::veil_level(4152, 1667, 4152, 1667) == 0 && mv::veil_level(1, 1, 4152, 1667) == 0,
          "post: veils are the atlas at 1/2^k each way, not a per-eye texture or the atlas");
    // Slice-1 views: a TEXTURE2D SRV keeps its mips, a TEXTURE2DMS one becomes an MS array, a buffer view refused.
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D = {1, 3, 0, 0.5f};
    const bool srvOk = mv::slice_srv(sv) && sv.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                       sv.Texture2DArray.MostDetailedMip == 1 && sv.Texture2DArray.MipLevels == 3 &&
                       sv.Texture2DArray.FirstArraySlice == 1 && sv.Texture2DArray.ArraySize == 1 &&
                       sv.Texture2DArray.ResourceMinLODClamp == 0.5f;
    D3D12_SHADER_RESOURCE_VIEW_DESC ms{};
    ms.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    D3D12_SHADER_RESOURCE_VIEW_DESC buf{};
    buf.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Texture2D.MipSlice = 2;
    check(srvOk && mv::slice_srv(ms) && ms.Texture2DMSArray.FirstArraySlice == 1 && !mv::slice_srv(buf) &&
              mv::slice_uav(uv) && uv.Texture2DArray.MipSlice == 2 && uv.Texture2DArray.FirstArraySlice == 1,
          "post: slice-1 views of the game's room views (2D, 2D MS, UAV); other kinds refused");
    // The heap tail's ring: slots taken while their list isn't submitted, stamped at the submission, free once that
    // queue's fence passed them; a list reset unsubmitted gives them back.
    mv::DescriptorRing ring;
    ring.reset(100);
    uint64_t done[mv::DescriptorRing::kQueues] = {};
    uint32_t at = 0, at2 = 0, at3 = 0;
    bool r1 = ring.alloc(60, done, at) && at == 0 && !ring.alloc(60, done, at2) && ring.alloc(40, done, at2) &&
              at2 == 60 && ring.busy(done) == 100;
    ring.submit(0, 60, mv::DescriptorRing::stamp_of(0, 5));
    ring.submit(60, 40, mv::DescriptorRing::stamp_of(1, 3));
    const bool inFlight = !ring.alloc(10, done, at3);
    done[0] = 4;
    const bool notYet = !ring.alloc(10, done, at3);
    done[0] = 5;
    r1 = r1 && inFlight && notYet && ring.alloc(10, done, at3) && at3 == 0 && ring.busy(done) == 50;
    uint32_t at4 = 0;
    const bool pendingHeld = ring.alloc(10, done, at4) && at4 == 10;  // (never submitted: given back at its reset)
    ring.release(at4, 10);
    uint32_t at5 = 0;
    done[1] = 3;
    r1 = r1 && pendingHeld && ring.alloc(50, done, at5) && at5 == 20 && !ring.alloc(101, done, at);
    check(r1, "post: the heap tail's ring frees slots as our fence on their queue passes them, never while in flight");
    // Root shapes: a table's UAVs and unbounded UAV range, a heap the shaders index; a draw that may write a UAV.
    D3D12_DESCRIPTOR_RANGE1 rng[3] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 3},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT_MAX, 1, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0}};
    D3D12_ROOT_PARAMETER1 rps[3] = {};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[0].DescriptorTable = {1, rng};  // 3 SRVs
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[1].DescriptorTable = {2, rng};  // 3 SRVs and a UAV
    rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[2].DescriptorTable = {1, rng + 2};  // unbounded UAVs
    D3D12_ROOT_SIGNATURE_DESC1 rsd{3, rps, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const mv::RootShape rs = mv::root_shape(rsd);
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    const mv::RootShape direct = mv::root_shape(rsd);
    uint64_t bound[64] = {};
    bound[0] = 1;
    const bool srvOnly = !mv::draw_may_write_uav(rs, bound, 0);
    bound[1] = 1;
    const bool withUav = mv::draw_may_write_uav(rs, bound, 0);
    bound[1] = 0;
    bound[2] = 1;
    const bool unboundedUav = mv::draw_may_write_uav(rs, bound, 0);
    bound[2] = 0;
    const bool shapes = rs.params[1].used == 0xf && rs.params[1].uav == 0x8 && rs.params[2].unboundedUav &&
                        !rs.params[0].unboundedUav && !rs.directHeap && direct.directHeap;
    check(shapes && srvOnly && withUav && unboundedUav && mv::draw_may_write_uav(rs, bound, 1) &&
              mv::draw_may_write_uav(direct, bound, 0),
          "root shapes: UAV ranges and the heap indexed by the shaders read; a draw binding any may write a UAV");
    // Verdicts: a post (room in, room out), a histogram (other UAV), a scene draw (room depth), no room read.
    mv::PassTally t;
    t.roomSrv = 3;
    t.roomTarget = true;
    const bool d1 = mv::post_verdict(t, false) == mv::PostVerdict::kDouble;
    mv::PassTally h;
    h.roomSrv = 1;
    h.otherUav = 2;
    h.roomUav = 1;
    mv::PassTally sc = t;
    sc.roomDepth = true;
    mv::PassTally none;
    none.roomTarget = true;
    mv::PassTally rw;
    rw.roomUav = 2;
    mv::PassTally lib = t;
    lib.noTail = 1;  // (a library's own heap, NGX's: its dispatches can't be remade)
    mv::PassTally bindless = t;
    bindless.unboundedUav = 1;
    mv::PassTally indexed = t;
    indexed.directHeap = true;
    mv::PassTally hand = none;
    hand.hands = 1;  // (stage 3: the game's upscaler output read as our focus view)
    check(d1 && mv::post_verdict(h, true) == mv::PostVerdict::kOtherOutput &&
              mv::post_verdict(sc, false) == mv::PostVerdict::kDepthBound &&
              mv::post_verdict(none, false) == mv::PostVerdict::kNoRoomRead &&
              mv::post_verdict(rw, true) == mv::PostVerdict::kDouble &&
              mv::post_verdict(lib, false) == mv::PostVerdict::kNoTail &&
              mv::post_verdict(bindless, false) == mv::PostVerdict::kUnboundedUav &&
              mv::post_verdict(indexed, true) == mv::PostVerdict::kDirectHeap &&
              mv::post_verdict(hand, false) == mv::PostVerdict::kDouble,
          "post: verdicts (a post doubled; a histogram, a scene draw, a pass reading no room, an unbounded UAV range, "
          "a heap the shaders index kept single; a hand-back read doubled)");
    check(mv::per_eye_may_take(mv::PostVerdict::kDepthBound) && mv::per_eye_may_take(mv::PostVerdict::kNoRoomRead) &&
              !mv::per_eye_may_take(mv::PostVerdict::kUnrecorded) && !mv::per_eye_may_take(mv::PostVerdict::kRootUav),
          "post: a full-screen draw stage 1 refused goes on to stage 2 only as a scene draw");
    check(
        mv::display_referred(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) && mv::display_referred(DXGI_FORMAT_R10G10B10A2_UNORM) &&
            !mv::display_referred(DXGI_FORMAT_R11G11B10_FLOAT) && !mv::display_referred(DXGI_FORMAT_R16G16B16A16_FLOAT),
        "post: the focus image's source is a display format, never an HDR intermediate");
    // A full-screen draw's place: the whole atlas scissored to both focus views; the right eye's moved over its own.
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.focusW = 1400;
    g.focusH = 1100;
    D3D12_VIEWPORT vo{};
    D3D12_RECT so{};
    const bool whole = mv::post_draw_area(g, {0, 0, 4152, 1667, 0, 1}, vo, so) && so.right == 2800 && so.bottom == 1100;
    const bool right = mv::post_draw_area(g, {2076, 0, 2076, 1667, 0, 1}, vo, so) && vo.TopLeftX == 1400 &&
                       so.left == 1400 && so.right == 2800;
    const bool part = !mv::post_draw_area(g, {0, 0, 1038, 834, 0, 1}, vo, so);
    check(whole && right && part, "post: a full-screen draw's area (the atlas, one eye moved over its focus view)");
    // The veil's map is remap_rows' pixel map: a focus view's centre reads its box centre.
    g.box = 0.25;
    g.centre[0][0] = 0.1f;
    g.centre[1][1] = -0.2f;
    double eu = 0, ev = 0;
    const bool inLeft = mv::veil_eye_uv(g, (700.0) / 4152, 550.0 / 1667, eu, ev);
    const bool centreOk =
        inLeft && close_to(eu * 4152, 2076 * (1 + 0.1) / 2, 0.5) && close_to(ev * 1667, 1667 / 2.0, 0.5);
    const bool outside = !mv::veil_eye_uv(g, 3000.0 / 4152, 0.5, eu, ev) && close_to(eu, 3000.0 / 4152, 1e-12);
    check(centreOk && outside, "post: the veil's map sends a focus view's centre to its box centre, outside unchanged");

    // The final pass's viewport, traced from the submitted image to the atlas the room is laid out in: rooms of
    // 4152x1667 with a submitted image of 2076x833 (views side by side), per-eye images, the atlas size itself.
    {
        mv::Geometry fg;
        fg.eyeW = 2076;
        fg.eyeH = 1667;
        mv::SubmittedLayout pair;
        pair.on[0] = pair.on[1] = true;
        pair.x[1] = pair.w[0] = pair.w[1] = 1038;
        pair.h[0] = pair.h[1] = 833;
        D3D12_VIEWPORT out{};
        const bool wholeOk = !mv::final_viewport(fg, pair, {0, 0, 2076, 833, 0, 1}, 2076, 833, out) &&
                             out.Width == 4152 && out.Height == 1667 && out.TopLeftX == 0;
        const bool rightOk = !mv::final_viewport(fg, pair, {1038, 0, 1038, 833, 0, 1}, 2076, 833, out) &&
                             out.TopLeftX == 2076 && out.Width == 2076;
        mv::SubmittedLayout one;  // (a chain per eye: view 1's alone on this image)
        one.on[1] = true;
        one.w[1] = 1038;
        one.h[1] = 833;
        const bool perEye = !mv::final_viewport(fg, one, {0, 0, 1038, 833, 0, 1}, 1038, 833, out) &&
                            out.TopLeftX == 2076 && out.Width == 2076 && out.Height == 1667;
        const bool notSubmitted = mv::final_viewport(fg, {}, {0, 0, 2076, 833, 0, 1}, 2076, 833, out) != nullptr;
        const char* partWhy = mv::final_viewport(fg, pair, {0, 0, 2076, 400, 0, 1}, 2076, 833, out);
        DXGI_FORMAT ours{}, copy{};
        mv::final_formats(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, ours, copy);
        const bool srgb = ours == DXGI_FORMAT_R8G8B8A8_TYPELESS && copy == DXGI_FORMAT_R8G8B8A8_UNORM;
        mv::final_formats(DXGI_FORMAT_R10G10B10A2_UNORM, ours, copy);
        const bool ten = ours == DXGI_FORMAT_R10G10B10A2_TYPELESS && copy == DXGI_FORMAT_R10G10B10A2_UNORM;
        const bool msaa = mv::final_target_why(4, DXGI_FORMAT_R8G8B8A8_UNORM) != nullptr;
        // The focus image's copy group and UAV member of the submitted image's format (a BGRA sRGB chain: BGRA
        // typeless, written through BGRA UNORM); a depth chain's format is no group of ours.
        DXGI_FORMAT image{}, write{};
        const bool bgra = mv::focus_image_formats(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, image, write) &&
                          image == DXGI_FORMAT_B8G8R8A8_TYPELESS && write == DXGI_FORMAT_B8G8R8A8_UNORM;
        const bool depthNot =
            !mv::focus_image_formats(DXGI_FORMAT_D32_FLOAT, image, write) && image == DXGI_FORMAT_R8G8B8A8_UNORM;
        const bool ok =
            wholeOk && rightOk && perEye && notSubmitted && partWhy && srgb && ten && msaa && bgra && depthNot;
        std::printf(
            "d3d12 multiview gate F1b final logic: whole=%d right=%d per_eye=%d not_submitted=%d srgb=%d ten_bit=%d "
            "msaa_refused=%d image_bgra=%d image_depth_not=%d -> %s\n",
            wholeOk, rightOk, perEye, notSubmitted, srgb, ten, msaa, bgra, depthNot, ok ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b final logic control: a viewport over part of the image (%s) -> %s\n",
                    partWhy ? partWhy : "taken", partWhy ? "FAIL as it must" : "CHECK (taken)");
        check(ok, "post: the final pass's viewport traced from the submitted image to the atlas; its formats");
    }
    // The shown source's hysteresis (SourceGate, 90 fps frames, hold 2 s): a final pass steady for 2 s is shown; a
    // 1-frame gap (and a 2-frame one, within the grace) never changes it; a phase that comes and goes for under 2 s
    // never flips it; 2 s without a final pass shows the periphery alone (kNone), never the debug source; back after 2 s
    // steady. Control: hold 0 follows every frame (a 1-frame gap goes to none at once).
    {
        const uint64_t hold = 2000;
        auto atMs = [](int frame) { return static_cast<uint64_t>(frame) * 1000 / 90; };
        auto run = [&](mv::SourceGate& sg, uint32_t& since, int from, int to, bool final, uint64_t holdMs,
                       int& changes) {
            for (int f = from; f < to; ++f) {
                since = final ? 0 : since + 1;
                changes += mv::source_step(sg, mv::source_candidate(since, false, false), atMs(f), holdMs) ? 1 : 0;
            }
        };
        mv::SourceGate sg;
        uint32_t since = 1000;
        int changes = 0;
        run(sg, since, 0, 170, true, hold, changes);  // (1.9 s: not yet)
        const bool notYetShown = sg.shown == mv::FocusFrom::kNone;
        run(sg, since, 170, 200, true, hold, changes);
        const bool shown = sg.shown == mv::FocusFrom::kFinalPass && changes == 1;
        run(sg, since, 200, 203, false, hold, changes);  // (3 frames without: past the 2-frame grace)
        run(sg, since, 203, 300, true, hold, changes);
        const bool gapKept = sg.shown == mv::FocusFrom::kFinalPass && changes == 1;
        for (int f = 300; f < 700; f += 60) {  // (on 0.33 s, off 0.33 s: comes and goes)
            run(sg, since, f, f + 30, false, hold, changes);
            run(sg, since, f + 30, f + 60, true, hold, changes);
        }
        const bool flickerKept = sg.shown == mv::FocusFrom::kFinalPass && changes == 1;
        run(sg, since, 700, 900, false, hold, changes);  // (2 s without, past the grace)
        const bool gone = sg.shown == mv::FocusFrom::kNone && changes == 2;
        const bool neverDebug = sg.shown != mv::FocusFrom::kDebugFallback;
        run(sg, since, 900, 1100, true, hold, changes);
        const bool back = sg.shown == mv::FocusFrom::kFinalPass && changes == 3;
        // A held frame (the check's verdict, a passing hold) is a candidate of none; the post chain's room output only
        // without a final pass.
        const bool heldNone = mv::source_candidate(0, true, true) == mv::FocusFrom::kNone &&
                              mv::source_candidate(5, true, false) == mv::FocusFrom::kRoomOutput &&
                              mv::source_candidate(1, true, false) == mv::FocusFrom::kFinalPass;
        mv::SourceGate c;
        uint32_t cs = 1000;
        int cChanges = 0;
        run(c, cs, 0, 10, true, 0, cChanges);
        run(c, cs, 10, 13, false, 0, cChanges);
        const bool ctlFlips = c.shown == mv::FocusFrom::kNone;
        const bool ok = notYetShown && shown && gapKept && flickerKept && gone && neverDebug && back && heldNone;
        std::printf(
            "d3d12 multiview gate F1b source hysteresis: not_yet=%d shown=%d gap_kept=%d flicker_kept=%d "
            "gone_after_2s=%d never_debug=%d back=%d held_none=%d changes=%d -> %s\n",
            notYetShown, shown, gapKept, flickerKept, gone, neverDebug, back, heldNone, changes,
            ok ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b source hysteresis control: hold 0, a 3-frame gap, shown=%d -> %s\n",
                    static_cast<int>(c.shown), ctlFlips ? "FAIL as it must" : "CHECK (kept)");
        check(ok && ctlFlips,
              "source: shown after 2 s steady, kept through gaps and flicker under 2 s, the periphery alone after 2 s "
              "without, never the debug source");
    }
    // The scene colour room by D3D12 facts (pick_scene, PassGraph::ancestor): the stereo passes' colour target the
    // final pass's input descends from, whatever its format, size or the pass order; without a path, the most
    // colour-like format class then the most drawn; never a non-colour target (depth, flags). Control: no candidate.
    {
        static const int scene16 = 0, scene11 = 0, other11 = 0, flags = 0, mid = 0, ngx = 0, input = 0, depthT = 0;
        auto cands = [&](DXGI_FORMAT a, DXGI_FORMAT b) {
            return std::vector<mv::SceneCandidate>{{&scene16, a, 10},
                                                   {&other11, b, 50},
                                                   {&flags, DXGI_FORMAT_R8_UINT, 500},
                                                   {&depthT, DXGI_FORMAT_R32_FLOAT, 900}};
        };
        bool allOk = true;
        int tried = 0;
        // (pass orders: the chain written in either order, an edge from last frame; formats: the scene in RGBA16F or
        // R11G11B10 with a more colour-like decoy drawn more)
        const DXGI_FORMAT formats[2][2] = {{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT},
                                           {DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT}};
        for (int order = 0; order < 3; ++order)
            for (const auto& f : formats) {
                mv::PassGraph graph;
                if (order == 0) {  // scene -> mid (a pass) -> ngx (an unseen writer) -> input
                    graph.wrote(&mid, &scene16);
                    graph.wrote(&ngx, &mid);
                    graph.wrote(&input, &ngx);
                } else if (order == 1) {  // the same edges recorded backwards, flags read on the way
                    graph.wrote(&input, &ngx);
                    graph.wrote(&ngx, &mid);
                    graph.wrote(&ngx, &flags);
                    graph.wrote(&mid, &scene16);
                } else {  // the first edges last frame's
                    graph.wrote(&mid, &scene16);
                    graph.next_frame();
                    graph.wrote(&ngx, &mid);
                    graph.wrote(&input, &ngx);
                }
                const auto c = cands(f[0], f[1]);
                std::vector<const void*> path;
                const void* anc = graph.ancestor(
                    &input,
                    [&](const void* x) {
                        return std::any_of(c.begin(), c.end(), [&](const mv::SceneCandidate& k) {
                            return k.room == x && mv::colour_rank(k.format) > 0;
                        });
                    },
                    &path);
                int how = -1;
                const void* pick = mv::pick_scene(c, anc, how);
                const bool ok = pick == &scene16 && how == 1 && path.size() == 4 && path.front() == &input &&
                                path.back() == &scene16;
                allOk = allOk && ok;
                ++tried;
            }
        // No path: the most colour-like class first (R11G11B10 over RGBA16F), then the most drawn; never flags/depth.
        int how = -1;
        const auto c = cands(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT);
        const bool fallback = mv::pick_scene(c, nullptr, how) == &other11 && how == 2;
        const auto same = std::vector<mv::SceneCandidate>{{&scene16, DXGI_FORMAT_R16G16B16A16_FLOAT, 10},
                                                          {&scene11, DXGI_FORMAT_R16G16B16A16_FLOAT, 40}};
        const bool mostDrawn = mv::pick_scene(same, nullptr, how) == &scene11 && how == 2;
        const bool notFlags = mv::pick_scene(c, &flags, how) == &other11 && how == 2;  // (a non-colour ancestor)
        const auto noColour = std::vector<mv::SceneCandidate>{{&flags, DXGI_FORMAT_R8_UINT, 5}};
        const bool ctlNone = mv::pick_scene(noColour, nullptr, how) == nullptr && how == 0;
        const bool ok = allOk && fallback && mostDrawn && notFlags;
        std::printf(
            "d3d12 multiview gate F1b scene colour: lineage=%d of %d (orders x formats) fallback_class=%d "
            "most_drawn=%d not_flags=%d -> %s\n",
            allOk ? tried : 0, tried, fallback, mostDrawn, notFlags, ok ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b scene colour control: only a flags target drawn, picked=%d -> %s\n",
                    ctlNone ? 0 : 1, ctlNone ? "FAIL as it must" : "CHECK (picked one)");
        check(ok && ctlNone,
              "scene colour: the stereo colour target the final pass's input descends from (any format, pass order, "
              "an edge from last frame); else the most colour-like most drawn; never flags or depth");
    }
    // Slice 1's freshness by D3D12 semantics: a write window (a write state entered and left) with work whose writes
    // aren't enumerated is an unseen writer's slice-0 write, its input the room made readable as it opened; a plain
    // round trip is no write (the control). A stale slice 1 is filled by copy (same samples) or resolve (multisampled
    // source), never across formats that don't copy.
    {
        const D3D12_RESOURCE_STATES rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        static const int input = 0;
        mv::SliceWrites w;
        mv::slice_written(w, 1, true);
        mv::slice_transition(w, 2, srv, uav, 5, &input, 1);
        const bool unseen = mv::slice_transition(w, 3, uav, srv, 6) && mv::slice1_stale(w) && w.from == &input &&
                            w.why == mv::kUnseenWriter;
        mv::SliceWrites trip;
        mv::slice_written(trip, 1, true);
        mv::slice_transition(trip, 2, srv, rt, 7);
        const bool roundTrip = !mv::slice_transition(trip, 3, rt, srv, 7) && !mv::slice1_stale(trip);
        mv::SliceWrites seen;  // (a seen write in the window closes it: no unseen writer after it)
        mv::slice_transition(seen, 1, srv, uav, 8);
        mv::slice_written(seen, 2, true);
        const bool seenClosed = !mv::slice_transition(seen, 3, uav, srv, 9) && !mv::slice1_stale(seen);
        mv::SliceWrites single;
        mv::slice_written(single, 4, false, &input, "kept single");
        const bool singleStale = mv::slice1_stale(single);
        const bool fills =
            mv::slice_fill(1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, DXGI_FORMAT_R16G16B16A16_TYPELESS) ==
                mv::SliceFill::kCopy &&
            mv::slice_fill(4, DXGI_FORMAT_R11G11B10_FLOAT, 1, DXGI_FORMAT_R11G11B10_FLOAT) == mv::SliceFill::kResolve &&
            mv::slice_fill(1, DXGI_FORMAT_R16G16B16A16_FLOAT, 1, DXGI_FORMAT_R11G11B10_FLOAT) == mv::SliceFill::kNone &&
            mv::slice_fill(1, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, DXGI_FORMAT_R16G16B16A16_FLOAT) ==
                mv::SliceFill::kNone;
        const bool ok = unseen && roundTrip && seenClosed && singleStale && fills;
        std::printf(
            "d3d12 multiview gate F1b freshness logic: unseen=%d round_trip_clean=%d seen_closes=%d single_stale=%d "
            "fills=%d -> %s\n",
            unseen, roundTrip, seenClosed, singleStale, fills, ok ? "PASS" : "CHECK (see above)");
        mv::SliceWrites ctl;  // the control: the same window without unseen work counted as a write
        mv::slice_written(ctl, 1, true);
        mv::slice_transition(ctl, 2, srv, uav, 5);
        const bool ctlStale = mv::slice_transition(ctl, 3, uav, srv, 5);
        std::printf(
            "d3d12 multiview gate F1b freshness logic control: a round trip with no unseen work, stale=%d -> %s\n",
            ctlStale, ctlStale ? "CHECK (a round trip read as a write)" : "FAIL as it must");
        check(ok && !ctlStale,
              "freshness: an unseen writer told from a state round trip; kept-single writes leave slice 1 stale; fills "
              "by copy or resolve only");
    }
    // The fill's walk up a lineage: C (stale) <- B (stale) <- A (fresh): filled from A, two steps up; a step of another
    // format stops it (other content), a cycle stops it. The control: the same walk with A stale too finds nothing.
    {
        static const int na = 0, nb = 0, nc = 0, nx = 0;
        struct N {
            const void* id;
            mv::FillNode n;
        };
        std::vector<N> nodes;
        auto node = [&](const void* id, uint64_t s0, uint64_t s1, const void* from, DXGI_FORMAT f) {
            mv::FillNode n;
            n.w.slice0 = s0;
            n.w.slice1 = s1;
            n.w.from = from;
            n.samples = 1;
            n.format = f;
            nodes.push_back({id, n});
        };
        auto lookup = [&](const void* id, mv::FillNode& out) {
            for (const N& k : nodes)
                if (k.id == id) return out = k.n, true;
            return false;
        };
        const DXGI_FORMAT hdr = DXGI_FORMAT_R11G11B10_FLOAT;
        node(&na, 1, 1, nullptr, hdr);
        node(&nb, 3, 2, &na, hdr);
        const void* path[mv::kFillHops];
        uint32_t hops = 0;
        const char* why = nullptr;
        const bool twoUp = mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why) == &na && hops == 2;
        nodes.clear();
        node(&na, 1, 1, nullptr, hdr);
        node(&nb, 3, 2, &na, DXGI_FORMAT_R16G16B16A16_FLOAT);
        const bool otherFormat = !mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why);
        nodes.clear();
        node(&nb, 3, 2, &nx, hdr);
        node(&nx, 3, 2, &nb, hdr);
        const bool cycle = !mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why);
        nodes.clear();
        node(&na, 2, 1, nullptr, hdr);
        node(&nb, 3, 2, &na, hdr);
        const bool ctlFound = mv::fill_walk(&nc, &nb, 1, hdr, lookup, path, hops, why) != nullptr;
        // The pass graph: a stale read by a pass whose output reaches the final pass holds (its path named); one whose
        // output the final pass never reads doesn't; with no final pass seen, every stale read holds (as before).
        mv::PassGraph pg;
        pg.wrote(mv::final_root(), &nc);  // the final pass reads C
        pg.wrote(&nc, &nb);               // C written from B (e.g. NGX's)
        pg.wrote(&nx, &na);               // X written from A: nothing reads X
        mv::PassGraph::Stale onPath, offPath;
        onPath.room = &na;  // (a pass that wrote B from a stale A)
        onPath.outs[0] = &nb;
        onPath.nOuts = 1;
        offPath.room = &na;
        offPath.outs[0] = &nx;
        offPath.nOuts = 1;
        std::vector<const void*> p;
        const bool feeds = pg.feeds(onPath, p) && p.size() == 4 && p[0] == mv::final_root() && p[1] == &nc &&
                           p[2] == &nb && p[3] == &na;
        const bool notFeeds = !pg.feeds(offPath, p);
        pg.next_frame();  // (last frame's edges still count)
        const bool lastFrame = pg.rooted() && pg.feeds(onPath, p);
        pg.next_frame();
        const bool unrooted = !pg.rooted();
        const bool ok = twoUp && otherFormat && cycle && feeds && notFeeds && lastFrame && unrooted;
        std::printf(
            "d3d12 multiview gate F1b fill walk and pass graph logic: two_up=%d other_format_stops=%d cycle_stops=%d "
            "on_path=%d off_path_free=%d last_frame=%d unrooted=%d -> %s\n",
            twoUp, otherFormat, cycle, feeds, notFeeds, lastFrame, unrooted, ok ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate F1b fill walk and pass graph logic control: every ancestor stale, found=%d -> %s\n",
            ctlFound, ctlFound ? "CHECK (a stale ancestor used)" : "FAIL as it must");
        check(
            ok && !ctlFound,
            "fill walk: the nearest fresh ancestor of one format, past stale ones; pass graph: a stale read holds only "
            "on the final pass's path");
    }
    // The check's verdict: three checks in a row with the focus's luma off the eye's by more than 10% hold the focus
    // image (a milky or dark focus); two don't; one in range clears it.
    {
        uint32_t bad = 0;
        double ratio = 0;
        const bool two = !mv::check_ratio(0.30, 0.50, ratio, bad, 3) && !mv::check_ratio(0.30, 0.50, ratio, bad, 3);
        const bool third = mv::check_ratio(0.30, 0.50, ratio, bad, 3);
        const bool clears = !mv::check_ratio(0.49, 0.50, ratio, bad, 3) && bad == 0;
        const bool darkOk = !mv::check_ratio(0.001, 0.01, ratio, bad, 1);
        std::printf("d3d12 multiview gate F1b check logic: two_kept=%d clears=%d dark_no_verdict=%d -> %s\n", two,
                    clears, darkOk, two && clears && darkOk ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate F1b check logic control: a focus at 0.6 of the eye three times, held=%d -> %s\n",
            third, third ? "FAIL as it must" : "CHECK (not held)");
        check(two && third && clears && darkOk, "check: the focus held after 3 mismatched checks in a row, not before");
        // A dim scene (night): 0.030 against 0.036 is a ratio of 0.83 but within the floor: never held. The race's
        // tonemap-less focus (0.215 against 0.286) still is. Control: the ratio alone holds the dim one.
        uint32_t dimBad = 0, raceBad = 0, ratioOnlyBad = 0;
        bool dimHeld = false, raceHeld = false;
        for (int i = 0; i < 3; ++i) {
            dimHeld = mv::check_ratio(0.030, 0.036, ratio, dimBad, 3) || dimHeld;
            raceHeld = mv::check_ratio(0.215, 0.286, ratio, raceBad, 3);
            const double r0 = 0.030 / 0.036;
            ratioOnlyBad = r0 >= 0.9 && r0 <= 1.1 ? 0 : ratioOnlyBad + 1;
        }
        const bool floorOk = !dimHeld && dimBad == 0 && raceHeld;
        std::printf("d3d12 multiview gate F1b check floor: dim_held=%d race_held=%d -> %s\n", dimHeld, raceHeld,
                    floorOk ? "PASS" : "CHECK (see above)");
        std::printf("d3d12 multiview gate F1b check floor control: the ratio alone, a dim 0.83 held=%d -> %s\n",
                    ratioOnlyBad >= 3, ratioOnlyBad >= 3 ? "FAIL as it must" : "CHECK (not held)");
        check(floorOk && ratioOnlyBad >= 3,
              "check: a dim scene within the absolute floor of the eye is never held; a darker focus image still is");
    }
    // Log once: a swap chain's three images in turn (30 frames) named 3 times; a mask index naming two textures in turn,
    // twice. Control: the last one only remembered (the old lines): every frame.
    {
        mv::SeenOnce<const void*, 8> images;
        mv::SeenOnce<uint64_t, 256> verdicts;
        int imageLines = 0, verdictLines = 0, oldImageLines = 0, oldVerdictLines = 0;
        int img[3] = {};
        const void* last = nullptr;
        int lastVerdict = -1;
        for (int f = 0; f < 30; ++f) {
            const void* x = &img[f % 3];
            imageLines += images.first(x) ? 1 : 0;
            oldImageLines += x != last ? 1 : 0;
            last = x;
            const int v = f % 2;  // (not a room / not produced, in turn)
            verdictLines += v != lastVerdict && verdicts.first(uint64_t(v) << 48 | uint64_t(v + 1)) ? 1 : 0;
            oldVerdictLines += v != lastVerdict ? 1 : 0;
            lastVerdict = v;
        }
        const bool onceOk = imageLines == 3 && verdictLines == 2;
        std::printf("d3d12 multiview gate log once: image lines %d of 30 frames, mask verdict lines %d -> %s\n",
                    imageLines, verdictLines, onceOk ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate log once control: the last one remembered, %d and %d lines -> %s\n",
                    oldImageLines, oldVerdictLines,
                    oldImageLines == 30 && oldVerdictLines == 30 ? "FAIL as it must" : "CHECK");
        check(onceOk && oldImageLines == 30 && oldVerdictLines == 30,
              "log once: values that come back in turn are named once, not every frame");
    }
    // The display tail: the final pass reads L2 <- L1 <- N (two display-referred textures after an HDR image): both
    // followed, N the head; L1 outside the room is ours. The tonemap (L1's pass) also reads a 256x16 RGBA8 colour LUT:
    // a side input, read as it is and not followed (before this it refused the tail: a display-referred texture outside
    // the room). Controls: a half-atlas RGBA8 input (the eyes at another scale) and an unseen writer still refuse, named.
    {
        int n = 0, l1 = 0, l2 = 0, lut = 0, half = 0;
        auto kindOf = [&](const void* x) {
            return x == &l2    ? mv::TailNode::kRoom
                   : x == &l1  ? mv::TailNode::kOurs
                   : x == &lut ? mv::TailNode::kSide
                               : mv::TailNode::kScaled;
        };
        auto fmt = [&](const void* x) { return x == &n ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; };
        mv::PassGraph pg;
        pg.wrote(&l1, &n);
        pg.wrote(&l1, &lut);
        pg.wrote(&l2, &l1);
        pg.wrote(mv::final_root(), &l2);
        const mv::DisplayTail dt = mv::display_tail(pg, &l2, kindOf, fmt);
        const bool chainOk = !dt.why && dt.rooms.size() == 2 && dt.rooms[0] == &l2 && dt.rooms[1] == &l1 &&
                             dt.kinds[1] == mv::TailNode::kOurs && dt.heads.size() == 1 && dt.heads[0] == &n &&
                             dt.sides.size() == 1 && dt.sides[0] == &lut;
        // (the old rule: a display-referred input outside the room refuses: the LUT as one ours can't stand in for)
        auto oldKind = [&](const void* x) {
            return x == &l2 ? mv::TailNode::kRoom : x == &lut || x == &l1 ? mv::TailNode::kNo : mv::TailNode::kScaled;
        };
        const mv::DisplayTail old = mv::display_tail(pg, &l2, oldKind, fmt);
        const bool mismatch = mv::scene_feed_mismatch(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT) &&
                              !mv::scene_feed_mismatch(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT) &&
                              !mv::scene_feed_mismatch(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM);
        mv::PassGraph pc;  // (L1's pass reads a half-atlas RGBA8 image)
        pc.wrote(&l1, &n);
        pc.wrote(&l1, &half);
        pc.wrote(&l2, &l1);
        const mv::DisplayTail c = mv::display_tail(pc, &l2, kindOf, fmt);
        mv::PassGraph pu;  // (L1's writer never seen)
        pu.wrote(&l2, &l1);
        const mv::DisplayTail u = mv::display_tail(pu, &l2, kindOf, fmt);
        std::printf(
            "d3d12 multiview gate F1 display tail logic: chain=%d (ours=%d side_skipped=%zu) mismatch=%d "
            "unseen_refused=%d (named %d) -> %s\n",
            chainOk, chainOk && dt.kinds[1] == mv::TailNode::kOurs, dt.sides.size(), mismatch, u.why != nullptr,
            u.blocker == &l1, chainOk && mismatch && u.why && u.blocker == &l1 ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate F1 display tail logic control: the old rule on the LUT refused=%d; a half-atlas "
            "input "
            "refused=%d (named %d) -> %s\n",
            old.why != nullptr, c.why != nullptr, c.blocker == &half,
            old.why && c.why && c.blocker == &half ? "FAIL as it must" : "CHECK (followed)");
        check(chainOk && mismatch && u.why && u.blocker == &l1 && old.why && c.why && c.blocker == &half,
              "display tail: the image's lineage followed through rooms and textures of ours, side inputs (a LUT) "
              "read as they are; the eyes at another scale or an unseen writer refuse, the texture named");
    }
    // MSAA: ACE's x2/x4/x8 (a 4-sample scene colour, the final pass's input written by its own compute resolve, not a
    // room): the focus views off on purpose; single-sampled (DLAA), a lineage of rooms (a resolve we make for slice 1
    // too): on. Control: the old rule (never off) shows the luma-tripping focus at x4.
    {
        const bool x4 = mv::msaa_focus_off(4, false, true, false), x2 = mv::msaa_focus_off(2, false, true, true),
                   x8NoLineage = mv::msaa_focus_off(8, true, false, true),
                   dlaa = mv::msaa_focus_off(1, false, true, false),
                   roomResolve = mv::msaa_focus_off(4, true, true, true),
                   noScene = mv::msaa_focus_off(0, false, false, false);
        const bool ok = x4 && x2 && x8NoLineage && !dlaa && !roomResolve && !noScene;
        std::printf(
            "d3d12 multiview gate msaa focus off: x4=%d x2=%d x8_no_lineage=%d dlaa=%d room_resolve=%d no_scene=%d -> "
            "%s\n",
            x4, x2, x8NoLineage, dlaa, roomResolve, noScene, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate msaa focus off control: the old rule at x4, focus shown=1 -> FAIL as it must\n");
        check(ok, "msaa: the focus views off while the game's own resolve feeds the final pass, on single-sampled");
    }
    // ACE's flags pass: a stereo pair each a quarter of its 4152-wide target (1038 wide) widened to the halves, its
    // scissors too; an eye-wide pair and a pair in another target left as they are. Control: the pair as it is puts
    // the right eye's flags at x 1038-2075, where the composite reading the right eye at x 2076-4151 finds none.
    {
        const D3D12_VIEWPORT quarter[2] = {{0, 0, 1038, 1667, 0, 1}, {1038, 0, 1038, 1667, 0, 1}},
                             eyeWide[2] = {{0, 0, 2076, 1667, 0, 1}, {2076, 0, 2076, 1667, 0, 1}};
        const D3D12_RECT rq[2] = {{0, 0, 1038, 1667}, {1038, 0, 2076, 1667}};
        D3D12_VIEWPORT out[2], untouched[2];
        D3D12_RECT ro[2];
        const bool widened = mv::quarter_stereo_widen(quarter, 4152, out) && out[0].Width == 2076 &&
                             out[1].TopLeftX == 2076 && out[1].Width == 2076 && out[1].Height == 1667;
        const bool rects = mv::quarter_stereo_widen(rq, 4152, ro) && ro[0].right == 2076 && ro[1].left == 2076 &&
                           ro[1].right == 4152 && ro[1].bottom == 1667;
        const bool left = !mv::quarter_stereo_widen(eyeWide, 4152, untouched) &&
                          !mv::quarter_stereo_widen(quarter, 2076, untouched) &&
                          !mv::quarter_stereo_widen(quarter, 0, untouched);
        const bool ok = widened && rects && left;
        std::printf("d3d12 multiview gate flags width: quarter pair widened=%d scissors=%d others left=%d -> %s\n",
                    widened, rects, left, ok ? "PASS" : "CHECK");
        const bool controlMiss = quarter[1].TopLeftX + quarter[1].Width <= 2076;  // (the right eye's flags as drawn)
        std::printf(
            "d3d12 multiview gate flags width control: the pair as it is, the right eye's flags end at x %.0f "
            "(its composite reads 2076-4151) -> %s\n",
            quarter[1].TopLeftX + quarter[1].Width, controlMiss ? "FAIL as it must" : "CHECK");
        check(ok && controlMiss,
              "flags: a quarter-width stereo pair widened to its target's halves, others as they are");
    }
    // The same pair into a target that isn't a room (rooms off, or the memory guard refused it): measured against that
    // target, as the replay does; the switch off or the mod not opted in leaves it. Control: the rule before (a room's
    // width only) gives no width for it, so the left eye's flags stay squeezed.
    {
        const D3D12_VIEWPORT quarter[2] = {{0, 0, 1038, 1667, 0, 1}, {1038, 0, 1038, 1667, 0, 1}};
        D3D12_VIEWPORT out[2];
        const uint64_t plainW = mv::quarter_widen_width(true, true, 0, 4152);
        const bool plainOk = plainW == 4152 && mv::quarter_stereo_widen(quarter, plainW, out) && out[0].Width == 2076;
        const bool roomFirst = mv::quarter_widen_width(true, true, 2076, 4152) == 2076;
        const bool offLeft = mv::quarter_widen_width(true, false, 0, 4152) == 0 &&
                             mv::quarter_widen_width(false, true, 0, 4152) == 0 &&
                             mv::quarter_widen_width(true, true, 0, 0) == 0;
        const bool ok = plainOk && roomFirst && offLeft;
        std::printf(
            "d3d12 multiview gate flags width plain: non-room target width=%llu widened=%d room first=%d off left=%d "
            "-> %s\n",
            static_cast<unsigned long long>(plainW), plainOk, roomFirst, offLeft, ok ? "PASS" : "CHECK");
        const auto before = [](bool optIn, bool on, uint64_t room) { return optIn && on && room ? room : 0; };
        const uint64_t was = before(true, true, 0);
        std::printf("d3d12 multiview gate flags width plain control: the rule before, non-room width=%llu -> %s\n",
                    static_cast<unsigned long long>(was), was == 0 ? "FAIL as it must" : "CHECK");
        check(ok && was == 0, "flags: a quarter-width pair into a target that isn't a room widened all the same");
    }
    // ACE's transparency composite (reads oitAccumulation, oitReveal and flags, all drawn by the stereo passes; writes
    // the scene colour): made again with the chain off; not a pass reading a room no stereo pass drew (a post's own
    // output), one reading the scene colour, one reading an eye-layout texture, nor one into another target. Control:
    // the switch off (ace_multiview_oit_composite=0, the rule before): kept single, the focus views get no spray.
    {
        const bool oit = mv::scene_composite(true, true, 3, 3, false, 0, 0, 0),
                   undrawn = mv::scene_composite(true, true, 3, 2, false, 0, 0, 0),
                   readsScene = mv::scene_composite(true, true, 3, 3, true, 0, 0, 0),
                   eyeLayout = mv::scene_composite(true, true, 3, 3, false, 1, 0, 0),
                   otherTarget = mv::scene_composite(true, false, 3, 3, false, 0, 0, 0),
                   off = mv::scene_composite(false, true, 3, 3, false, 0, 0, 0);
        const bool ok = oit && !undrawn && !readsScene && !eyeLayout && !otherTarget;
        std::printf(
            "d3d12 multiview gate oit composite: composite=%d undrawn_read=%d reads_scene=%d eye_layout=%d "
            "other_target=%d -> %s\n",
            oit, undrawn, readsScene, eyeLayout, otherTarget, ok ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate oit composite control: the switch off, made again=%d -> %s\n", off,
                    off ? "CHECK" : "FAIL as it must");
        check(ok && !off, "post: the scene colour's composite made again with the chain off, nothing else");
    }
    // The composite's inputs as the service books them, in the f1d30 run's order (its "post: pipeline ... 8a58c180e8dc2687
    // ... the post chain off ... (tables: room SRV 3, ...)" lines, six of them, no composite line): the stereo opaque
    // pass (scene colour, depth), the flags pair (flags, its depth), then ACE's per-eye transparents, one pass an eye
    // writing oitAccumulation as render target 0 and oitReveal as render target 1 over the scene depth, then the
    // composite reading accumulation, reveal and flags into the scene colour. Every target of a pass with focus draws
    // counts, so all three reads are drawn. Control: only each pass's first render target booked (the rule the run
    // had, the debug source's tallies): the reveal isn't, the composite stays single.
    {
        int sceneC = 0, depth = 0, flags = 0, flagsDepth = 0, accum = 0, reveal = 0;
        const void* opaque[] = {&sceneC, &depth};
        const void* flagsPass[] = {&flags, &flagsDepth};
        const void* oit[] = {&accum, &reveal, &depth};
        const void* reads[] = {&accum, &reveal, &flags};
        auto composite = [&](bool firstOnly) {
            mv::SliceDrawn d;
            d.frame();  // (a frame before: nothing)
            d.pass(opaque, firstOnly ? 1 : 2, 40);
            d.pass(flagsPass, firstOnly ? 1 : 2, 12);
            d.pass(oit, firstOnly ? 1 : 3, 3);  // left eye's per-eye pass, made again into its focus view
            d.pass(oit, firstOnly ? 1 : 3, 3);  // right eye's
            uint32_t drawn = 0;
            for (const void* r : reads) drawn += d.drawn(r) ? 1 : 0;
            const bool made = mv::scene_composite(true, true, 3, drawn, false, 0, 0, 0);
            return std::make_pair(made, drawn);
        };
        const auto now = composite(false), old = composite(true);
        mv::SliceDrawn stale;  // (a room drawn two frames ago no longer counts)
        stale.pass(oit, 3, 1);
        stale.frame();
        stale.frame();
        const bool ok = now.first && now.second == 3 && !stale.drawn(&reveal);
        std::printf(
            "d3d12 multiview gate oit composite inputs: f1d30 order, reads drawn=%u of 3 made_again=%d "
            "stale_2_frames=%d "
            "-> %s\n",
            now.second, now.first ? 1 : 0, stale.drawn(&reveal) ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate oit composite inputs control: each pass's first target only (the run's rule), reads "
            "drawn=%u of 3 made_again=%d -> %s\n",
            old.second, old.first ? 1 : 0, !old.first ? "FAIL as it must" : "CHECK");
        // The spray's depth fade, as f1d30 logged it: "the index at register 90.x (slot 0) read 41 at a draw of
        // pipeline ...: texture 000001B17E7E7EC0 4152x1667 fmt 41 mips 12 (a room)", "focus aa: depth from the
        // scene's depth target 000001B17E4214E0 (fmt 39), not the depth texture the game hands its upscaler (room
        // 000001B17E7E7EC0, fmt 41, 12 mips: made from it by a pass kept single, its slice 1 not drawn)", and that index
        // (b0's 90.x, frameData.depthBindlessIndex) in one slot with the AO mask's (b1's 90.x). The texture is a depth
        // derivative: its slot reads our depth copy's slice 1; the two indices get slots of their own. Controls: the
        // slot as it was (the register only: one slot, one of them waits) and the texture's slice 1 drawn (its own).
        const bool fade = mv::depth_derivative(1, true, true, 1, false, true),
                   ownSlice = mv::depth_derivative(1, true, true, 1, true, true),
                   noLineage = mv::depth_derivative(1, true, true, 0, false, true),
                   staleCopy = mv::depth_derivative(1, true, true, 1, false, false),
                   msaa = mv::depth_derivative(4, true, true, 1, false, true),
                   colour = mv::depth_derivative(1, false, true, 1, false, true);
        const int fadeSlot = dxil::mask_slot(0, 90, 0), aoSlot = dxil::mask_slot(1, 90, 0),
                  shadowSlot = dxil::mask_slot(1, 89, 2), otherSlot = dxil::mask_slot(1, 91, 0);
        const bool apart = fadeSlot != aoSlot && fadeSlot != shadowSlot && fadeSlot != otherSlot &&
                           aoSlot != shadowSlot && aoSlot != otherSlot && shadowSlot != otherSlot;
        // (the rule before: the register and component only, the buffer left out)
        const auto oldSlot = [](uint32_t, int reg, int comp) { return (reg * 4 + comp) & 7; };
        const bool oldShared = oldSlot(0, 90, 0) == oldSlot(1, 90, 0);
        const bool fadeOk = fade && !ownSlice && !noLineage && !staleCopy && !msaa && !colour && apart;
        std::printf(
            "d3d12 multiview gate depth fade: 7EC0 (fmt 41, 1 pass from the depth, slice 1 not drawn) -> our depth "
            "copy=%d; slots b0 90.x=%d b1 90.x=%d b1 89.z=%d b1 91.x=%d apart=%d; own slice 1=%d no lineage=%d stale "
            "copy=%d msaa=%d colour=%d -> %s\n",
            fade, fadeSlot, aoSlot, shadowSlot, otherSlot, apart, ownSlice, noLineage, staleCopy, msaa, colour,
            fadeOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate depth fade control: the slot by register only, b0 90.x and b1 90.x share=%d (the "
            "depth fade waits while the AO mask is resolved: the eye's depth at focus coordinates) -> %s\n",
            oldShared ? 1 : 0, oldShared ? "FAIL as it must" : "CHECK");
        check(fadeOk && oldShared,
              "masks: a depth derivative's screen-space read takes our depth copy; the depth fade's index and the AO "
              "mask's in slots of their own");
        // Each refusal named (the line says which condition kept the depth fade on the eye's): focus AA's copy missing,
        // MSAA, lineage, three passes up.
        const char* noCopy = mv::depth_derivative_why(1, true, false, true, 1, false, true);
        const char* ms4 = mv::depth_derivative_why(4, true, true, true, 1, false, true);
        const char* far3 = mv::depth_derivative_why(1, true, true, true, 3, false, true);
        const bool named = noCopy && std::strstr(noCopy, "focus_aa") && ms4 && std::strstr(ms4, "MSAA") && far3 &&
                           std::strstr(far3, "three") && !mv::depth_derivative_why(1, true, true, true, 2, false, true);
        std::printf("d3d12 multiview gate depth fade reasons: no copy \"%s\"; msaa \"%s\"; 3 passes \"%s\" -> %s\n",
                    noCopy ? noCopy : "-", ms4 ? ms4 : "-", far3 ? far3 : "-", named ? "PASS" : "CHECK");
        check(named, "masks: each depth-derivative refusal has its own reason");
        // MSAA (b)'s read of the multisampled rooms: a read-only depth (DEPTH_READ, 0x20) is a read state; COMMON and
        // the write states aren't; its depth view only over a typeless 32-bit depth, never a typed D32_FLOAT.
        // Control: the rule before (only the generic read bits) took DEPTH_READ for a write state.
        const bool readStates =
            mv::msaa_read_state(D3D12_RESOURCE_STATE_DEPTH_READ) &&
            mv::msaa_read_state(static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_DEPTH_READ |
                                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) &&
            mv::msaa_read_state(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) &&
            !mv::msaa_read_state(D3D12_RESOURCE_STATE_COMMON) &&
            !mv::msaa_read_state(D3D12_RESOURCE_STATE_DEPTH_WRITE) &&
            !mv::msaa_read_state(D3D12_RESOURCE_STATE_RENDER_TARGET) &&
            mv::msaa_depth_viewable(DXGI_FORMAT_R32_TYPELESS) && !mv::msaa_depth_viewable(DXGI_FORMAT_D32_FLOAT);
        const auto oldRead = [](D3D12_RESOURCE_STATES st) {
            return !((st & ~D3D12_RESOURCE_STATE_GENERIC_READ) || st == D3D12_RESOURCE_STATE_COMMON);
        };
        std::printf("d3d12 multiview gate msaa read states: DEPTH_READ read=%d, D32_FLOAT viewed=%d -> %s\n",
                    mv::msaa_read_state(D3D12_RESOURCE_STATE_DEPTH_READ) ? 1 : 0,
                    mv::msaa_depth_viewable(DXGI_FORMAT_D32_FLOAT) ? 1 : 0, readStates ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate msaa read states control: the rule before, DEPTH_READ read=%d -> %s\n",
                    oldRead(D3D12_RESOURCE_STATE_DEPTH_READ) ? 1 : 0,
                    oldRead(D3D12_RESOURCE_STATE_DEPTH_READ) ? "CHECK" : "FAIL as it must");
        check(readStates && !oldRead(D3D12_RESOURCE_STATE_DEPTH_READ),
              "msaa: a read-only depth is a read state; a typed D32_FLOAT depth never gets an R32_FLOAT view");
        const char* why = mv::scene_composite_why(true, true, 3, old.second, false, 0, 0, 0);
        check(ok && !old.first && why && std::strstr(why, "no focus pass drawn"),
              "post: the composite's inputs booked from every target of a pass with focus draws (MRT reveal too)");
    }
    // MSAA (b)/(a): the path chosen. The game's resolve made again when its output is fresh; else our box resolve;
    // off only when asked (mode 0); not MSAA through the game's resolve: none. Control: the old rule (always off).
    {
        const mv::MsaaPath pathB = mv::msaa_path(true, 2, true), pathA = mv::msaa_path(true, 2, false),
                           aOnly = mv::msaa_path(true, 1, true), off = mv::msaa_path(true, 0, true),
                           pathNone = mv::msaa_path(false, 2, true);
        const bool ok = pathB == mv::kMsaaGameResolve && pathA == mv::kMsaaBoxResolve && aOnly == mv::kMsaaBoxResolve &&
                        off == mv::kMsaaOff && pathNone == mv::kMsaaNone;
        std::printf("d3d12 multiview gate msaa path: fresh=%d stale=%d mode1=%d mode0=%d single=%d -> %s\n", pathB,
                    pathA, aOnly, off, pathNone, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate msaa path control: the old rule, focus views off at x2/x4/x8 -> FAIL as it "
            "must\n");
        check(ok, "msaa: (b) when the game's resolve was made again, (a) otherwise, off only on request");
    }
    // MSAA x4 in the garage (f1d32's log, 14:31:58-14:32:28): the rooms made again at 4 samples (the depth D 4152x1667
    // fmt 39 x4, the single-sample depth E fmt 41 12 mips); the game's depth resolve (cs af10a15a) reads D, writes E,
    // kept single (the post chain off); its mip build (cs b2c420b3) kept single; the deferred shadow producer (vs
    // 0a9f87a6 ps 0c302662) drawn per eye reads E at t0. Its focus draw read E's slice 1 as it was: never written, so
    // no geometry and no shadows (the luma check: focus 1.5-2.5x the eye, then held). Now: E's slice 1 is filled from
    // D's slice 1 first. Control: the rule before (every producer room read is slice 1 as it is).
    {
        const int dTag = 0, eTag = 0;
        const void* D = &dTag;
        const void* E = &eTag;
        mv::SliceWrites w;
        mv::slice_written(w, 1, true);  // (a clear of both slices at the room's creation)
        mv::slice_written(w, 2, false, reinterpret_cast<const void*>(0xaf10), "the post chain off", D, 4);
        mv::slice_written(w, 3, false, reinterpret_cast<const void*>(0xb2c4), "the post chain off");
        mv::PassGraph graph;
        graph.wrote(E, D);
        std::vector<const void*> path;
        const void* up = graph.ancestor(E, [&](const void* x) { return x == D; }, &path, 16);
        const uint32_t passesUp = up ? static_cast<uint32_t>(path.size() - 1) : 0;
        const char* why = nullptr;
        const mv::ProducerRead msaa =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, passesUp, false, why);
        const char* whyDlaa = nullptr;
        const mv::ProducerRead dlaa = mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 1, DXGI_FORMAT_R32_TYPELESS,
                                                             true, passesUp, false, whyDlaa);
        const char* w2 = nullptr;
        const mv::ProducerRead chain =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, 1, true, w2);
        const mv::ProducerRead noLineage =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, 0, false, w2);
        const mv::ProducerRead half =
            mv::producer_room_read(1, DXGI_FORMAT_R16_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, true, 1, false, w2);
        const mv::ProducerRead otherSize =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_R32_TYPELESS, false, 1, false, w2);
        const mv::ProducerRead typedDepth =
            mv::producer_room_read(1, DXGI_FORMAT_R32_FLOAT, 4, DXGI_FORMAT_D32_FLOAT, true, 1, false, w2);
        const bool stale = mv::slice1_stale(w);
        const bool ok = stale && passesUp == 1 && msaa == mv::ProducerRead::kFillFromMsDepth &&
                        dlaa == mv::ProducerRead::kSlice1 && chain == mv::ProducerRead::kSlice1 &&
                        noLineage == mv::ProducerRead::kSlice1 && half == mv::ProducerRead::kRefuse &&
                        otherSize == mv::ProducerRead::kRefuse && typedDepth == mv::ProducerRead::kRefuse;
        std::printf(
            "d3d12 multiview gate msaa shadow producer: E slice1_stale=%d passes_up=%u msaa=%d (\"%s\") dlaa=%d "
            "chain_on=%d no_lineage=%d r16=%d other_size=%d d32=%d -> %s\n",
            stale, passesUp, static_cast<int>(msaa), why ? why : "-", static_cast<int>(dlaa), static_cast<int>(chain),
            static_cast<int>(noLineage), static_cast<int>(half), static_cast<int>(otherSize),
            static_cast<int>(typedDepth), ok ? "PASS" : "CHECK (see above)");
        // (the rule before: the producer's focus draw read E's slice 1 whatever its freshness)
        const bool oldFills = false;
        std::printf(
            "d3d12 multiview gate msaa shadow producer control: the rule before, E's stale slice 1 read as it is "
            "(filled=%d) -> %s\n",
            oldFills ? 1 : 0, oldFills || !stale ? "CHECK" : "FAIL as it must");
        check(ok, "masks: under MSAA a producer's depth made from the multisampled depth gets its slice 1 filled");
    }
    // MSAA (b): the game's resolve (cs 363036f8, f1d32 14:32:00) binds t0 (the 4-sample scene), t2 (the depth), t3 (the
    // history) and u0 (the output) with a root CBV b0, and was refused "its four bindings aren't in one bound table".
    // Its tables found in every layout that can be remade: SRVs and UAVs in tables of their own (the order the bindings
    // line printed them: t0-t3, u0-u1, the CBV), a table each, and one table. A table with a bindless range names why.
    // Control: the rule before (all four in one table) on the split layout.
    {
        D3D12_DESCRIPTOR_RANGE1 srv4{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_RANGE1 uav2{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_RANGE1 both[2] = {srv4, uav2};
        both[1].OffsetInDescriptorsFromTableStart = 4;
        D3D12_DESCRIPTOR_RANGE1 unboundedSrv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,  UINT_MAX, 0, 1,
                                             D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        D3D12_DESCRIPTOR_RANGE1 withBindless[2] = {srv4, unboundedSrv};
        withBindless[1].OffsetInDescriptorsFromTableStart = 4;
        const auto shapeOf = [](std::vector<D3D12_ROOT_PARAMETER1> p) {
            D3D12_ROOT_SIGNATURE_DESC1 d{static_cast<UINT>(p.size()), p.data(), 0, nullptr,
                                         D3D12_ROOT_SIGNATURE_FLAG_NONE};
            return mv::root_shape(d);
        };
        const auto table = [](UINT n, const D3D12_DESCRIPTOR_RANGE1* r) {
            D3D12_ROOT_PARAMETER1 p{};
            p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            p.DescriptorTable = {n, r};
            return p;
        };
        D3D12_ROOT_PARAMETER1 cbv{};
        cbv.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        const mv::RootShape split = shapeOf({table(1, &srv4), table(1, &uav2), cbv});
        const mv::RootShape one = shapeOf({table(2, both), cbv});
        D3D12_DESCRIPTOR_RANGE1 t0{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0},
            t2 = t0, t3 = t0, u0{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_NONE, 0};
        t2.BaseShaderRegister = 2;
        t3.BaseShaderRegister = 3;
        const mv::RootShape each = shapeOf({table(1, &t0), table(1, &t2), table(1, &t3), table(1, &u0), cbv});
        const mv::RootShape bl = shapeOf({table(2, withBindless), table(1, &uav2), cbv});
        mv::MsaaPlaces ps, po, pe, pb;
        const char* ws = mv::msaa_places(split, 0, 2, 3, 0, ps);
        const char* wo = mv::msaa_places(one, 0, 2, 3, 0, po);
        const char* we = mv::msaa_places(each, 0, 2, 3, 0, pe);
        const char* wb = mv::msaa_places(bl, 0, 2, 3, 0, pb);
        int tabs[4] = {};
        const uint32_t nSplit = mv::msaa_tables(ps, tabs);
        int tabsE[4] = {};
        const uint32_t nEach = mv::msaa_tables(pe, tabsE);
        int tabsO[4] = {};
        const uint32_t nOne = mv::msaa_tables(po, tabsO);
        const bool ok = !ws && ps.param[0] == 0 && ps.param[1] == 0 && ps.param[2] == 0 && ps.param[3] == 1 &&
                        ps.at[0] == 0 && ps.at[1] == 2 && ps.at[2] == 3 && ps.at[3] == 0 && nSplit == 2 && !wo &&
                        nOne == 1 && po.at[3] == 4 && !we && nEach == 4 && pe.param[3] == 3 && wb &&
                        std::strstr(wb, "bindless");
        std::printf(
            "d3d12 multiview gate msaa resolve tables: split %u table(s) (scene %d.%u depth %d.%u history %d.%u output "
            "%d.%u), one %u, each %u, bindless \"%s\"; layout text \"%s\" -> %s\n",
            nSplit, ps.param[0], ps.at[0], ps.param[1], ps.at[1], ps.param[2], ps.at[2], ps.param[3], ps.at[3], nOne,
            nEach, wb ? wb : "-", mv::root_tables_text(split).c_str(), ok ? "PASS" : "CHECK (see above)");
        // (the rule before: one table holding all four, or refused)
        const auto oldOne = [](const mv::RootShape& shape) {
            for (const mv::TableShape& ts : shape.params) {
                if (!ts.table || ts.sampler || ts.unbounded) continue;
                uint32_t a = 0;
                bool all = mv::srv_descriptor(ts, 0, 0, a) && mv::srv_descriptor(ts, 0, 2, a) &&
                           mv::srv_descriptor(ts, 0, 3, a),
                     uav = false;
                for (const mv::TableShape::SrvRange& u : ts.uavRanges) uav = uav || (u.space == 0 && u.base == 0);
                if (all && uav && ts.count <= 64) return true;
            }
            return false;
        };
        std::printf(
            "d3d12 multiview gate msaa resolve tables control: the rule before on the split layout, found=%d -> %s\n",
            oldOne(split) ? 1 : 0, oldOne(split) ? "CHECK" : "FAIL as it must");
        check(ok && oldOne(one) && !oldOne(split), "msaa (b): the resolve's bindings found across tables");
    }
    // Slice 1's state for our work on a room (the MSAA depth fill, MSAA (b)): the game moves the whole room (all
    // subresources -> NON_PIXEL_SHADER_RESOURCE), then its subresource 0 (mip 0) -> UNORDERED_ACCESS, which the core
    // mirrors to slice 1's mip 0 (subresource 12 of a 12-mip room). Slice 1's state is UNORDERED_ACCESS in the list
    // and in the closed book; a split barrier begun on it leaves it unknown until it ends. Control: the bookkeeping
    // before (only the game's own index booked, the closed book's all-subresources entry applied last) said
    // NON_PIXEL_SHADER_RESOURCE both ways: a guessed state.
    {
        using Key = std::pair<ID3D12Resource*, UINT>;
        auto* r = reinterpret_cast<ID3D12Resource*>(0x1000);
        const UINT mirror = mv::subresource(0, 1, 0, 12, 2);
        std::map<Key, D3D12_RESOURCE_STATES> states, oldStates;
        std::set<Key> open, noOpen;
        mv::record_transition(states, open, r, UINT_MAX, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                              D3D12_RESOURCE_BARRIER_FLAG_NONE);
        mv::record_transition(states, open, r, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                              D3D12_RESOURCE_BARRIER_FLAG_NONE, mirror);
        // (the rule before: the game's index only)
        oldStates.erase(oldStates.lower_bound({r, 0}), oldStates.upper_bound({r, UINT_MAX}));
        oldStates[{r, UINT_MAX}] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        oldStates[{r, 0}] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        D3D12_RESOURCE_STATES inList{}, oldInList{};
        const bool known = mv::list_state(states, open, r, mirror, inList) == mv::ListStateIs::kKnown;
        mv::list_state(oldStates, noOpen, r, mirror, oldInList);
        // The closed book: ours (all-subresources first), and the rule before (in key order: the all-subresources key
        // last, erasing the per-subresource ones before it).
        std::map<Key, D3D12_RESOURCE_STATES> closed, oldClosed;
        mv::closed_apply(closed, states, open, [](D3D12_RESOURCE_STATES st) { return st; });
        for (const auto& [key, st] : states) {
            if (key.second == UINT_MAX)
                oldClosed.erase(oldClosed.lower_bound({key.first, 0}), oldClosed.upper_bound({key.first, UINT_MAX}));
            oldClosed[key] = st;
        }
        const auto closedGet = [&](const std::map<Key, D3D12_RESOURCE_STATES>& c) {
            if (const auto it = c.find({r, mirror}); it != c.end()) return it->second;
            return c.at({r, UINT_MAX});
        };
        const D3D12_RESOURCE_STATES closedNow = closedGet(closed), closedOld = closedGet(oldClosed);
        // A split barrier: begun (unknown, and dropped from the closed book), then ended (known again).
        std::map<Key, D3D12_RESOURCE_STATES> splitStates = states;
        std::set<Key> splitOpen;
        mv::record_transition(splitStates, splitOpen, r, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY, mirror);
        D3D12_RESOURCE_STATES mid{};
        const bool splitInFlight =
            mv::list_state(splitStates, splitOpen, r, mirror, mid) == mv::ListStateIs::kInFlight &&
            mv::list_state(splitStates, splitOpen, r, UINT_MAX, mid) == mv::ListStateIs::kInFlight;
        std::map<Key, D3D12_RESOURCE_STATES> splitClosed;
        mv::closed_apply(splitClosed, splitStates, splitOpen, [](D3D12_RESOURCE_STATES st) { return st; });
        const bool dropped = splitClosed.empty();
        mv::record_transition(splitStates, splitOpen, r, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_BARRIER_FLAG_END_ONLY, mirror);
        D3D12_RESOURCE_STATES after{};
        const bool ended = mv::list_state(splitStates, splitOpen, r, mirror, after) == mv::ListStateIs::kKnown &&
                           after == D3D12_RESOURCE_STATE_COPY_DEST;
        const bool ok = known && inList == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                        closedNow == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && splitInFlight && dropped && ended;
        std::printf(
            "d3d12 multiview gate slice-1 state: ALL->NPSR then sub0->UAV mirrored to sub %u: in the list 0x%x, "
            "closed 0x%x; split begun: in flight=%d, closed book dropped=%d; ended: 0x%x -> %s\n",
            mirror, static_cast<unsigned>(inList), static_cast<unsigned>(closedNow), splitInFlight ? 1 : 0,
            dropped ? 1 : 0, static_cast<unsigned>(after), ok ? "PASS" : "CHECK (see above)");
        const bool oldGuessed = oldInList == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE &&
                                closedOld == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        std::printf(
            "d3d12 multiview gate slice-1 state control: the bookkeeping before, in the list 0x%x, closed 0x%x (the "
            "real state 0x%x) -> %s\n",
            static_cast<unsigned>(oldInList), static_cast<unsigned>(closedOld),
            static_cast<unsigned>(D3D12_RESOURCE_STATE_UNORDERED_ACCESS), oldGuessed ? "FAIL as it must" : "CHECK");
        check(ok && oldGuessed, "states: slice 1's state booked as the core mirrors it; a split barrier unknown");
    }
    // Widened flags passes across rooms the game makes again (f1d32: the flags room made at 14:31:15, again at
    // 14:31:59 with MSAA x4 and at 14:32:28 back to DLAA, each old one released): the list follows them, a texture
    // later made at a released room's address isn't a flags room, and a ninth re-creation is still added. Each stereo
    // draw in such a pass split or counted by why not. Control: the list before (never forgot, 8 at most).
    {
        const int roomA = 0, roomB = 0, roomC = 0;
        mv::FlagsRoomList list;
        std::vector<const void*> old;  // (the rule before)
        const auto oldAdd = [&](const void* r) {
            if (std::find(old.begin(), old.end(), r) == old.end() && old.size() < 8) old.push_back(r);
        };
        list.add(&roomA), oldAdd(&roomA);  // 14:31:15
        list.add(&roomB), oldAdd(&roomB);  // 14:31:59 (MSAA x4)
        list.forget(&roomA);               // (the DLAA room released)
        list.add(&roomC), oldAdd(&roomC);  // 14:32:28 (DLAA again)
        list.forget(&roomB);
        const bool follows = list.has(&roomC) && !list.has(&roomA) && !list.has(&roomB);
        mv::FlagsRoomList many;
        int rooms[9] = {};
        for (int& r : rooms) {
            many.add(&r);
            oldAdd(&r);
        }
        const bool ninth = many.has(&rooms[8]) && !many.has(&rooms[0]);
        const bool oldNinth = std::find(old.begin(), old.end(), &rooms[8]) != old.end();
        const bool oldStale = std::find(old.begin(), old.end(), &roomA) != old.end();
        const bool split = mv::flags_split_why(true, true, true, true, false) == mv::kFlagsSplit;
        const bool reasons = mv::flags_split_why(false, true, true, true, false) == mv::kFlagsNotDoubled &&
                             mv::flags_split_why(true, true, false, false, false) == mv::kFlagsNoTwinRecord &&
                             mv::flags_split_why(true, true, true, false, false) == mv::kFlagsFlagPending &&
                             mv::flags_split_why(true, true, true, false, true) == mv::kFlagsFlagRefused &&
                             mv::flags_split_why(true, false, true, true, false) == mv::kFlagsEyesOnlyPhase;
        const bool ok = follows && ninth && split && reasons;
        std::printf(
            "d3d12 multiview gate flags rooms: re-created followed=%d, a released address flagged=%d, ninth added=%d; "
            "split=%d, reasons named=%d -> %s\n",
            follows ? 1 : 0, list.has(&roomA) ? 1 : 0, ninth ? 1 : 0, split ? 1 : 0, reasons ? 1 : 0,
            ok ? "PASS" : "CHECK (see above)");
        std::printf(
            "d3d12 multiview gate flags rooms control: the list before, a released address flagged=%d, ninth "
            "added=%d -> %s\n",
            oldStale ? 1 : 0, oldNinth ? 1 : 0, oldStale && !oldNinth ? "FAIL as it must" : "CHECK");
        check(ok && oldStale && !oldNinth, "flags: the rooms follow re-creation; every flags draw split or counted");
    }
    // The resolve's constants for a focus view: a focus pixel's position rebuilt with the patched inverse is the point
    // the eye shows at the box's place; projected by the patched previous block it lands where last frame's box (moved)
    // shows that point. Control: the game's constants as they are (the eye's) put the history elsewhere.
    {
        // A camera (column-major registers: register k is column k): an off-centre perspective, depth 0..1.
        float vp[4][4] = {}, inv[4][4] = {};
        const float sx = 0.8f, sy = 0.9f, ox = 0.05f, oy = -0.03f, n = 0.1f, f = 100.0f;
        // clip = (sx x + ox z, sy y + oy z, (z f - n f) / (f - n), z) for view (x, y, z): columns
        vp[0][0] = sx;
        vp[1][1] = sy;
        vp[2][0] = ox;
        vp[2][1] = oy;
        vp[2][2] = f / (f - n);
        vp[2][3] = 1;
        vp[3][2] = -n * f / (f - n);
        // its inverse (clip with w 1 -> view, homogeneous)
        const float A = f / (f - n), B = -n * f / (f - n);
        // z_view = B / (d - A); x = (ndc_x - ox) z / sx ... as a homogeneous column map: w' = (d - A) / B
        inv[0][0] = 1 / sx;
        inv[1][1] = 1 / sy;
        inv[3][2] = 1;
        inv[2][3] = 1 / B;
        inv[3][3] = -A / B;
        inv[3][0] = -ox / sx;
        inv[3][1] = -oy / sy;
        const auto mul = [](const float (&m)[4][4], const float (&v)[4], float (&o)[4]) {
            for (int r = 0; r < 4; ++r) o[r] = m[0][r] * v[0] + m[1][r] * v[1] + m[2][r] * v[2] + m[3][r] * v[3];
        };
        const uint32_t fw = 640, fh = 512;
        const float cur[4] = {2.5f, 2.2f, -0.4f, 0.3f}, was[4] = {2.5f, 2.2f, -0.43f, 0.28f};
        float regs[24][4] = {};
        const int R = 20, I = 4, P = 12;
        regs[R][0] = 2076;  // (the right eye's viewport as the game set it)
        regs[R][2] = 2076;
        regs[R][3] = 1667;
        std::memcpy(regs[I], inv, sizeof(inv));
        std::memcpy(regs[P], vp, sizeof(vp));  // (a still camera: the previous projection is the current)
        float game[24][4];
        std::memcpy(game, regs, sizeof(regs));
        mv::msaa_focus_constants(regs, R, I, P, true, 1, fw, fh, cur, was, false);
        // The shader's own math (family A's): uv over its viewport, NDC y up, the depth at the pixel.
        const auto history_at = [&](float (*r)[4], float px, float py, float d, float (&out)[2]) {
            const float u = (px + 0.5f) / r[R][2], v = (py + 0.5f) / r[R][3];
            const float in[4] = {u * 2 - 1, (1 - v) * 2 - 1, d, 1};
            float m[4][4], q[4][4], wp[4], pp[4];
            std::memcpy(m, r[I], sizeof(m));
            std::memcpy(q, r[P], sizeof(q));
            mul(m, in, wp);
            const float w3[4] = {wp[0] / wp[3], wp[1] / wp[3], wp[2] / wp[3], 1};
            mul(q, w3, pp);
            out[0] = r[R][0] - 0.5f + (pp[0] / pp[3] * 0.5f + 0.5f) * r[R][2];
            out[1] = r[R][1] - 0.5f + (0.5f - pp[1] / pp[3] * 0.5f) * r[R][3];
        };
        int wrong = 0, wrongControl = 0;
        double worst = 0;
        for (int i = 0; i < 64; ++i) {
            const float px = static_cast<float>((i * 37) % fw), py = static_cast<float>((i * 53) % fh),
                        d = 0.3f + 0.01f * (i % 50);
            // Expected: the eye NDC the focus pixel shows, then last frame's focus NDC of that same eye NDC.
            const float fx = (px + 0.5f) / fw * 2 - 1, fy = (1 - (py + 0.5f) / fh) * 2 - 1;
            const float ex = (fx - cur[2]) / cur[0], ey = (fy - cur[3]) / cur[1];
            const float wx = was[0] * ex + was[2], wy = was[1] * ey + was[3];
            const float want[2] = {fw - 0.5f + (wx * 0.5f + 0.5f) * fw, -0.5f + (0.5f - wy * 0.5f) * fh};
            float got[2], ctl[2];
            history_at(regs, px, py, d, got);
            float gameAtFocus[24][4];
            std::memcpy(gameAtFocus, game, sizeof(game));
            gameAtFocus[R][0] = static_cast<float>(fw);  // (the control: only the viewport moved)
            gameAtFocus[R][2] = static_cast<float>(fw);
            gameAtFocus[R][3] = static_cast<float>(fh);
            history_at(gameAtFocus, px, py, d, ctl);
            const double e = std::max(std::fabs(got[0] - want[0]), std::fabs(got[1] - want[1]));
            worst = std::max(worst, e);
            wrong += e > 0.01 ? 1 : 0;
            wrongControl += std::max(std::fabs(ctl[0] - want[0]), std::fabs(ctl[1] - want[1])) > 0.5f ? 1 : 0;
        }
        float reset[24][4];
        std::memcpy(reset, game, sizeof(game));
        mv::msaa_focus_constants(reset, R, I, P, true, 0, fw, fh, cur, was, true);
        const bool resetOk = reset[P][3] == 0 && reset[P + 1][3] == 0 && reset[P + 2][3] == 0 && reset[P + 3][3] == 0 &&
                             reset[R][0] == 0;
        const bool ok = wrong == 0 && resetOk;
        std::printf(
            "d3d12 multiview gate msaa focus constants: 64 focus pixels, history where last frame's box shows them: "
            "wrong=%d worst=%.4f px, reset w=0 %d -> %s\n",
            wrong, worst, resetOk ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate msaa focus constants control: the eye's blocks with the focus viewport, %d of 64 "
            "off by > 0.5 px -> %s\n",
            wrongControl, wrongControl > 48 ? "FAIL as it must" : "CHECK");
        check(ok && wrongControl > 48,
              "msaa: the patched constants rebuild the point the focus pixel shows and project it into last frame's "
              "box; the eye's constants don't");
    }
}

// ---- F1b stage 3 (DLSS per focus view): the pure parts ----

void dlss_logic_checks() {
    // The focus shift moves only the focus pass's clip remap, by 2 shift / size in NDC (y down in pixels, up in NDC).
    mv::Geometry g;
    g.eyeW = 2076;
    g.eyeH = 1667;
    g.box = 0.25;
    g.centre[1][0] = 0.1f;
    mv::focus_size(g, 2.75, 0);
    float a[mv::kRows * 4], b[mv::kRows * 4], e0[mv::kRows * 4], e1[mv::kRows * 4];
    mv::remap_rows(g, true, a);
    mv::Geometry s = g;
    s.shift[1][0] = 0.5f;
    s.shift[1][1] = -0.25f;
    mv::remap_rows(s, true, b);
    mv::per_eye_rows(s, 1, e1);
    mv::remap_rows(s, false, e0);
    const bool shifted = close_to(b[6] - a[6], 2 * 0.5 / g.focusW, 1e-7) &&
                         close_to(b[7] - a[7], 2 * 0.25 / g.focusH, 1e-7) && b[2] == a[2] && b[3] == a[3] &&
                         std::memcmp(a + 8, b + 8, 16 * sizeof(float)) == 0 && e1[2] == b[6] && e1[3] == b[7];
    float a0[mv::kRows * 4];
    mv::remap_rows(g, false, a0);
    check(
        shifted && std::memcmp(a0, e0, sizeof(a0)) == 0,
        "dlss: a focus shift moves the focus pass's clip remap only (its eye, its per-eye rows; pixel maps unchanged)");
    // The rects and density: focus view e at x = e x focusW; the density the remap scales jitter and vectors by.
    uint32_t rect[2][4];
    float density[2];
    mv::focus_rects(g, rect, density);
    check(rect[1][0] == g.focusW && rect[1][2] == g.focusW && rect[0][3] == g.focusH &&
              close_to(density[0], g.focusW / (2076 * 0.25), 1e-5) &&
              close_to(density[1], g.focusH / (1667 * 0.25), 1e-5),
          "dlss: the focus views' rects in slice 1 and their density");
    check(mv::copy_compatible(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT) &&
              mv::copy_compatible(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT) &&
              !mv::copy_compatible(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT),
          "dlss: copy-compatible formats (one typeless family), others refused");
    // Our sequence: 8 phases of Halton(2, 3) within half a pixel.
    bool inHalf = true;
    for (uint64_t f = 0; f < 16; ++f) {
        float j[2];
        mv::own_jitter(f, j);
        inHalf = inHalf && j[0] >= -0.5f && j[0] < 0.5f && j[1] >= -0.5f && j[1] < 0.5f;
    }
    // ACE's jitter history: a period of 8 found and its next value predicted; a non-repeating history predicts none.
    mv::JitterHistory h, noise;
    for (int i = 0; i < 24; ++i) {
        float j[2];
        mv::own_jitter(static_cast<uint64_t>(i), j);
        h.add(j[0] * 0.9f, j[1] * 0.9f);
        noise.add(static_cast<float>(i) * 0.01f, 0);
    }
    float p[2] = {}, want[2], q[2];
    mv::own_jitter(24, want);
    const bool predicted = h.predict(p) && close_to(p[0], want[0] * 0.9f, 1e-6) &&
                           close_to(p[1], want[1] * 0.9f, 1e-6) && !noise.predict(q);
    check(inHalf && predicted, "dlss: our jitter stays within half a pixel; ACE's periodic jitter predicted");
    // What the focus pass draws and what the upscaler is told agree: drawn = sign x (shift / sign + the eye's jitter
    // x density as drawn) = sign x told, in mode 1 (with a prediction off by a bit) and mode 0 (no shift).
    const float own[2] = {0.25f, -0.125f}, pred[2] = {0.2f, -0.3f}, eye[2] = {0.23f, -0.31f}, d[2] = {2.5f, 2.2f},
                sign[2] = {-1, -1};
    float shift[2], told1[2], told0[2];
    mv::focus_shift(own, pred, 0.5f, d, sign, shift);
    mv::focus_told_jitter(1, eye, own, pred, 0.5f, d, told1);
    mv::focus_told_jitter(0, eye, own, pred, 0.5f, d, told0);
    const float drawn1[2] = {shift[0] + sign[0] * d[0] * 0.5f * eye[0], shift[1] + sign[1] * d[1] * eye[1]};
    const float drawn0[2] = {sign[0] * d[0] * 0.5f * eye[0], sign[1] * d[1] * eye[1]};
    const bool agree = close_to(drawn1[0], sign[0] * told1[0], 1e-6) && close_to(drawn1[1], sign[1] * told1[1], 1e-6) &&
                       close_to(drawn0[0], sign[0] * told0[0], 1e-6) && close_to(drawn0[1], sign[1] * told0[1], 1e-6) &&
                       std::fabs(told1[0] - own[0]) < 0.1f;
    // Control: a told jitter that ignores the density (the eye's as it is) disagrees with what the focus pass drew.
    const float naive = eye[1];
    std::printf(
        "d3d12 multiview gate F1b dlss jitter: shift=%.4f,%.4f told1=%.4f,%.4f told0=%.4f,%.4f agree=%d -> %s\n",
        shift[0], shift[1], told1[0], told1[1], told0[0], told0[1], agree ? 1 : 0,
        agree ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf("d3d12 multiview gate F1b dlss jitter control: the eye's jitter told unscaled, off by %.4f px -> %s\n",
                std::fabs(drawn0[1] - sign[1] * naive),
                std::fabs(drawn0[1] - sign[1] * naive) > 1e-3 ? "FAIL as it must" : "CHECK (the control passed)");
    check(agree, "dlss: the focus pass's drawn jitter and the told one agree in both modes");
    // Retired textures and features (a live resize): handed back only once the count passed their due.
    mv::RetireQueue<int> rq;
    rq.retire(1, 64);
    rq.retire(2, 70);
    const bool early = rq.due(63).empty();
    const std::vector<int> at64 = rq.due(64), later = rq.due(200);
    check(early && at64.size() == 1 && at64[0] == 1 && later.size() == 1 && later[0] == 2 && rq.held.empty(),
          "dlss: a replaced texture or feature is released only once its evaluations have passed");
}

// ---- the root signature append ----

std::vector<uint8_t> serialize(const D3D12_ROOT_SIGNATURE_DESC& d) {
    ComPtr<ID3DBlob> blob, errors;
    if (FAILED(D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors))) return {};
    const auto* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    return std::vector<uint8_t>(p, p + blob->GetBufferSize());
}

void root_checks() {
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 4};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor = {1, 0};
    const std::vector<uint8_t> blob =
        serialize({2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    std::vector<uint8_t> out;
    uint32_t index = 0;
    std::string why;
    const bool ok = mv::append_root_cbv(blob.data(), blob.size(), 0, 999, out, index, why);
    ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = nullptr;
    bool shape = ok &&
                 SUCCEEDED(D3D12CreateVersionedRootSignatureDeserializer(out.data(), out.size(), IID_PPV_ARGS(&des))) &&
                 SUCCEEDED(des->GetRootSignatureDescAtVersion(D3D_ROOT_SIGNATURE_VERSION_1_1, &v));
    if (shape) {
        const D3D12_ROOT_SIGNATURE_DESC1& d = v->Desc_1_1;
        shape = d.NumParameters == 3 && index == 2 && d.pParameters[2].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV &&
                d.pParameters[2].Descriptor.RegisterSpace == 999 &&
                d.pParameters[2].ShaderVisibility == D3D12_SHADER_VISIBILITY_ALL &&
                d.pParameters[0].Constants.Num32BitValues == 4 &&
                (d.Flags & D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    }
    check(shape, ("root append: our CBV after the game's two parameters, theirs unchanged" +
                  (why.empty() ? "" : " (" + why + ")"))
                     .c_str());
    p[0].Constants.Num32BitValues = 61;  // 61 + 2 (the CBV) = 63: room for 2 more? no: 63 + 2 = 65
    const std::vector<uint8_t> full = serialize({2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const bool fullRefused = !mv::append_root_cbv(full.data(), full.size(), 0, 999, out, index, why);
    check(fullRefused && why.find("64") != std::string::npos, ("root append: a full budget refuses: " + why).c_str());
    p[0].Constants = {0, 999, 4};
    const std::vector<uint8_t> clash = serialize({2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const bool clashRefused = !mv::append_root_cbv(clash.data(), clash.size(), 0, 999, out, index, why);
    check(clashRefused && why.find("999") != std::string::npos,
          ("root append: space 999 in use refuses: " + why).c_str());
}

// ---- the focus views' temporal AA (focus_aa): the history rules and the vectors' pass ----

void focus_aa_logic_checks() {
    mv::Geometry g;
    g.eyeW = 2000, g.eyeH = 1600, g.box = 0.25, g.boxY = 0.25, g.focusW = 1000, g.focusH = 800;
    g.centre[0][0] = 0.1f, g.centre[0][1] = -0.2f;
    const mv::FocusPlace p = mv::focus_place(g, 0);
    // x: (0.1 - 0.25 + 1) / 2 x 2000 = 850; y: (1 - (-0.2 + 0.25)) / 2 x 1600 = 760; density 1000 / (2000 x 0.25) = 2.
    check(std::fabs(p.origin[0] - 850.0f) < 1e-3f && std::fabs(p.origin[1] - 760.0f) < 1e-3f &&
              std::fabs(p.density[0] - 2.0f) < 1e-6f && std::fabs(p.density[1] - 2.0f) < 1e-6f && p.w == 1000 &&
              p.h == 800,
          "focus aa: a focus view's place in its eye (top-left 850,760 eye px), density 2, size 1000x800");
    mv::FocusAaHistory h;
    float shift[2];
    const int first = mv::focus_aa_reset(h, p, false, 0.25, shift);
    h.have = true;
    h.last = p;
    mv::FocusPlace moved = p;
    moved.origin[0] += 10.0f, moved.origin[1] -= 4.0f;  // the box 10 eye px right, 4 up: a still point's focus pixel
    // moves -20, +8, so its vector (to where it was) gains +20, -8
    const int kept = mv::focus_aa_reset(h, moved, false, 0.25, shift);
    const bool shiftOk =
        kept == mv::kAaKeep && std::fabs(shift[0] - 20.0f) < 1e-3f && std::fabs(shift[1] + 8.0f) < 1e-3f;
    mv::FocusPlace jumped = p;
    jumped.origin[0] += 130.0f;  // 260 focus px: over a quarter of 1000
    float s2[2];
    const int jump = mv::focus_aa_reset(h, jumped, false, 0.25, s2);
    mv::FocusPlace resized = p;
    resized.w = 1002;
    const int size = mv::focus_aa_reset(h, resized, false, 0.25, s2);
    mv::FocusPlace denser = p;
    denser.density[0] = 2.1f;
    const int density = mv::focus_aa_reset(h, denser, false, 0.25, s2);
    const int game = mv::focus_aa_reset(h, p, true, 0.25, s2);
    const bool pass = first == mv::kAaFirst && shiftOk && jump == mv::kAaJump && size == mv::kAaSize &&
                      density == mv::kAaDensity && game == mv::kAaGame;
    std::printf(
        "d3d12 multiview gate focus aa history: first=%s move=%s (shift %.1f,%.1f focus px) jump=%s size=%s density=%s "
        "game=%s -> %s\n",
        mv::kAaResetNames[first], mv::kAaResetNames[kept], shift[0], shift[1], mv::kAaResetNames[jump],
        mv::kAaResetNames[size], mv::kAaResetNames[density], mv::kAaResetNames[game],
        pass ? "PASS" : "CHECK (a rule answered otherwise)");
    check(pass,
          "focus aa: history kept and reprojected by the box's move; reset on a first frame, a jump, a size or "
          "density change, the game's reset");
    // The control: the history kept from the other eye (a view whose box sits elsewhere) must not pass for the
    // same view moved a little: its box is 300 eye px away, a jump, not a reprojection.
    mv::Geometry g2 = g;
    g2.centre[1][0] = -0.2f, g2.centre[1][1] = -0.2f;
    const mv::FocusPlace other = mv::focus_place(g2, 1);
    float s3[2];
    const int crossed = mv::focus_aa_reset(h, other, false, 0.25, s3);
    const bool control = crossed != mv::kAaKeep;
    std::printf("d3d12 multiview gate focus aa history control: the other eye's place taken for this one -> %s (%s)\n",
                control ? "FAIL as it must" : "CHECK (kept)", mv::kAaResetNames[crossed]);
    check(control, "focus aa: the control (a history from another place) is reset, not kept");
}

// The vectors' pass on WARP: RG16F in, x scale + shift, RG16F out, every texel as the formula says.
// A carried state is exact only as D3D12 keeps it: set by an explicit barrier, a texture without simultaneous access,
// its list submitted already, on the queue the list we record into runs on (d3d12_multiview_logic.h).
// The submit-time state book (aa_splice). A list's end states as the barrier hook leaves them (ListState::states):
// an all-subresources barrier erases the per-subresource entries before it, a later per-subresource one sits beside
// it. Applied in submission order, they give each subresource's state at the next list's start.
void state_book_checks() {
    int room = 0, other = 0;
    using Map = std::map<std::pair<const void*, uint32_t>, uint32_t>;
    const uint32_t srv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
                   cs = D3D12_RESOURCE_STATE_COPY_SOURCE;
    // ALL -> RT, then sub 0 -> COPY_SOURCE (one list): sub 0 COPY_SOURCE, sub 1 RT
    const Map allThenSub{{{&room, UINT32_MAX}, rt}, {{&room, 0}, cs}};
    // sub 0 -> COPY_SOURCE, then ALL -> RT (one list; the hook erased sub 0): every subresource RT
    const Map subThenAll{{{&room, UINT32_MAX}, rt}};
    mv::StateBook a;
    a.apply(Map{{{&room, UINT32_MAX}, srv}});
    a.apply(allThenSub);
    uint32_t s0 = 0, s1 = 0, st = 0;
    const bool okAllThenSub = a.get(&room, 0, s0) && s0 == cs && a.get(&room, 1, s1) && s1 == rt;
    mv::StateBook b;
    b.apply(Map{{{&room, 0}, cs}});
    b.apply(subThenAll);
    const bool okSubThenAll = b.get(&room, 0, s0) && s0 == rt && b.get(&room, 1, s1) && s1 == rt;
    const bool unknown = !a.get(&other, 0, st);
    a.forget(&room);
    const bool forgot = !a.get(&room, 0, st);
    // the control: the same entries applied in key order (UINT32_MAX last) wipe sub 0's later barrier
    std::map<std::pair<const void*, uint32_t>, uint32_t> naive{{{&room, UINT32_MAX}, srv}};
    for (const auto& [key, state] : allThenSub) {
        if (key.second == UINT32_MAX)
            naive.erase(naive.lower_bound({key.first, 0}), naive.upper_bound({key.first, UINT32_MAX}));
        naive[key] = state;
    }
    const auto n0 = naive.find({&room, 0});
    const bool naiveWrong = n0 == naive.end() || n0->second != cs;
    // the book's refusals
    const bool refusals = mv::book_refusal(true, true, rt, false, false) == nullptr &&
                          mv::book_refusal(false, true, rt, false, false) != nullptr &&  // barriers not followed
                          mv::book_refusal(true, false, rt, false, false) != nullptr &&  // no barrier set it
                          mv::book_refusal(true, true, rt, false, true) != nullptr &&    // another queue moved it
                          mv::book_refusal(true, true, rt, true, false) != nullptr &&    // simultaneous access
                          mv::book_refusal(true, true, 0, false, false) != nullptr;      // COMMON: may be promoted
    // a texture no followed list moved: its initial state when made in a non-COMMON state, seen made, no
    // simultaneous access, no enhanced barrier, no unfollowed list since
    const uint32_t psr = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const bool initial = mv::initial_state_refusal(true, psr, false, false, false) == nullptr &&
                         mv::initial_state_refusal(false, psr, false, false, false) != nullptr &&
                         mv::initial_state_refusal(true, psr, true, false, false) != nullptr &&
                         mv::initial_state_refusal(true, psr, false, true, false) != nullptr &&
                         mv::initial_state_refusal(true, psr, false, false, true) != nullptr;
    const bool initialCommon = mv::initial_state_refusal(true, 0, false, false, false) != nullptr;
    const bool pass = okAllThenSub && okSubThenAll && unknown && forgot && refusals && initial && initialCommon;
    std::printf(
        "d3d12 multiview gate state book: all_then_sub=%d sub_then_all=%d unknown=%d forgot=%d refusals=%d "
        "initial_state=%d -> %s\n",
        okAllThenSub ? 1 : 0, okSubThenAll ? 1 : 0, unknown ? 1 : 0, forgot ? 1 : 0, refusals ? 1 : 0, initial ? 1 : 0,
        pass ? "PASS" : "CHECK (see the FAIL line)");
    {  // the book's cost: a list's end states for 300 textures (all-subresources barriers) applied to a warm book
        static int fake[300];
        std::map<std::pair<ID3D12Resource*, UINT>, D3D12_RESOURCE_STATES> end;
        for (int& x : fake)
            end[{reinterpret_cast<ID3D12Resource*>(&x), UINT_MAX}] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        mv::StateBook warm;
        warm.apply(end);
        const auto t0 = std::chrono::steady_clock::now();
        for (int k = 0; k < 2000; ++k) warm.apply(end);
        const double us =
            std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 2000;
        std::printf("d3d12 multiview gate state book cost: %.2f us to apply a list's 300 end states -> %s\n", us,
                    us < 20 ? "PASS" : "CHECK");
    }
    std::printf("d3d12 multiview gate state book control: a texture made in COMMON and never moved, refused=%d -> %s\n",
                initialCommon ? 1 : 0, initialCommon ? "FAIL as it must" : "CHECK (COMMON taken as exact)");
    std::printf(
        "d3d12 multiview gate state book control: entries applied in key order lose sub 0's later barrier=%d "
        "-> %s\n",
        naiveWrong ? 1 : 0, naiveWrong ? "FAIL as it must" : "CHECK (no difference: the order isn't tested)");
    check(pass && naiveWrong,
          "state book: all-subresources entries first, then per-subresource ones (both orders "
          "of one list's barriers); refused: not followed, not set, another queue, simultaneous "
          "access, COMMON (a later implicit promotion isn't seen)");
}

void carried_state_checks() {
    int q1 = 0, q2 = 0;
    mv::CarriedRecord exact;
    exact.explicitBarrier = true, exact.submitted = true, exact.queue = &q1;
    mv::CarriedRecord notSubmitted = exact, otherQueue = exact, promoted = exact, buffer = exact, simultaneous = exact;
    notSubmitted.submitted = false, notSubmitted.queue = nullptr;
    otherQueue.queue = &q2;
    promoted.explicitBarrier = false;
    buffer.buffer = true;
    simultaneous.simultaneous = true;
    const bool okExact = !mv::carried_state_refusal(exact, &q1);
    const bool okNotSubmitted = mv::carried_state_refusal(notSubmitted, &q1) != nullptr;
    const bool okOtherQueue = mv::carried_state_refusal(otherQueue, &q1) != nullptr;
    const bool okUnknownQueue = mv::carried_state_refusal(exact, nullptr) != nullptr;
    const bool okPromoted = mv::carried_state_refusal(promoted, &q1) != nullptr;
    const bool okBuffer = mv::carried_state_refusal(buffer, &q1) != nullptr;
    const bool okSimultaneous = mv::carried_state_refusal(simultaneous, &q1) != nullptr;
    // stateFrom 3 (exact carried) passes the strict rule; 2 (carried, not exact) doesn't
    const int exactFrom[3] = {1, 3, 3}, carriedFrom[3] = {1, 2, 3};
    const bool strictTakes3 = !mv::focus_aa_strict_refusal(true, exactFrom, true) &&
                              mv::focus_aa_strict_refusal(true, carriedFrom, true) != nullptr;
    const bool pass = okExact && okNotSubmitted && okOtherQueue && okUnknownQueue && okPromoted && okBuffer &&
                      okSimultaneous && strictTakes3;
    std::printf(
        "d3d12 multiview gate carried state: exact=%d not_submitted_refused=%d other_queue_refused=%d "
        "unknown_queue_refused=%d promoted_refused=%d buffer_refused=%d simultaneous_refused=%d "
        "strict_takes_exact=%d -> %s\n",
        okExact ? 1 : 0, okNotSubmitted ? 1 : 0, okOtherQueue ? 1 : 0, okUnknownQueue ? 1 : 0, okPromoted ? 1 : 0,
        okBuffer ? 1 : 0, okSimultaneous ? 1 : 0, strictTakes3 ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL line)");
    std::printf(
        "d3d12 multiview gate carried state control: the same state from a list not submitted yet, taken=%d "
        "-> %s\n",
        okNotSubmitted ? 0 : 1, okNotSubmitted ? "FAIL as it must" : "CHECK (taken)");
    check(pass,
          "carried state: exact only when set by a barrier, on a texture without simultaneous access, its list "
          "already submitted on the queue ours runs on; the strict rule takes those (stateFrom 3)");
}

// focus_aa with the mod's upscaler asked for: the strict refusals and who anti-aliased (d3d12_multiview_logic.h).
void focus_aa_strict_checks() {
    const int fromList[3] = {1, 1, 1}, carried[3] = {1, 2, 1}, unknown[3] = {1, 1, 0};
    const bool plainOk = !mv::focus_aa_strict_refusal(false, carried, false);
    const bool unknownRefused = mv::focus_aa_strict_refusal(false, unknown, true) != nullptr &&
                                mv::focus_aa_strict_refusal(true, unknown, true) != nullptr;
    const bool carriedRefused = mv::focus_aa_strict_refusal(true, carried, true) != nullptr;
    const bool pendingRefused = mv::focus_aa_strict_refusal(true, fromList, false) != nullptr;
    const bool exactOk = !mv::focus_aa_strict_refusal(true, fromList, true);
    const bool by = mv::focus_aa_by(true, true, true, false) == mv::kAaByMod &&
                    mv::focus_aa_by(true, true, false, true) == mv::kAaByFsr &&    // declined: FSR
                    mv::focus_aa_by(true, true, false, false) == mv::kAaByNone &&  // declined, FSR failed
                    mv::focus_aa_by(false, true, true, true) == mv::kAaByFsr &&    // no flag: never the mod's
                    mv::focus_aa_by(true, false, false, true) == mv::kAaByFsr;     // none set: FSR
    const bool pass = plainOk && unknownRefused && carriedRefused && pendingRefused && exactOk && by;
    std::printf(
        "d3d12 multiview gate focus aa strict: carried_without_flag_ok=%d unknown_refused=%d "
        "carried_refused=%d pending_refused=%d exact_ok=%d outcomes_ok=%d -> %s\n",
        plainOk ? 1 : 0, unknownRefused ? 1 : 0, carriedRefused ? 1 : 0, pendingRefused ? 1 : 0, exactOk ? 1 : 0,
        by ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL line)");
    std::printf("d3d12 multiview gate focus aa strict control: a carried state with the flag, refused=%d -> %s\n",
                carriedRefused ? 1 : 0, carriedRefused ? "FAIL as it must" : "CHECK (taken)");
    check(pass,
          "focus aa strict: with the mod's upscaler asked for, a carried state and a waiting hand-back refused, "
          "a state never known always; declined: FSR, FSR failing too: none; no flag: FSR as before");
}

void focus_aa_mv_checks() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "focus aa: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(mv::kFocusMvCs, sizeof(mv::kFocusMvCs) - 1, "focus_mv", nullptr, nullptr, "main", "cs_5_0", 0,
                          0, &code, &errors))) {
        check(false, "focus aa: the vectors' shader compiles");
        return;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants = {0, 0, 6};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = {1, &ranges[0]};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[2].DescriptorTable = {1, &ranges[1]};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (!root || FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        check(false, "focus aa: the vectors' pipeline");
        return;
    }
    constexpr UINT W = 37, H = 21;  // (not multiples of 8: the edge groups' bounds)
    auto half = [](float f) {       // (exact for the values used: small multiples of 1/4)
        uint32_t b;
        std::memcpy(&b, &f, 4);
        const uint32_t sign = (b >> 16) & 0x8000u;
        const int e = static_cast<int>((b >> 23) & 0xff) - 127 + 15;
        if ((b & 0x7fffffffu) == 0) return static_cast<uint16_t>(sign);
        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(e) << 10) | ((b >> 13) & 0x3ffu));
    };
    auto unhalf = [](uint16_t h) {
        const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
        uint32_t b = e == 0 ? sign : sign | ((e - 15 + 127) << 23) | (m << 13);
        float f;
        std::memcpy(&f, &b, 4);
        return f;
    };
    auto value = [](UINT x, UINT y, int c) { return (static_cast<int>((x * 7 + y * 3 + c) % 17) - 8) * 0.25f; };
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](bool uav, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    W,
                                    H,
                                    1,
                                    1,
                                    DXGI_FORMAT_R16G16_FLOAT,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 size, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER,
                                    0,
                                    size,
                                    1,
                                    1,
                                    1,
                                    DXGI_FORMAT_UNKNOWN,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                    D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    constexpr UINT kPitch = 256;  // (W x 4 bytes, 256-aligned)
    ComPtr<ID3D12Resource> in = tex(false, D3D12_RESOURCE_STATE_COPY_DEST),
                           out = tex(true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                           upload = buf(up, kPitch * H, D3D12_RESOURCE_STATE_GENERIC_READ),
                           readback = buf(rb, kPitch * H, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* p = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x)
            for (int c = 0; c < 2; ++c) {
                const uint16_t h = half(value(x, y, c));
                std::memcpy(p + y * kPitch + x * 4 + c * 2, &h, 2);
            }
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R16G16_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateShaderResourceView(in.Get(), &sv, cpu);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R16G16_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    cpu.ptr += step;
    dev->CreateUnorderedAccessView(out.Get(), nullptr, &uv, cpu);
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    D3D12_TEXTURE_COPY_LOCATION dst{in.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = {0, {DXGI_FORMAT_R16G16_FLOAT, W, H, 1, kPitch}};
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {in.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    l->ResourceBarrier(1, &b);
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(root.Get());
    l->SetPipelineState(pso.Get());
    const float scale[2] = {2.0f, 2.0f}, shift[2] = {-20.0f, 8.5f};
    const float c[4] = {scale[0], scale[1], shift[0], shift[1]};
    const uint32_t size[2] = {W, H};
    l->SetComputeRoot32BitConstants(0, 4, c, 0);
    l->SetComputeRoot32BitConstants(0, 2, size, 4);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();
    l->SetComputeRootDescriptorTable(1, gpu);
    gpu.ptr += step;
    l->SetComputeRootDescriptorTable(2, gpu);
    l->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
    b.Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION back{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        from{out.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    back.PlacedFootprint = src.PlacedFootprint;
    l->CopyTextureRegion(&back, 0, 0, 0, &from, nullptr);
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> f;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
    q->Signal(f.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    f->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    readback->Map(0, nullptr, reinterpret_cast<void**>(&p));
    int wrong = 0, wrongControl = 0;
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const float v[2] = {value(x, y, 0), value(x, y, 1)};
            float want[2], noShift[2];
            mv::focus_mv_value(v, scale, shift, want);
            const float zero[2] = {0, 0};
            mv::focus_mv_value(v, scale, zero, noShift);
            for (int ch = 0; ch < 2; ++ch) {
                uint16_t h;
                std::memcpy(&h, p + y * kPitch + x * 4 + ch * 2, 2);
                const float got = unhalf(h);
                wrong += got != want[ch] ? 1 : 0;
                wrongControl += got != noShift[ch] ? 1 : 0;
            }
        }
    readback->Unmap(0, nullptr);
    const bool pass = wrong == 0;
    std::printf(
        "d3d12 multiview gate focus aa vectors: %ux%u texels on WARP, x %.1f,%.1f + %.1f,%.1f: wrong=%d -> %s\n", W, H,
        scale[0], scale[1], shift[0], shift[1], wrong, pass ? "PASS" : "CHECK (texels differ)");
    check(pass, "focus aa: the vectors' pass: every texel the game's vector x density + the box's move");
    std::printf(
        "d3d12 multiview gate focus aa vectors control: the box's move left out, %d of %u values differ -> %s\n",
        wrongControl, 2 * W * H, wrongControl == static_cast<int>(2 * W * H) ? "FAIL as it must" : "CHECK");
    check(wrongControl == static_cast<int>(2 * W * H), "focus aa: the control (no box move) differs in every value");
}

// MSAA (b): our patch of the game's resolve constants on WARP (the game's buffer by its address as a root CBV, ours
// written through a root UAV) equals msaa_focus_constants for both eyes (the eye told by the game's viewport offset),
// a reset eye's previous w 0. Control: the game's buffer as it is differs.
void msaa_patch_checks() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "msaa patch: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> code, errors, blob;
    if (FAILED(D3DCompile(mv::kMsaaPatchCs, sizeof(mv::kMsaaPatchCs) - 1, "msaa_patch", nullptr, nullptr, "main",
                          "cs_5_0", 0, 0, &code, &errors))) {
        std::printf("%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        check(false, "msaa patch: the shader compiles");
        return;
    }
    ComPtr<ID3DBlob> depthCode;
    const bool depthCompiles = SUCCEEDED(D3DCompile(mv::kMsaaDepthCs, sizeof(mv::kMsaaDepthCs) - 1, "msaa_depth",
                                                    nullptr, nullptr, "main", "cs_5_0", 0, 0, &depthCode, &errors));
    D3D12_ROOT_PARAMETER rp[3] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].Descriptor = {0, 0};
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[1].Constants = {1, 0, mv::kMsaaConsts};
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[2].Descriptor = {0, 0};
    const D3D12_ROOT_SIGNATURE_DESC rd{3, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
    if (!root || FAILED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        check(false, "msaa patch: the pipeline");
        return;
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 size, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS fl) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    constexpr int kRegs = 17, R = 16, I = 3, P = 11;  // (a 272-byte buffer, as the resolves the rule finds have)
    float game[2][32][4] = {};
    for (int e = 0; e < 2; ++e) {
        for (int i = 0; i < kRegs; ++i)
            for (int c = 0; c < 4; ++c) game[e][i][c] = 0.25f * static_cast<float>((i * 5 + c * 3 + e) % 11) - 1.0f;
        game[e][R][0] = e ? 2076.0f : 0.0f;
        game[e][R][1] = 0;
    }
    ComPtr<ID3D12Resource> gameBuf = buf(up, 1024, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE),
                           ours = buf(def, mv::kMsaaSlotBytes * 2, D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                           back = buf(rb, mv::kMsaaSlotBytes * 2, D3D12_RESOURCE_STATE_COPY_DEST,
                                      D3D12_RESOURCE_FLAG_NONE);
    uint8_t* p = nullptr;
    gameBuf->Map(0, nullptr, reinterpret_cast<void**>(&p));
    std::memcpy(p, game[0], 512);
    std::memcpy(p + 512, game[1], 512);
    gameBuf->Unmap(0, nullptr);
    const float cur[2][4] = {{2.5f, 2.2f, -0.4f, 0.3f}, {2.4f, 2.3f, 0.35f, -0.2f}},
                was[2][4] = {{2.5f, 2.2f, -0.43f, 0.28f}, {2.4f, 2.3f, 0.3f, -0.1f}};
    const uint32_t fw = 640, fh = 512;
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    l->SetComputeRootSignature(root.Get());
    l->SetPipelineState(pso.Get());
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    l->ResourceBarrier(1, &b);
    for (int e = 0; e < 2; ++e) {
        uint32_t k[mv::kMsaaConsts] = {};
        k[0] = R, k[1] = I, k[2] = P, k[3] = kRegs;
        k[4] = 1, k[5] = 2 /* the right eye reset */, k[6] = static_cast<uint32_t>(e) * mv::kMsaaSlotBytes;
        const float k2[4] = {static_cast<float>(fw), static_cast<float>(fh), 1038.0f, 0};
        std::memcpy(&k[8], k2, 16);
        std::memcpy(&k[12], cur, 32);
        std::memcpy(&k[20], was, 32);
        l->SetComputeRootConstantBufferView(0, gameBuf->GetGPUVirtualAddress() + 512u * e);
        l->SetComputeRoot32BitConstants(1, mv::kMsaaConsts, k, 0);
        l->SetComputeRootUnorderedAccessView(2, ours->GetGPUVirtualAddress());
        l->Dispatch(1, 1, 1);
    }
    b.Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, &b);
    l->CopyResource(back.Get(), ours.Get());
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    back->Map(0, nullptr, reinterpret_cast<void**>(&p));
    int wrong = 0, sameAsGame = 0;
    for (int e = 0; e < 2; ++e) {
        float want[32][4];
        std::memcpy(want, game[e], sizeof(want));
        mv::msaa_focus_constants(want, R, I, P, true, e, fw, fh, cur[e], was[e], e == 1);
        const float* got = reinterpret_cast<const float*>(p + e * mv::kMsaaSlotBytes);
        for (int i = 0; i < kRegs; ++i)
            for (int c = 0; c < 4; ++c) {
                wrong += std::fabs(got[i * 4 + c] - want[i][c]) > 1e-5f * std::max(1.0f, std::fabs(want[i][c])) ? 1 : 0;
                sameAsGame += got[i * 4 + c] == game[e][i][c] ? 1 : 0;
            }
    }
    back->Unmap(0, nullptr);
    const bool ok = wrong == 0 && depthCompiles;
    std::printf(
        "d3d12 multiview gate msaa patch: both eyes' constants on WARP against msaa_focus_constants (the right eye "
        "reset): wrong=%d of %d, depth copy shader compiles=%d -> %s\n",
        wrong, 2 * kRegs * 4, depthCompiles ? 1 : 0, ok ? "PASS" : "CHECK");
    const int changed = 2 * kRegs * 4 - sameAsGame;
    std::printf(
        "d3d12 multiview gate msaa patch control: the game's buffer as it is, %d of %d values differ from ours -> "
        "%s\n",
        changed, 2 * kRegs * 4, changed >= 40 ? "FAIL as it must" : "CHECK");
    check(ok && changed >= 40, "msaa: our GPU patch of the resolve's constants matches the reference for both eyes");
}

// MSAA (b) on WARP, the chain as msaa_again records it: our constants patch, our depth copy (slice 1's sample 0), then
// a resolve of the structure dxil::msaa_resolve_shape takes (cs_5_0 here) over one focus view with our constants: each
// focus pixel the samples' mean of slice 1 blended with the history where last frame's box shows it. Control: the
// game's constants as they are (the eye's viewport and blocks): the focus view isn't written.
constexpr char kTestResolveCs[] = R"(
cbuffer Resolve : register(b0) {
    float2 atlasSize; float blend; float pad0;
    float4x4 inverseViewProj; float4x4 currentViewProj; float4x4 previousViewProj;
    float2 viewportOffset; float2 viewportSize;
};
Texture2DMSArray<float> scene : register(t0);
Texture2D<float> depth : register(t1);
Texture2D<float> history : register(t2);
RWTexture2D<float> output : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    if (float(id.x) >= viewportSize.x || float(id.y) >= viewportSize.y) return;
    const uint2 px = uint2(float2(id.xy) + viewportOffset);
    float c = 0;
    [unroll] for (uint s = 0; s < 4; ++s) c += scene.Load(int3(px, 0), s);
    c *= 0.25;
    const float2 uv = (float2(id.xy) + 0.5) / viewportSize;
    const float4 w = mul(inverseViewProj, float4(uv.x * 2 - 1, (1 - uv.y) * 2 - 1, depth.Load(int3(px, 0)), 1));
    const float4 p = mul(previousViewProj, float4(w.xyz / w.w, 1));
    if (p.w > 1e-5) {
        const float2 q = float2(p.x / p.w * 0.5 + 0.5, 0.5 - p.y / p.w * 0.5) * viewportSize + viewportOffset;
        c = lerp(c, history.Load(int3(q, 0)), blend);
    }
    output[px] = c;
})";
void msaa_resolve_again_checks() {
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "msaa again: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> patchCs, depthCs, resolveCs, errors, blob;
    if (FAILED(D3DCompile(mv::kMsaaPatchCs, sizeof(mv::kMsaaPatchCs) - 1, "p", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &patchCs, &errors)) ||
        FAILED(D3DCompile(mv::kMsaaDepthCs, sizeof(mv::kMsaaDepthCs) - 1, "d", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &depthCs, &errors)) ||
        FAILED(D3DCompile(kTestResolveCs, sizeof(kTestResolveCs) - 1, "r", nullptr, nullptr, "main", "cs_5_0", 0, 0,
                          &resolveCs, &errors))) {
        std::printf("%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        check(false, "msaa again: the shaders compile");
        return;
    }
    // Our root signature as msaa_setup makes it; the resolve's: a root CBV and one table (t0-t2, u0).
    D3D12_DESCRIPTOR_RANGE ours[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 1}};
    D3D12_ROOT_PARAMETER op[4] = {};
    op[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    op[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    op[1].Constants = {1, 0, mv::kMsaaConsts};
    op[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    op[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    op[3].DescriptorTable = {2, ours};
    D3D12_DESCRIPTOR_RANGE game[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0},
                                      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 3}};
    D3D12_ROOT_PARAMETER gp[2] = {};
    gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    gp[1].DescriptorTable = {2, game};
    ComPtr<ID3D12RootSignature> ourRoot, gameRoot;
    for (int i = 0; i < 2; ++i) {
        const D3D12_ROOT_SIGNATURE_DESC rd{i ? 2u : 4u, i ? gp : op, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
        dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                 IID_PPV_ARGS(i ? &gameRoot : &ourRoot));
    }
    ComPtr<ID3D12PipelineState> patchPso, depthPso, resolvePso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = ourRoot.Get();
    pd.CS = {patchCs->GetBufferPointer(), patchCs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&patchPso));
    pd.CS = {depthCs->GetBufferPointer(), depthCs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&depthPso));
    pd.pRootSignature = gameRoot.Get();
    pd.CS = {resolveCs->GetBufferPointer(), resolveCs->GetBufferSize()};
    dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&resolvePso));
    if (!patchPso || !depthPso || !resolvePso) {
        check(false, "msaa again: the pipelines");
        return;
    }
    constexpr UINT W = 64, H = 16, EW = 32, FW = 16, FH = 8;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](DXGI_FORMAT f, UINT slices, UINT samples, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st,
                   const D3D12_CLEAR_VALUE* cv) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H,
                                    static_cast<UINT16>(slices),        1, f, {samples, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,       fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, cv, IID_PPV_ARGS(&r));
        return r;
    };
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 size, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS fl) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                    D3D12_TEXTURE_LAYOUT_ROW_MAJOR,  fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ComPtr<ID3D12Resource> scene = tex(DXGI_FORMAT_R32_FLOAT, 2, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                       D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr),
                           msDepth = tex(DXGI_FORMAT_R32_TYPELESS, 2, 4, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                         D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr),
                           depth = tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr),
                           hist = tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_NONE,
                                      D3D12_RESOURCE_STATE_COPY_DEST, nullptr),
                           out[2] = {tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr),
                                     tex(DXGI_FORMAT_R32_FLOAT, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr)},
                           gameCb = buf(up, 512, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE),
                           ourCb = buf(def, mv::kMsaaSlotBytes, D3D12_RESOURCE_STATE_COMMON,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
                           histUp = buf(up, 256 * H, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE),
                           back = buf(rb, 256 * H * 2, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
    // The game's constants for the right eye: its viewport, a camera (still: the previous projection the current).
    float regs[32][4] = {};
    const float sx = 0.8f, sy = 0.9f, n = 0.1f, f = 100.0f, A = f / (f - n), B = -n * f / (f - n);
    regs[0][0] = W, regs[0][1] = H, regs[0][2] = 0.5f;
    regs[1][0] = 1 / sx, regs[2][1] = 1 / sy, regs[4][2] = 1, regs[3][3] = 1 / B, regs[4][3] = -A / B;
    regs[9][0] = sx, regs[10][1] = sy, regs[11][2] = A, regs[11][3] = 1, regs[12][2] = B;
    regs[13][0] = EW, regs[13][2] = EW, regs[13][3] = H;
    uint8_t* p = nullptr;
    gameCb->Map(0, nullptr, reinterpret_cast<void**>(&p));
    std::memcpy(p, regs, sizeof(regs));
    gameCb->Unmap(0, nullptr);
    auto histValue = [](UINT x, UINT y) { return static_cast<float>(x + 100 * y); };
    histUp->Map(0, nullptr, reinterpret_cast<void**>(&p));
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            const float v = histValue(x, y);
            std::memcpy(p + y * 256 + x * 4, &v, 4);
        }
    histUp->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> heap, rtvs, dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2}, dd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    dev->CreateDescriptorHeap(&dd, IID_PPV_ARGS(&dsvs));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               rstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV),
               dstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    for (UINT sl = 0; sl < 2; ++sl) {
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = DXGI_FORMAT_R32_FLOAT;
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        rv.Texture2DMSArray = {sl, 1};
        dev->CreateRenderTargetView(scene.Get(), &rv, {rtvs->GetCPUDescriptorHandleForHeapStart().ptr + sl * rstep});
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
        dv.Texture2DMSArray = {sl, 1};
        dev->CreateDepthStencilView(msDepth.Get(), &dv, {dsvs->GetCPUDescriptorHandleForHeapStart().ptr + sl * dstep});
    }
    const auto at = [&](UINT k) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + k * step};
    };
    const auto gat = [&](UINT k) {
        return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr +
                                           static_cast<UINT64>(k) * step};
    };
    // 0-3: the resolve's table remade (slice 1 of the scene, our depth, our history, our output); 4-5 our depth copy's;
    // 6-9 the control's table (the same views, the game's constants).
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
    sv.Texture2DMSArray = {1, 1};
    D3D12_SHADER_RESOURCE_VIEW_DESC tv = sv;
    tv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    tv.Texture2D = {0, 1, 0, 0.0f};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    for (UINT t = 0; t < 2; ++t) {
        const UINT b0 = t ? 6 : 0;
        dev->CreateShaderResourceView(scene.Get(), &sv, at(b0));
        dev->CreateShaderResourceView(depth.Get(), &tv, at(b0 + 1));
        dev->CreateShaderResourceView(hist.Get(), &tv, at(b0 + 2));
        dev->CreateUnorderedAccessView(out[t].Get(), nullptr, &uv, at(b0 + 3));
    }
    dev->CreateShaderResourceView(msDepth.Get(), &sv, at(4));
    dev->CreateUnorderedAccessView(depth.Get(), nullptr, &uv, at(5));
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    const float slice0[4] = {1, 0, 0, 0}, slice1[4] = {5, 0, 0, 0};
    l->ClearRenderTargetView({rtvs->GetCPUDescriptorHandleForHeapStart().ptr}, slice0, 0, nullptr);
    l->ClearRenderTargetView({rtvs->GetCPUDescriptorHandleForHeapStart().ptr + rstep}, slice1, 0, nullptr);
    l->ClearDepthStencilView({dsvs->GetCPUDescriptorHandleForHeapStart().ptr}, D3D12_CLEAR_FLAG_DEPTH, 0.9f, 0, 0,
                             nullptr);
    l->ClearDepthStencilView({dsvs->GetCPUDescriptorHandleForHeapStart().ptr + dstep}, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0,
                             0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION hdst{hist.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        hsrc{histUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    hsrc.PlacedFootprint = {0, {DXGI_FORMAT_R32_FLOAT, W, H, 1, 256}};
    l->CopyTextureRegion(&hdst, 0, 0, 0, &hsrc, nullptr);
    D3D12_RESOURCE_BARRIER bs[4] = {};
    bs[0].Transition = {scene.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bs[1].Transition = {msDepth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bs[2].Transition = {hist.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    bs[3].Transition = {ourCb.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    l->ResourceBarrier(4, bs);
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    // Ours: the patch (right eye: its offset past the split), the depth copy.
    const float cur[2][4] = {{2, 2, 0.5f, -0.5f}, {2, 2, -0.5f, 0.5f}},
                was[2][4] = {{2, 2, 0.5f, -0.5f}, {2, 2, -0.45f, 0.4f}};
    uint32_t k[mv::kMsaaConsts] = {};
    k[0] = 13, k[1] = 1, k[2] = 9, k[3] = 14, k[4] = 1, k[5] = 0, k[6] = 0;
    const float k2[4] = {FW, FH, EW * 0.5f, 0};
    std::memcpy(&k[8], k2, 16);
    std::memcpy(&k[12], cur, 32);
    std::memcpy(&k[20], was, 32);
    l->SetComputeRootSignature(ourRoot.Get());
    l->SetPipelineState(patchPso.Get());
    l->SetComputeRootConstantBufferView(0, gameCb->GetGPUVirtualAddress());
    l->SetComputeRoot32BitConstants(1, mv::kMsaaConsts, k, 0);
    l->SetComputeRootUnorderedAccessView(2, ourCb->GetGPUVirtualAddress());
    l->Dispatch(1, 1, 1);
    l->SetPipelineState(depthPso.Get());
    l->SetComputeRootDescriptorTable(3, gat(4));
    l->Dispatch((2 * FW + 7) / 8, (FH + 7) / 8, 1);
    bs[0].Transition = {ourCb.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
    bs[1].Transition = {depth.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    l->ResourceBarrier(2, bs);
    // The resolve again with ours (one focus view), and the control with the game's constants.
    l->SetComputeRootSignature(gameRoot.Get());
    l->SetPipelineState(resolvePso.Get());
    l->SetComputeRootConstantBufferView(0, ourCb->GetGPUVirtualAddress());
    l->SetComputeRootDescriptorTable(1, gat(0));
    l->Dispatch((FW + 7) / 8, (FH + 7) / 8, 1);
    l->SetComputeRootConstantBufferView(0, gameCb->GetGPUVirtualAddress());
    l->SetComputeRootDescriptorTable(1, gat(6));
    l->Dispatch((FW + 7) / 8, (FH + 7) / 8, 1);
    for (int t = 0; t < 2; ++t) {
        bs[t].Transition = {out[t].Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    }
    bs[2].Transition = {ourCb.Get(), 0, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COMMON};
    l->ResourceBarrier(3, bs);
    for (int t = 0; t < 2; ++t) {
        D3D12_TEXTURE_COPY_LOCATION bd{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{out[t].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        bd.PlacedFootprint = {static_cast<UINT64>(256 * H * t), {DXGI_FORMAT_R32_FLOAT, W, H, 1, 256}};
        l->CopyTextureRegion(&bd, 0, 0, 0, &from, nullptr);
    }
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    // Expected: the right focus view (x FW..2FW): 0.5 x 5 (slice 1's samples) + 0.5 x the history where last frame's
    // box shows the point (the reference: msaa_focus_constants and the shader's own math on the CPU).
    float patched[32][4];
    std::memcpy(patched, regs, sizeof(regs));
    mv::msaa_focus_constants(patched, 13, 1, 9, true, 1, FW, FH, cur[1], was[1], false);
    back->Map(0, nullptr, reinterpret_cast<void**>(&p));
    int wrong = 0, controlRight = 0;
    for (UINT y = 0; y < FH; ++y)
        for (UINT x = 0; x < FW; ++x) {
            const float u = (x + 0.5f) / FW, v = (y + 0.5f) / FH;
            const float in[4] = {u * 2 - 1, (1 - v) * 2 - 1, 0.5f, 1};
            float wp[4] = {}, pp[4] = {};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) wp[r] += patched[1 + c][r] * in[c];
            const float w3[4] = {wp[0] / wp[3], wp[1] / wp[3], wp[2] / wp[3], 1};
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c) pp[r] += patched[9 + c][r] * w3[c];
            const float qx = (pp[0] / pp[3] * 0.5f + 0.5f) * FW + FW, qy = (0.5f - pp[1] / pp[3] * 0.5f) * FH;
            float got, ctl;
            std::memcpy(&got, p + y * 256 + (FW + x) * 4, 4);
            std::memcpy(&ctl, p + 256 * H + y * 256 + (FW + x) * 4, 4);
            bool match = false;
            for (const float e : {-1e-3f, 0.0f, 1e-3f}) {
                const int hx = static_cast<int>(qx + e), hy = static_cast<int>(qy + e);
                const float want =
                    0.5f * 5 + 0.5f * (hx >= 0 && hy >= 0 && hx < static_cast<int>(W) && hy < static_cast<int>(H)
                                           ? histValue(hx, hy)
                                           : 0.0f);
                match = match || std::fabs(got - want) < 1e-3f;
            }
            wrong += match ? 0 : 1;
            controlRight += ctl != 0 ? 1 : 0;
        }
    back->Unmap(0, nullptr);
    const bool ok = wrong == 0;
    std::printf(
        "d3d12 multiview gate msaa again: the right focus view (%ux%u) on WARP from our constants, our depth and "
        "slice 1: wrong=%d -> %s\n",
        FW, FH, wrong, ok ? "PASS" : "CHECK");
    std::printf(
        "d3d12 multiview gate msaa again control: the game's constants as they are, %d of %u focus pixels written -> "
        "%s\n",
        controlRight, FW * FH, controlRight == 0 ? "FAIL as it must" : "CHECK");
    check(ok && controlRight == 0,
          "msaa: the game's resolve made again with our constants fills a focus view from slice 1 and our history");
}

// ---- focus_aa's jitter: from the two projections' rows, carried forward by the sequence's period ----

// focus_aa's inputs among a list's copies out of room textures: the upscaler's group (one size, three kinds), decoys
// of other sizes or kinds left out; whole double-wide copies serve both eyes.
void focus_aa_pick_checks() {
    int t[16];
    auto at = [&](int i) { return static_cast<const void*>(&t[i]); };
    std::vector<mv::AaCopy> c = {
        {at(0), 0, 1038, 519, 1},   // decoy: a half-height colour copy (a bloom level)
        {at(1), 1, 519, 416, 1},    // decoy: a depth pyramid level
        {at(2), 0, 2076, 1667, 1},  // the left eye's colour
        {at(3), 1, 2076, 1667, 1},  // ... depth
        {at(4), 2, 2076, 1667, 1},  // ... vectors
        {at(5), 0, 2076, 1667, 2},  // the right eye's colour
        {at(6), 2, 1038, 833, 2},   // decoy: the right's vectors at half size
        {at(7), 1, 2076, 1667, 2},  // the right eye's depth (no vectors at its size: not run)
    };
    const void* in[3];
    std::string why;
    const bool left =
        mv::aa_pick(c, 0, at(9), 2076, 1667, in, why) && in[0] == at(2) && in[1] == at(3) && in[2] == at(4);
    std::string whyRight;
    const bool right = !mv::aa_pick(c, 1, at(9), 2076, 1667, in, whyRight);
    // Whole double-wide copies (both eyes) for an output copied back whole.
    std::vector<mv::AaCopy> whole = {
        {at(10), 0, 4152, 1667, 3}, {at(11), 1, 4152, 1667, 3}, {at(12), 2, 4152, 1667, 3}};
    const void* w0[3];
    const void* w1[3];
    const bool both = mv::aa_pick(whole, 0, at(13), 4152, 1667, w0, why) &&
                      mv::aa_pick(whole, 1, at(13), 4152, 1667, w1, why) && w0[0] == at(10) && w1[2] == at(12);
    const bool pass = left && right && both;
    std::printf(
        "d3d12 multiview gate focus aa inputs: left eye's group among decoys %s, right eye without vectors at "
        "its size not run (%s), whole double-wide copies both eyes %s -> %s\n",
        left ? "picked" : "missed", whyRight.c_str(), both ? "yes" : "no", pass ? "PASS" : "CHECK");
    check(pass, "focus aa: the upscaler's inputs picked by size and kind, decoys left out");
    // The control: "the first copy of each kind" (the earlier rule) takes the decoys.
    const void* first[3] = {};
    for (const mv::AaCopy& x : c)
        if ((x.eyes & 1) && !first[x.kind]) first[x.kind] = x.dst;
    const bool firstWrong = first[0] == at(0) && first[1] == at(1);
    std::printf("d3d12 multiview gate focus aa inputs control: the first copy of each kind takes the decoys -> %s\n",
                firstWrong ? "FAIL as it must" : "CHECK");
    check(firstWrong, "focus aa: the control (the first of each kind) picks the decoys");
    // Readback slots across the ring's wrap: frames 30..33 in slots 14, 15, 0, 1, read in frame order.
    uint64_t slots[16] = {};
    slots[14] = 31, slots[15] = 32, slots[0] = 33, slots[1] = 34;
    const std::vector<uint32_t> order = mv::slots_in_frame_order(slots, 37, 3);
    const bool wrapOk = order.size() == 4 && order[0] == 14 && order[1] == 15 && order[2] == 0 && order[3] == 1;
    const std::vector<uint32_t> early = mv::slots_in_frame_order(slots, 35, 3);
    std::printf(
        "d3d12 multiview gate focus aa readback order: across the wrap %u %u %u %u, %zu ready 2 frames later "
        "-> %s\n",
        order.size() > 0 ? order[0] : 99, order.size() > 1 ? order[1] : 99, order.size() > 2 ? order[2] : 99,
        order.size() > 3 ? order[3] : 99, early.size(), wrapOk && early.size() == 2 ? "PASS" : "CHECK");
    check(wrapOk && early.size() == 2, "focus aa: readback slots read in frame order across the wrap, lag kept");
    mv::JitterSequence seq;  // (the sequence fed in slot order would restart at the wrap: control)
    seq.add(32, 0.1f, 0.1f);
    seq.add(33, 0.2f, 0.2f);
    seq.add(31, 0.3f, 0.3f);
    std::printf(
        "d3d12 multiview gate focus aa readback order control: fed by slot (31 after 33): the sequence "
        "restarts (%zu kept) -> %s\n",
        seq.v.size(), seq.v.size() == 1 ? "FAIL as it must" : "CHECK");
    check(seq.v.size() == 1, "focus aa: the control (slot order) breaks the sequence");
    // A cut: the view's rotation or translation jumps; driving speed doesn't.
    float a[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {10, 2, 300, 1}};
    float drive[4][4], turned[4][4];
    std::memcpy(drive, a, sizeof(a));
    std::memcpy(turned, a, sizeof(a));
    drive[3][2] += 1.4f;                                                      // 300 km/h at 60 Hz
    turned[0][0] = 0, turned[0][2] = -1, turned[2][0] = 1, turned[2][2] = 0;  // a 90 degree turn
    const bool cut = !mv::view_jump(a, drive) && mv::view_jump(a, turned);
    std::printf("d3d12 multiview gate focus aa cut: a frame at 300 km/h %s, a 90 degree turn %s -> %s\n",
                mv::view_jump(a, drive) ? "cut" : "kept", mv::view_jump(a, turned) ? "cut" : "kept",
                cut ? "PASS" : "CHECK");
    check(cut, "focus aa: a camera cut told from driving");
    // Slice 1's freshness after our hand-back into the room the game's copy writes (the copy itself writes slice 0).
    mv::SliceWrites wr;
    mv::slice_written(wr, 7, true);
    const bool fresh = !mv::slice1_stale(wr);
    mv::SliceWrites before;
    mv::slice_written(before, 7, false, nullptr, "a copy from a texture outside the room (slice 1 not written)");
    std::printf(
        "d3d12 multiview gate focus aa freshness: the game's copy with our hand-back: slice 1 %s; without "
        "it %s -> %s\n",
        fresh ? "fresh" : "stale", mv::slice1_stale(before) ? "stale (FAIL as it must)" : "fresh",
        fresh && mv::slice1_stale(before) ? "PASS" : "CHECK");
    check(fresh && mv::slice1_stale(before), "focus aa: slice 1 fresh after the hand-back, stale without");
}

// The jitter from the drawn projections' offset terms, on ACE's own numbers (kit f1d2, DLAA 778x625 per eye, Pimax
// fields of view mirrored): the x rows' col 2 per eye and the y rows' (both eyes the same), w row 0 0 -1 0; ACE told
// NGX x, y for the same frames (Halton 2 and 3, 8 phases). ACE's single-pass stereo draws half its x: expected
// x = NGX x x 0.5, y = NGX y.
void focus_aa_offset_jitter_checks() {
    static const float kOff[8][3] = {{-0.168891f, 0.168249f, -0.00124444f}, {-0.168088f, 0.169052f, -0.000177778f},
                                     {-0.168731f, 0.168409f, 0.000888889f}, {-0.168409f, 0.168731f, -0.000888889f},
                                     {-0.169052f, 0.168088f, 0.000177778f}, {-0.168008f, 0.169132f, 0.00124444f},
                                     {-0.16857f, 0.16857f, -0.000533333f},  {-0.168249f, 0.168891f, 0.000533333f}};
    static const float kNgx[8][2] = {{0.25f, -0.3889f}, {-0.375f, -0.0556f}, {0.125f, 0.2778f}, {-0.125f, -0.2778f},
                                     {0.375f, 0.0556f}, {-0.4375f, 0.3889f}, {0.0f, -0.1667f},  {-0.25f, 0.1667f}};
    const float eyeW = 778, eyeH = 625;
    mv::OffsetJitter oj;
    bool offsetsOk = true;
    for (int f = 1; f <= 24; ++f) {  // three periods, from frame 1 (the log's numbering)
        const float* o = kOff[(f - 1) % 8];
        float drawn[2][3][4] = {};
        for (int e = 0; e < 2; ++e) {
            const float x[4] = {0.8159f, 0, o[e], 0}, y[4] = {0, 1.01596f, o[2], 0}, w[4] = {0, 0, -1, 0};
            std::copy(x, x + 4, drawn[e][0]);
            std::copy(y, y + 4, drawn[e][1]);
            std::copy(w, w + 4, drawn[e][2]);
        }
        float l[2], r[2];
        offsetsOk = mv::projection_offsets(drawn[0], l) && mv::projection_offsets(drawn[1], r) && offsetsOk;
        oj.add(static_cast<uint64_t>(f), l[0], r[0], (l[1] + r[1]) * 0.5f);
    }
    float worst = 0, gapMax = 0;
    bool all = true;
    for (int f = 9; f <= 24; ++f) {
        float j[2], px[2], gap = 0;
        if (!oj.ndc(static_cast<uint64_t>(f), j, &gap)) {
            all = false;
            continue;
        }
        mv::ndc_to_eye_px(j, eyeW, eyeH, px);
        const float* n = kNgx[(f - 1) % 8];
        worst = std::max({worst, std::fabs(px[0] - n[0] * 0.5f), std::fabs(px[1] - n[1])});
        gapMax = std::max(gapMax, std::fabs(gap * eyeW * 0.5f));
    }
    mv::OffsetJitter still;  // (a projection that doesn't change: no jitter, 0)
    for (int f = 1; f <= 4; ++f) still.add(static_cast<uint64_t>(f), 0.168f, -0.170f, 0.001f);
    float js[2] = {1, 1};
    const bool stillZero = still.ndc(4, js) && js[0] == 0 && js[1] == 0;
    mv::OffsetJitter early;  // (less than two periods: no jitter told yet)
    for (int f = 1; f <= 8; ++f) early.add(static_cast<uint64_t>(f), kOff[f - 1][0] * -1, kOff[f - 1][1] * -1, 0);
    float je[2];
    const bool earlyNone = !early.ndc(8, je);
    const bool pass = offsetsOk && all && oj.period() == 8 && worst < 0.002f && stillZero && earlyNone;
    std::printf(
        "d3d12 multiview gate focus aa offset jitter: period=%zu worst=%.5f px (x = NGX x 0.5, y = NGX y) "
        "no_change_zero=%d early_none=%d -> %s\n",
        oj.period(), worst, stillZero ? 1 : 0, earlyNone ? 1 : 0, pass ? "PASS" : "CHECK (see the FAIL line)");
    std::printf(
        "d3d12 multiview gate focus aa offset jitter control: a per-eye running mean for x, off by up to %.4f "
        "px -> %s\n",
        gapMax, gapMax > 0.02f ? "FAIL as it must" : "CHECK (no difference: the control proves nothing)");
    check(pass && gapMax > 0.02f,
          "focus aa jitter: from the drawn projections' offset terms alone, ACE's x is its NGX x x 0.5 (the eye pair) "
          "and y its NGX y (less the period's mean), to 0.002 px; no change: 0; under two periods: none");
}

void focus_aa_jitter_checks() {
    // A projection (x, y, w rows; w = z_view), the drawn one with a jitter of 0.25, -0.375 eye px at 2000 x 1600.
    mv::JitterRows r{};
    const float px[2] = {0.25f, -0.375f}, eyeW = 2000, eyeH = 1600;
    const float jx = px[0] * 2 / eyeW, jy = -px[1] * 2 / eyeH;  // NDC
    const float plain[3][4] = {{1.2f, 0, 0.1f, 0}, {0, 1.5f, -0.05f, 0}, {0, 0, 1, 0}};
    std::memcpy(r.plain, plain, sizeof(plain));
    std::memcpy(r.drawn, plain, sizeof(plain));
    for (int i = 0; i < 4; ++i) r.drawn[0][i] += jx * plain[2][i], r.drawn[1][i] += jy * plain[2][i];
    float got[2], residual = 1;
    const bool ok = mv::jitter_of(r, eyeW, eyeH, got, residual);
    const bool pass = ok && std::fabs(got[0] - px[0]) < 1e-4f && std::fabs(got[1] - px[1]) < 1e-4f && residual < 1e-5f;
    std::printf(
        "d3d12 multiview gate focus aa jitter: drawn - plain rows -> %.4f, %.4f px (wanted 0.25, -0.375), "
        "residual %.2g -> %s\n",
        got[0], got[1], residual, pass ? "PASS" : "CHECK");
    check(pass, "focus aa: the jitter from the projections' rows, in eye pixels (x right, y down)");
    // The control: the rows differ by more than a jitter (a rotation): the residual says so.
    mv::JitterRows bent = r;
    bent.drawn[0][1] += 0.2f;
    float g2[2], res2 = 0;
    mv::jitter_of(bent, eyeW, eyeH, g2, res2);
    std::printf(
        "d3d12 multiview gate focus aa jitter control: projections that differ by more than a jitter, "
        "residual %.2g -> %s\n",
        res2, res2 > 1e-3f ? "FAIL as it must" : "CHECK (taken for a jitter)");
    check(res2 > 1e-3f, "focus aa: projections that differ by more than a jitter aren't taken for one");
    // The sequence: an 8-phase Halton read 3 frames late, carried to the frame being recorded.
    mv::JitterSequence seq;
    float h[8][2];
    for (int i = 0; i < 8; ++i) mv::own_jitter(static_cast<uint64_t>(i + 1), h[i]);
    for (uint64_t f = 100; f < 120; ++f) seq.add(f, h[f % 8][0], h[f % 8][1]);
    int wrong = 0;
    for (uint64_t f = 120; f < 124; ++f) {
        float out[2];
        wrong += !seq.at(f, out) || out[0] != h[f % 8][0] || out[1] != h[f % 8][1] ? 1 : 0;
    }
    float known[2];
    const bool inside = seq.at(105, known) && known[0] == h[105 % 8][0];
    mv::JitterSequence gap = seq;
    gap.add(200, 0.1f, 0.1f);  // (a gap: the sequence starts again)
    float none[2];
    const bool reset = gap.v.size() == 1 && !gap.at(205, none);
    std::printf(
        "d3d12 multiview gate focus aa jitter sequence: period %zu, 4 frames ahead wrong=%d, a past frame %s, "
        "a gap restarts it %s -> %s\n",
        seq.period(), wrong, inside ? "read" : "missed", reset ? "yes" : "no",
        seq.period() == 8 && !wrong && inside && reset ? "PASS" : "CHECK");
    check(seq.period() == 8 && !wrong && inside && reset,
          "focus aa: the jitter sequence carried forward by its period; a gap restarts it");
}

// FSR's jitter sign and units as focus_aa hands them over: a static pattern drawn with a sub-pixel jitter each frame
// (a projection jitter of +j pixels moves the content +j: each pixel then shows the pattern at its centre - j), FSR
// told j (eye pixels, x right, y down) must converge to the unjittered pattern; told -j it must not.
float fsr_sign_run(ID3D12Device* dev, ID3D12CommandQueue* q, float sign) {
    constexpr UINT W = 96, H = 96, kFrames = 32;
    unsigned result = 0;
    simqvfr::fsr::View12* v = simqvfr::fsr::create12(dev, W, H, W, H, false, false, result);
    if (!v) return -1;
    auto pattern = [](float x, float y) {
        return 0.5f + 0.35f * std::sin(6.2831853f * x / 3.7f) * std::cos(6.2831853f * y / 4.3f);
    };
    auto half = [](float f) {
        uint32_t b;
        std::memcpy(&b, &f, 4);
        const uint32_t sign = (b >> 16) & 0x8000u;
        const int e = static_cast<int>((b >> 23) & 0xff) - 127 + 15;
        if (e <= 0) return static_cast<uint16_t>(sign);
        uint32_t m = (b >> 13) & 0x3ffu;
        if (b & 0x1000u) ++m;  // (rounded)
        return static_cast<uint16_t>(sign | ((static_cast<uint32_t>(e) << 10) + m));
    };
    auto unhalf = [](uint16_t h) {
        const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
        const uint32_t b = e == 0 ? sign : sign | ((e - 15 + 127) << 23) | (m << 13);
        float f;
        std::memcpy(&f, &b, 4);
        return f;
    };
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](DXGI_FORMAT f, bool uav, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    W,
                                    H,
                                    1,
                                    1,
                                    f,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    constexpr UINT kPitch = W * 8;  // (768: 256-aligned)
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 n, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0, n, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ComPtr<ID3D12Resource> colour = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, false, read),
                           depth = tex(DXGI_FORMAT_R32_FLOAT, false, read),
                           vectors = tex(DXGI_FORMAT_R16G16_FLOAT, false, read),
                           output = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ComPtr<ID3D12Resource> upload = buf(up, uint64_t(kPitch) * H * 3, D3D12_RESOURCE_STATE_GENERIC_READ),
                           back = buf(rb, uint64_t(kPitch) * H, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&l));
    l->Close();
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    float rms = -1;
    for (UINT frame = 0; frame < kFrames; ++frame) {
        float j[2];
        mv::own_jitter(frame + 1, j);  // (Halton 2, 3: sub-pixel, in [-0.5, 0.5))
        uint8_t* p = nullptr;
        upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const uint16_t c = half(pattern(x + 0.5f - j[0], y + 0.5f - j[1]));
                const uint16_t px[4] = {c, c, c, half(1.0f)};
                std::memcpy(p + y * kPitch + x * 8, px, 8);
                const float d = 0.5f;
                std::memcpy(p + uint64_t(kPitch) * H + y * kPitch + x * 4, &d, 4);
                std::memset(p + uint64_t(kPitch) * H * 2 + y * kPitch + x * 4, 0, 4);
            }
        upload->Unmap(0, nullptr);
        al->Reset();
        l->Reset(al.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b[3] = {};
        ID3D12Resource* ins[3] = {colour.Get(), depth.Get(), vectors.Get()};
        const DXGI_FORMAT fm[3] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT};
        for (int i = 0; i < 3; ++i) b[i].Transition = {ins[i], 0, read, D3D12_RESOURCE_STATE_COPY_DEST};
        l->ResourceBarrier(3, b);
        for (int i = 0; i < 3; ++i) {
            D3D12_TEXTURE_COPY_LOCATION dst{ins[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = {uint64_t(kPitch) * H * i, {fm[i], W, H, 1, kPitch}};
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        for (int i = 0; i < 3; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
        l->ResourceBarrier(3, b);
        simqvfr::fsr::Evaluation e;
        e.width = W, e.height = H, e.reset = frame == 0;
        e.jitterX = sign * j[0], e.jitterY = sign * j[1];
        simqvfr::fsr::Resources12 r;
        r.colour = colour.Get(), r.depth = depth.Get(), r.vectors = vectors.Get(), r.output = output.Get();
        simqvfr::fsr::evaluate12(l.Get(), v, r, e, result);
        if (frame + 1 == kFrames) {
            b[0].Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_COPY_SOURCE};
            l->ResourceBarrier(1, b);
            D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                from{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            to.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, kPitch}};
            l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        l->Close();
        ID3D12CommandList* lists[] = {l.Get()};
        q->ExecuteCommandLists(1, lists);
        q->Signal(fence.Get(), frame + 1);
        fence->SetEventOnCompletion(frame + 1, ev);
        WaitForSingleObject(ev, 30000);
    }
    CloseHandle(ev);
    if (dev->GetDeviceRemovedReason() == S_OK) {
        uint8_t* p = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(&p));
        double sum = 0;
        int n = 0;
        for (UINT y = 8; y < H - 8; ++y)
            for (UINT x = 8; x < W - 8; ++x) {
                uint16_t h;
                std::memcpy(&h, p + y * kPitch + x * 8, 2);
                const double d = unhalf(h) - pattern(x + 0.5f, y + 0.5f);
                sum += d * d, ++n;
            }
        back->Unmap(0, nullptr);
        rms = static_cast<float>(std::sqrt(sum / n));
    }
    simqvfr::fsr::release12(v, 0);
    simqvfr::fsr::collect12(simqvfr::fsr::kRetireFrames12);
    return rms;
}
void fsr_sign_checks(ID3D12Device* dev) {
    ComPtr<ID3D12CommandQueue> q;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    if (!dev || FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) return;
    const float right = fsr_sign_run(dev, q.Get(), 1.0f), wrong = fsr_sign_run(dev, q.Get(), -1.0f),
                still = fsr_sign_run(dev, q.Get(), 0.0f);
    const bool pass = right >= 0 && wrong >= 0 && right < 0.7f * wrong && right < 0.7f * still;
    std::printf(
        "d3d12 multiview gate fsr jitter sign: a jittered pattern's error to the unjittered one, FSR told +j "
        "%.4f, told 0 %.4f -> %s\n",
        right, still, pass ? "PASS" : "CHECK (our sign or units aren't FSR's)");
    check(pass, "fsr: told the jitter as focus_aa tells it, FSR converges to the unjittered pattern");
    std::printf("d3d12 multiview gate fsr jitter sign control: told -j %.4f -> %s\n", wrong,
                wrong > right / 0.7f ? "FAIL as it must" : "CHECK (the sign makes no difference)");
    check(wrong > right / 0.7f, "fsr: the control (the jitter's sign turned) converges worse");
}

// FSR's D3D12-direct entry once on synthetic inputs (a hardware adapter, else WARP): the output not all zero. Skipped
// (a note) when this build has no FSR SDK or AMD's DLLs aren't in SIM_QVFR_FFX_DLL_DIR (or beside the test).
void fsr_smoke_checks() {
    if (!simqvfr::fsr::built_in()) {
        std::puts("note fsr smoke: this build has no FSR SDK (FFX_SDK_DIR unset): skipped");
        return;
    }
    wchar_t dir[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"SIM_QVFR_FFX_DLL_DIR", dir, MAX_PATH);
    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    ComPtr<IDXGIAdapter1> a;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev))))
            break;
    }
    if (!dev) {
        ComPtr<IDXGIAdapter> warp;
        factory->EnumWarpAdapter(IID_PPV_ARGS(&warp));
        D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev));
    }
    std::string why;
    if (!dev || !simqvfr::fsr::start12(dev.Get(), dir, simqvfr::fsr::Provider::Newest, why)) {
        std::printf("note fsr smoke: FSR not started (%s): skipped\n", why.c_str());
        return;
    }
    constexpr UINT W = 64, H = 64;
    unsigned result = 0;
    simqvfr::fsr::View12* v = simqvfr::fsr::create12(dev.Get(), W, H, W, H, true, true, result);
    check(v != nullptr, "fsr smoke: a D3D12-direct context on our device");
    if (!v) {
        std::printf("note fsr smoke: create12 result 0x%08x\n", result);
        return;
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD}, rb{D3D12_HEAP_TYPE_READBACK};
    auto tex = [&](DXGI_FORMAT f, bool uav, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                    0,
                                    W,
                                    H,
                                    1,
                                    1,
                                    f,
                                    {1, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                    uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto buf = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 n, D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{
            D3D12_RESOURCE_DIMENSION_BUFFER, 0, n, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    ComPtr<ID3D12Resource> colour = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST),
                           depth = tex(DXGI_FORMAT_R32_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST),
                           vectors = tex(DXGI_FORMAT_R16G16_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST),
                           output = tex(DXGI_FORMAT_R16G16B16A16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    constexpr UINT kPitch = W * 8;  // (512: aligned)
    ComPtr<ID3D12Resource> upload = buf(up, kPitch * H * 3, D3D12_RESOURCE_STATE_GENERIC_READ),
                           back = buf(rb, kPitch * H, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* p = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&p));
    const uint16_t halfHalf = 0x3800;                                           // 0.5
    for (UINT i = 0; i < W * H * 4; ++i) std::memcpy(p + i * 2, &halfHalf, 2);  // colour 0.5
    const float d5 = 0.5f;
    for (UINT i = 0; i < W * H; ++i) std::memcpy(p + kPitch * H + i * 4, &d5, 4);  // depth 0.5
    std::memset(p + 2 * kPitch * H, 0, kPitch * H);                                // vectors 0
    upload->Unmap(0, nullptr);
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al.Get(), nullptr, IID_PPV_ARGS(&l));
    auto put = [&](ID3D12Resource* t, DXGI_FORMAT f, UINT bpp, UINT64 at) {
        D3D12_TEXTURE_COPY_LOCATION dst{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = {at, {f, W, H, 1, std::max<UINT>(W * bpp, 256)}};
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    };
    put(colour.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 0);
    put(depth.Get(), DXGI_FORMAT_R32_FLOAT, 4, kPitch * H);
    put(vectors.Get(), DXGI_FORMAT_R16G16_FLOAT, 4, 2 * kPitch * H);
    D3D12_RESOURCE_BARRIER b[3] = {};
    b[0].Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[1].Transition = {depth.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    b[2].Transition = {vectors.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, read};
    l->ResourceBarrier(3, b);
    simqvfr::fsr::Evaluation e;
    e.width = W, e.height = H, e.reset = true;
    simqvfr::fsr::Resources12 r;
    r.colour = colour.Get(), r.depth = depth.Get(), r.vectors = vectors.Get(), r.output = output.Get();
    const bool evaluated = simqvfr::fsr::evaluate12(l.Get(), v, r, e, result);
    b[0].Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    l->ResourceBarrier(1, b);
    D3D12_TEXTURE_COPY_LOCATION to{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
        from{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    to.PlacedFootprint = {0, {DXGI_FORMAT_R16G16B16A16_FLOAT, W, H, 1, kPitch}};
    l->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> f;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
    q->Signal(f.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    f->SetEventOnCompletion(1, ev);
    const bool done = WaitForSingleObject(ev, 30000) == WAIT_OBJECT_0;
    CloseHandle(ev);
    int nonZero = 0;
    if (done) {
        back->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT i = 0; i < W * H * 4; ++i) {
            uint16_t hv;
            std::memcpy(&hv, p + i * 2, 2);
            nonZero += (hv & 0x7fff) ? 1 : 0;
        }
        back->Unmap(0, nullptr);
    }
    const bool pass = evaluated && done && dev->GetDeviceRemovedReason() == S_OK && nonZero > 0;
    std::printf(
        "d3d12 multiview gate fsr smoke: FSR %s on %s, evaluate12 %s (0x%08x), output %d of %u values not "
        "zero -> %s\n",
        simqvfr::fsr::provider_in_use().c_str(), dir[0] ? "the DLLs of SIM_QVFR_FFX_DLL_DIR" : "the DLLs found",
        evaluated ? "ok" : "failed", result, nonZero, W * H * 4, pass ? "PASS" : "CHECK");
    check(pass, "fsr smoke: one D3D12-direct evaluation on synthetic inputs writes the output");
    simqvfr::fsr::release12(v, 0);
    simqvfr::fsr::collect12(simqvfr::fsr::kRetireFrames12);
    fsr_sign_checks(dev.Get());
}

// ---- end to end on WARP ----

constexpr char kStereoVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
constexpr char kOneViewVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
float4 main(float2 p : POSITION) : SV_Position { return float4(p + shift.xy, 0.5, 1.0); })";
constexpr char kPixel[] = R"(
float4 main(float4 pos : SV_Position) : SV_Target { return float4(pos.xy, 0.0, 1.0); })";

constexpr char kInstanceOnlyVs[] = R"(
float4 main(float2 p : POSITION, uint id : SV_InstanceID) : SV_Position { return float4(p.x + id, p.y, 0.5, 1.0); })";

// The stereo classifier reads the container's signature parts (it runs on the game's threads at every pipeline: no
// compiler there), DXIL (ISG1/OSG1) and DXBC (ISGN/OSGN, from d3dcompiler_47 when Windows has it).
void signature_checks() {
    std::string err;
    const std::vector<std::wstring> vs60{L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto stereo = dxil::compile_hlsl(kStereoVs, vs60, &err);
    const auto oneView = dxil::compile_hlsl(kOneViewVs, vs60, &err);
    const auto instanceOnly = dxil::compile_hlsl(kInstanceOnlyVs, vs60, &err);
    const auto pixel = dxil::compile_hlsl(kPixel, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    auto is = [](const std::vector<uint8_t>& c) { return mv::stereo_signature(c.data(), c.size()); };
    const bool dxilOk = !stereo.empty() && is(stereo) && !is(oneView) && !is(instanceOnly) && !is(pixel);
    check(dxilOk, "signature: DXIL stereo VS yes; one-view VS, instance-only VS, pixel shader no");
    // Damaged containers answer no (bounds-checked): cut short, a part offset past the end, its signature part renamed.
    std::vector<uint8_t> cut(stereo.begin(), stereo.begin() + static_cast<ptrdiff_t>(stereo.size() / 3));
    std::vector<uint8_t> wild = stereo, renamed = stereo;
    if (wild.size() > 36) std::memset(wild.data() + 32, 0xff, 4);
    for (size_t i = 0; i + 4 <= renamed.size(); ++i)
        if (std::memcmp(renamed.data() + i, "ISG1", 4) == 0) std::memcpy(renamed.data() + i, "XSG1", 4);
    const bool damaged = !is(cut) && !is(wild) && !is(renamed) && !mv::stereo_signature(nullptr, 100);
    check(damaged, "signature: a cut, out-of-bounds or renamed container answers no");

    // DXBC (SM5) signatures, through d3dcompiler_47 when Windows has it.
    bool dxbcOk = true;
    const char* dxbcNote = "d3dcompiler_47 not found: skipped";
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob**, ID3DBlob**);
    if (HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        const auto compile = reinterpret_cast<CompileFn>(GetProcAddress(m, "D3DCompile"));
        auto dxbc = [&](const char* src) {
            ComPtr<ID3DBlob> code, errors;
            if (!compile || FAILED(compile(src, std::strlen(src), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0,
                                           &code, &errors)))
                return std::vector<uint8_t>{};
            const auto* b = static_cast<const uint8_t*>(code->GetBufferPointer());
            return std::vector<uint8_t>(b, b + code->GetBufferSize());
        };
        const auto s5 = dxbc(kStereoVs), o5 = dxbc(kOneViewVs);
        dxbcOk = !s5.empty() && !o5.empty() && is(s5) && !is(o5);
        dxbcNote = "DXBC stereo VS yes, one-view VS no";
    }
    check(dxbcOk, (std::string("signature: ") + dxbcNote).c_str());
    std::printf("d3d12 multiview gate F1a signature: dxil=%d damaged_no=%d dxbc=%d -> %s\n", dxilOk ? 1 : 0,
                damaged ? 1 : 0, dxbcOk ? 1 : 0, dxilOk && damaged && dxbcOk ? "PASS" : "CHECK (see the FAIL lines)");
    // Control: the old reading (the names anywhere in the container) also says yes for a container whose signature
    // part was renamed: the classifier must not.
    auto anywhere = [](const std::vector<uint8_t>& c, const char* name) {
        const size_t n = std::strlen(name) + 1;
        for (size_t i = 0; i + n <= c.size(); ++i)
            if (std::memcmp(c.data() + i, name, n) == 0) return true;
        return false;
    };
    const bool oldSays = anywhere(renamed, "SV_InstanceID") && anywhere(renamed, "SV_ViewportArrayIndex");
    std::printf(
        "d3d12 multiview gate F1a signature control: the names searched anywhere in a renamed container: %s -> %s\n",
        oldSays ? "stereo" : "not stereo", oldSays ? "FAIL as it must" : "CHECK (the control didn't fail)");
}

constexpr uint32_t kEye = 64, kAtlasW = 2 * kEye;  // (a stereo pass is at least 64 pixels an eye)

struct Run {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    uint64_t value = 0;
    void wait() {
        queue->Signal(fence.Get(), ++value);
        const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, e);
        WaitForSingleObject(e, INFINITE);
        CloseHandle(e);
    }
};

// The slice's pixels (kAtlasW x kEye RGBA32F).
std::vector<float> read_slice(Run& r, ID3D12Resource* t, UINT slice,
                              D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET) {
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const UINT pitch = kAtlasW * 16;  // (2048: 256-aligned)
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 pitch * kEye,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    r.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&back));
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    r.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kAtlasW, kEye, 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    src.SubresourceIndex = slice;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    r.list->ResourceBarrier(1, &b);
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
    std::vector<float> px(kAtlasW * kEye * 4);
    void* p = nullptr;
    back->Map(0, nullptr, &p);
    for (UINT y = 0; y < kEye; ++y)
        std::memcpy(&px[y * kAtlasW * 4], static_cast<uint8_t*>(p) + y * pitch, kAtlasW * 16);
    back->Unmap(0, nullptr);
    return px;
}

// Subresource 0 of `t` (in `state`, put back) read back row by row, `bpp` bytes a texel; w, h its size.
std::vector<uint8_t> read_sub0(Run& r, ID3D12Resource* t, D3D12_RESOURCE_STATES state, UINT bpp, UINT& w, UINT& h) {
    const D3D12_RESOURCE_DESC d = t->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    r.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    const D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    r.device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&back));
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = {t, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    r.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    r.list->ResourceBarrier(1, &b);
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
    w = static_cast<UINT>(d.Width), h = d.Height;
    std::vector<uint8_t> out(size_t(w) * h * bpp);
    void* m = nullptr;
    back->Map(0, nullptr, &m);
    for (UINT y = 0; y < h; ++y)
        std::memcpy(&out[size_t(y) * w * bpp], static_cast<uint8_t*>(m) + fp.Offset + size_t(y) * fp.Footprint.RowPitch,
                    size_t(w) * bpp);
    back->Unmap(0, nullptr);
    return out;
}
// A w x h texture of `f` (no flags) holding `fill(x, y, texel)`, left in COPY_DEST.
ComPtr<ID3D12Resource> make_filled(Run& r, DXGI_FORMAT f, UINT w, UINT h, UINT bpp,
                                   const std::function<void(UINT, UINT, uint8_t*)>& fill) {
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    const D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                 0,
                                 w,
                                 h,
                                 1,
                                 1,
                                 f,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> t, u;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                      IID_PPV_ARGS(&t));
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    r.device->GetCopyableFootprints(&td, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, total, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&u));
    void* m = nullptr;
    u->Map(0, nullptr, &m);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            fill(x, y, static_cast<uint8_t*>(m) + fp.Offset + size_t(y) * fp.Footprint.RowPitch + size_t(x) * bpp);
    u->Unmap(0, nullptr);
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
        src{u.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    r.list->Close();
    ID3D12CommandList* lists[] = {r.list.Get()};
    r.queue->ExecuteCommandLists(1, lists);
    r.wait();
    return t;
}

// Slice 1 against the projection: each focus view's pixels covered where the eye's square (clip -0.5..0 both ways)
// falls in its box, the colour its eye's pixel (as the eye pass would see it), cleared elsewhere. `w` x `h`: the texture
// read (the atlas's slice 1, or a focus texture of the focus views' own size).
int wrong_focus_in(const std::vector<float>& px, UINT w, UINT h, const mv::Geometry& g) {
    int wrong = 0;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const float* c = &px[(size_t(y) * w + x) * 4];
            const int e = x < g.focusW ? 0 : x < 2 * g.focusW ? 1 : -1;
            bool in = false;
            double ex = 0, ey = 0;
            if (e >= 0 && y < g.focusH) {
                const double fx = (x - e * g.focusW + 0.5) / g.focusW * 2 - 1,
                             fy = 1 - (y + 0.5) / g.focusH * 2;                                   // focus NDC
                const double nx = g.centre[e][0] + g.box * fx, ny = g.centre[e][1] + g.box * fy;  // eye NDC
                in = nx > -0.5 && nx < 0 && ny > -0.5 && ny < 0;
                ex = e * kEye + (nx + 1) * kEye / 2;
                ey = (1 - ny) * kEye / 2;
            }
            const bool ok = in ? close_to(c[0], ex, 1e-2) && close_to(c[1], ey, 1e-2) : c[0] == -1.0f;
            wrong += ok ? 0 : 1;
        }
    return wrong;
}
int wrong_focus_pixels(const std::vector<float>& px, const mv::Geometry& g) {
    return wrong_focus_in(px, kAtlasW, kEye, g);
}

// Safe validation's checks (d3d12_multiview_logic.h): run 7's hand-back into a room texture of ACE's size, with the
// slice-1 index right and as a whole mip chain with the mips taken as 1 would make it.
void validate_logic_checks() {
    D3D12_RESOURCE_DESC room{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                             0,
                             4152,
                             1667,
                             2,
                             1,
                             DXGI_FORMAT_R11G11B10_FLOAT,
                             {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC ours = room;
    ours.Width = 1312;
    ours.Height = 916;
    ours.DepthOrArraySize = 1;
    ours.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_BOX box{0, 0, 0, 1312, 916, 1};
    const bool oneMip = !mv::copy_fault(room, mv::subresource(0, 1, 0, 1, 2), 1312, 0, 0, ours, 0, &box);
    D3D12_RESOURCE_DESC chain = room;
    chain.MipLevels = 0;
    const uint32_t mips = mv::mip_count(chain);
    const bool chainRight = !mv::copy_fault(chain, mv::subresource(0, 1, 0, mips, 2), 1312, 0, 0, ours, 0, &box);
    const char* chainOld = mv::copy_fault(chain, 1, 1312, 0, 0, ours, 0, &box);
    // Views: slice 1 of two; past it; a UAV of a texture without UAV access; a mip past the chain.
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = room.Format;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Texture2DArray = {0, 1, 1, 1, 0, 0.0f};
    const bool srvRight = !mv::srv_fault(&room, &sv, false);
    sv.Texture2DArray.FirstArraySlice = 2;
    const bool srvPast = mv::srv_fault(&room, &sv, false) != nullptr;
    sv.Texture2DArray = {1, 1, 1, 1, 0, 0.0f};
    const bool srvMip = mv::srv_fault(&room, &sv, false) != nullptr;  // (one mip only)
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = room.Format;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uv.Texture2DArray = {0, 1, 1, 0};
    const bool uavRight = !mv::uav_fault(&room, &uv, false);
    const bool uavNoFlag = mv::uav_fault(&ours, nullptr, false) != nullptr;
    // A probe footprint one row short of its buffer; a resolve of different sizes; a transition past the texture.
    D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER,
                               0,
                               2624u * 4 * 916,
                               1,
                               1,
                               1,
                               DXGI_FORMAT_UNKNOWN,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_NONE};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{0, {DXGI_FORMAT_R11G11B10_FLOAT, 2624, 916, 1, 2624 * 4 + 256}};
    const D3D12_BOX pbox{0, 0, 0, 2624, 916, 1};
    const bool footShort = mv::footprint_fault(buffer, fp, 0, 0, room, 1, &pbox) != nullptr;
    buffer.Width = static_cast<UINT64>(fp.Footprint.RowPitch) * 916;
    const bool footRight = !mv::footprint_fault(buffer, fp, 0, 0, room, 1, &pbox);
    D3D12_RESOURCE_DESC ms = room;
    ms.SampleDesc.Count = 4;
    const bool resolveRight = !mv::resolve_fault(room, 1, ms, 1, room.Format);
    const bool resolveSize = mv::resolve_fault(ours, 0, ms, 1, room.Format) != nullptr;
    const bool barrierPast = mv::barrier_fault(room, 2) != nullptr && !mv::barrier_fault(room, 1);
    // Launch 4: the probe's box (2076x724 of fmt 31) into a buffer GetCopyableFootprints sized (its last row unpadded);
    // ACE's Texture2DMS view of a single-sample room; a stale record (an 8-mip MSAA texture here before) refitted.
    D3D12_RESOURCE_DESC room4 = room;
    room4.Width = 2076;
    room4.Height = 833;
    room4.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
    D3D12_RESOURCE_DESC buf4 = buffer;
    buf4.Width = 6116208;
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp4{0, {DXGI_FORMAT_R8G8B8A8_SNORM, 2076, 724, 1, 8448}};
    const D3D12_BOX box4{0, 0, 0, 2076, 724, 1};
    const bool foot4 = !mv::footprint_fault(buf4, fp4, 0, 0, room4, 1, &box4);
    const bool foot4Old =
        fp4.Offset + static_cast<uint64_t>(fp4.Footprint.RowPitch) * fp4.Footprint.Height > buf4.Width;
    room4.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    D3D12_SHADER_RESOURCE_VIEW_DESC aceMs{};
    aceMs.Format = room4.Format;
    aceMs.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
    const bool msKept = mv::slice_srv(aceMs) && !mv::srv_fault(&room4, &aceMs, false);
    D3D12_SHADER_RESOURCE_VIEW_DESC stale{};
    stale.Format = room4.Format;
    stale.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    stale.Texture2D = {3, 1, 0, 0.0f};
    D3D12_SHADER_RESOURCE_VIEW_DESC staleSliced = stale, fit{};
    const char* staleAsIs = mv::slice_srv(staleSliced) ? mv::srv_fault(&room4, &staleSliced, false) : "not sliced";
    const bool refit = !mv::view_record_current(2076, 833, room4.Format, 8, 4, room4) &&
                       mv::view_record_current(2076, 833, room4.Format, 1, 1, room4) &&
                       mv::room_slice_srv_from_live(room4, false, &stale, false, fit) &&
                       fit.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY && fit.Format == room4.Format &&
                       fit.Texture2DArray.FirstArraySlice == 1 && fit.Texture2DArray.ArraySize == 1 &&
                       fit.Texture2DArray.MostDetailedMip == 0 && fit.Texture2DArray.MipLevels == 1 &&
                       !mv::srv_fault(&room4, &fit, false);
    D3D12_RESOURCE_DESC room4ms = room4;
    room4ms.SampleDesc.Count = 4;
    D3D12_SHADER_RESOURCE_VIEW_DESC fitMs{};
    const bool refitMs = mv::room_slice_srv_from_live(room4ms, false, &stale, false, fitMs) &&
                         fitMs.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY &&
                         fitMs.Texture2DMSArray.FirstArraySlice == 1 && !mv::srv_fault(&room4ms, &fitMs, false);
    const bool launch4 = foot4 && msKept && refit && refitMs;
    std::printf(
        "d3d12 multiview gate F1b launch 4 views: probe_footprint=%d ace_ms_view=%d stale_refit=%d stale_refit_ms=%d "
        "-> "
        "%s\n",
        foot4, msKept, refit, refitMs, launch4 ? "PASS" : "CHECK (see the FAIL lines)");
    check(launch4, "validate: launch 4's probe footprint, ACE's MS view, a stale record refitted from the live desc");
    std::printf(
        "d3d12 multiview gate F1b launch 4 views control: the old footprint bound %s; the stale view as recorded %s "
        "(%s)\n",
        foot4Old ? "refuses (FAIL as it must)" : "passes (CHECK)", staleAsIs ? "FAIL as it must" : "CHECK (passed)",
        staleAsIs ? staleAsIs : "-");
    check(foot4Old && staleAsIs, "validate: control, the old bound and the stale view as recorded both refused");
    const bool ok = oneMip && chainRight && mips == 13 && srvRight && srvPast && srvMip && uavRight && uavNoFlag &&
                    footShort && footRight && resolveRight && resolveSize && barrierPast;
    std::printf(
        "d3d12 multiview gate F1b validate logic: one_mip=%d chain_mips=%u chain_right=%d srv=%d/%d/%d uav=%d/%d "
        "footprint=%d/%d resolve=%d/%d barrier=%d -> %s\n",
        oneMip, mips, chainRight, srvRight, srvPast, srvMip, uavRight, uavNoFlag, footShort, footRight, resolveRight,
        resolveSize, barrierPast, ok ? "PASS" : "CHECK (see the FAIL lines)");
    check(ok, "validate: copies, views, footprints, resolves and transitions checked against the desc");
    std::printf("d3d12 multiview gate F1b validate logic control: a whole chain at index 1 -> %s (%s)\n",
                chainOld ? "FAIL as it must" : "CHECK (passed)", chainOld ? chainOld : "-");
    check(chainOld != nullptr, "validate: control, a whole mip chain's slice 1 at index 1 is past mip 1");
}

// The video memory guard's decisions: something of ours made while usage plus it stays under guard x budget; a frame
// past it (or the OS's budget under the usage) fails safe; 0 is off; a budget not known allows.
void vram_logic_checks() {
    constexpr uint64_t kMB = 1ull << 20, kBudget = 12000 * kMB;
    check(mv::vram_guard_bytes(kBudget, 85) == 10200 * kMB && mv::vram_guard_bytes(UINT64_MAX, 100) == UINT64_MAX,
          "vram gate guard: budget=12000MB guard=85% -> 10200MB, no overflow at the top -> PASS");
    check(mv::vram_allows(9000 * kMB, kBudget, 1000 * kMB, 85) && mv::vram_allows(9200 * kMB, kBudget, 1000 * kMB, 85),
          "vram gate allow: usage=9000/9200MB extra=1000MB guard=10200MB -> made");
    check(!mv::vram_allows(9201 * kMB, kBudget, 1000 * kMB, 85),
          "vram gate refuse: usage=9201MB extra=1000MB guard=10200MB -> made as asked (control: one MB more refuses)");
    check(mv::vram_allows(11999 * kMB, kBudget, 1000 * kMB, 0) && mv::vram_allows(11999 * kMB, 0, 1000 * kMB, 85),
          "vram gate off: guard=0, or a budget not known -> made");
    check(!mv::vram_over(10200 * kMB, kBudget, 85, false) && mv::vram_over(10201 * kMB, kBudget, 85, false),
          "vram gate frame: usage=10200MB stays, 10201MB fails safe (guard 10200MB)");
    check(mv::vram_over(100 * kMB, kBudget, 85, true) && !mv::vram_over(11999 * kMB, kBudget, 0, true),
          "vram gate frame: the OS's budget under the usage fails safe; guard 0 never does");
    // The guard over time (VramGuard), on traces like f1d12's race: 90 fps frames, ACE at 95-99% of a budget that dips
    // for a frame; then over the budget itself (shed: nothing paused); a restore after 10 s under the lower mark;
    // flapping.
    {
        mv::VramGuard g;
        g.percent = 95;
        const uint64_t budget = 11885 * kMB;
        int sheds = 0, restores = 0;
        double t = 0, restoredAt = -1;
        auto run = [&](double ms, uint64_t usage, uint64_t b, bool os = false) {
            for (const double end = t + ms; t < end; t += 11) {
                const mv::VramGuard::Step st = g.step(t, usage, b, os);
                if (st == mv::VramGuard::kShed) ++sheds;
                if (st == mv::VramGuard::kRestore) ++restores, restoredAt = t;
            }
        };
        for (int s2 = 0; s2 < 60;
             ++s2) {  // a minute at 95-99% of the budget, a one-frame dip under the usage each 10 s
            run(989, (11290 + 40 * (s2 % 5)) * kMB, budget);
            run(11, 11316 * kMB, s2 % 10 == 0 ? 11300 * kMB : budget);
        }
        const bool stayedOn = sheds == 0 && !g.shedding;
        const bool oldLatch = mv::vram_over(11316 * kMB, 11843 * kMB, 95, false);
        run(400, 11900 * kMB, budget);  // over the budget for 0.4 s: nothing yet
        const bool notYet = sheds == 0;
        run(200, 11900 * kMB, budget);  // ... 0.6 s: shedding
        const bool shed = sheds == 1 && g.shedding;
        run(5000, 11600 * kMB, budget);  // 97.6%: under the budget, not under its lower mark (97%): still shedding
        const bool between = restores == 0;
        const double underStart = t;
        run(10500, 11300 * kMB, budget);  // 95%: restored after 10 s
        const bool restored = restores == 1 && !g.shedding;
        const double restoreAfter = restoredAt - underStart;
        // flapping: two more sheds within the minute: the third holds 30 s more
        run(600, 11900 * kMB, budget);
        run(10100, 11300 * kMB, budget);
        run(600, 11900 * kMB, budget);
        const bool flapping = sheds == 3 && g.flapping;
        run(10100, 11300 * kMB, budget);
        const bool held = g.shedding;
        run(30000, 11300 * kMB, budget);
        const bool afterHold = !g.shedding;
        const bool ok = stayedOn && notYet && shed && between && restored && restoreAfter >= 10000 &&
                        restoreAfter < 10100 && flapping && held && afterHold;
        std::printf(
            "d3d12 multiview gate vram guard: a minute at 95-99%% stayed_on=%d over_budget_0.4s_on=%d "
            "shedding_at_0.5s=%d between_marks_shedding=%d restored=%d (after %.0f ms under 97%%) flapping_held=%d/%d "
            "then_restored=%d -> %s\n",
            stayedOn, notYet, shed, between, restored, restoreAfter, flapping, held, afterHold, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate vram guard control: the old latch on the one-frame dip: over=%d (off for the "
            "session) -> %s\n",
            oldLatch, oldLatch ? "FAIL as it must" : "CHECK");
        check(ok && oldLatch,
              "vram guard: a minute at 95-99% of the budget stays on; over the budget 0.5 s sheds; "
              "under 97% for 10 s restores; a third shed in a minute holds 30 s");
        // Our count less bytes it never counted (made with the guard off): never below 0. Control: the plain
        // subtraction wraps (the log's 17592186044218 MB).
        const uint64_t clamped = mv::vram_less(0, 300 * kMB), wrapped = uint64_t{0} - 300 * kMB;
        std::printf("d3d12 multiview gate vram count: 0 less 300 MB = %llu MB, 1000 less 300 = %llu MB -> %s\n",
                    static_cast<unsigned long long>(clamped >> 20),
                    static_cast<unsigned long long>(mv::vram_less(1000 * kMB, 300 * kMB) >> 20),
                    clamped == 0 && mv::vram_less(1000 * kMB, 300 * kMB) == 700 * kMB ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate vram count control: the plain subtraction, %llu MB -> %s\n",
                    static_cast<unsigned long long>(wrapped >> 20), wrapped > clamped ? "FAIL as it must" : "CHECK");
        check(clamped == 0, "vram guard: a count of ours never wraps below 0");
    }
}

// Instance doubling's pure parts: the twin layout's step rates, a command signature's layout, the bytes copied, which
// draws are doubled.
void doubling_logic_checks() {
    D3D12_INPUT_ELEMENT_DESC el[4] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"A", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"B", 0, DXGI_FORMAT_R32G32_FLOAT, 2, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2},
        {"C", 0, DXGI_FORMAT_R32G32_FLOAT, 3, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    const uint8_t vs[4] = {1, 2, 3, 4};
    d.VS = {vs, sizeof(vs)};
    d.InputLayout = {el, 4};
    const std::vector<uint8_t> stream = mv::stream_of_desc(d);
    mv::StreamCopy c;
    uint32_t doubled = 0;
    std::string why;
    const bool copied = mv::copy_stream(stream.data(), stream.size(), c);
    const bool made = copied && mv::double_instance_steps(c, doubled, why);
    D3D12_INPUT_LAYOUT_DESC l{};
    if (made) std::memcpy(&l, c.bytes.data() + c.layoutAt, sizeof(l));
    const bool steps =
        made && doubled == 2 && l.NumElements == 4 && l.pInputElementDescs[0].InstanceDataStepRate == 0 &&
        l.pInputElementDescs[1].InstanceDataStepRate == 2 && l.pInputElementDescs[2].InstanceDataStepRate == 4 &&
        l.pInputElementDescs[3].InstanceDataStepRate == 0 && el[1].InstanceDataStepRate == 1 &&
        std::strcmp(l.pInputElementDescs[2].SemanticName, "B") == 0;
    check(steps,
          "doubling: per-instance step rates 1, 2 -> 2, 4; rate 0 and per-vertex as given; the game's desc untouched");
    el[1].InstanceDataStepRate = 0x80000001u;
    mv::StreamCopy big;
    const std::vector<uint8_t> bigStream = mv::stream_of_desc(d);
    const bool bigRefused = mv::copy_stream(bigStream.data(), bigStream.size(), big) &&
                            !mv::double_instance_steps(big, doubled, why) && !why.empty();
    check(bigRefused, ("doubling: a step rate past UINT_MAX/2 refuses the twin: " + why).c_str());

    D3D12_INDIRECT_ARGUMENT_DESC a[4] = {};
    a[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    a[0].Constant = {0, 0, 3};
    a[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
    a[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
    a[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    const mv::IndirectLayout li = mv::indirect_layout({64, 4, a, 0});  // 12 + 8 + 16, then 20
    const mv::IndirectLayout ld = mv::indirect_layout({16, 1, a + 3, 0});
    D3D12_INDIRECT_ARGUMENT_DESC dispatch{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    const mv::IndirectLayout lx = mv::indirect_layout({12, 1, &dispatch, 0});
    D3D12_INDIRECT_ARGUMENT_DESC plain{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
    const mv::IndirectLayout lp = mv::indirect_layout({16, 1, &plain, 0});
    const bool layouts = li.kind == 2 && li.instanceOffset == 40 && li.commandBytes == 56 && li.before == 3 &&
                         ld.kind == 3 &&  // (DRAW_INDEXED's 20 bytes past a stride of 16)
                         lx.kind == 3 && lp.kind == 1 && lp.instanceOffset == 4 && lp.commandBytes == 16 &&
                         mv::indirect_bytes(li, 3) == 2 * 64 + 56 && mv::indirect_bytes(li, 3, 2 * 64 + 55) == 0 &&
                         mv::indirect_bytes(lx, 3) == 0 && mv::indirect_bytes(lp, 0) == 0;
    check(layouts,
          "doubling: signature layouts (constants + CBV + VBV before DRAW_INDEXED: InstanceCount at +40 of 56 B; a "
          "stride too short, a dispatch: left alone) and the bytes a copy reads");
    const bool verdicts = mv::double_verdict(true, true, 2) == mv::DoubleVerdict::kDouble &&
                          mv::double_verdict(false, true, 2) == mv::DoubleVerdict::kTargetsNotRooms &&
                          mv::double_verdict(true, false, 2) == mv::DoubleVerdict::kSwitchOff &&
                          mv::double_verdict(true, true, 0x80000000u) == mv::DoubleVerdict::kTooManyInstances &&
                          !mv::Options{}.roomsExtra;
    check(verdicts,
          "doubling: doubled only into rooms with the second draw on; rooms for render targets and depth only "
          "by default");
    // All or none: on after 3 clean frames, off at a blocker or a pending twin, on again after 3, off for the session
    // when a refused twin is drawn (never on again).
    mv::DoublingMode m;
    m.frames = 3;
    using St = mv::DoublingMode::Step;
    bool modeOk = m.step(0, 0, false) == St::kSame && m.step(0, 0, false) == St::kSame &&
                  m.step(0, 0, false) == St::kOn && m.on && m.step(1, 0, false) == St::kOff && !m.on &&
                  m.step(0, 2, false) == St::kSame && m.step(0, 0, false) == St::kSame &&
                  m.step(0, 0, false) == St::kSame && m.step(0, 0, false) == St::kOn &&
                  m.step(0, 0, true) == St::kSessionOff && !m.on;
    for (int i = 0; i < 10; ++i) modeOk = modeOk && m.step(0, 0, false) == St::kSame && !m.on;
    check(modeOk,
          "all or none: on after the clean frames, off with a blocker or a pending twin, off for good after a "
          "refused twin drawn");
    std::printf(
        "d3d12 multiview gate F1 doubling logic: steps=%d big_refused=%d layouts=%d verdicts=%d mode=%d -> %s\n", steps,
        bigRefused, layouts, verdicts, modeOk,
        steps && bigRefused && layouts && verdicts && modeOk ? "PASS" : "CHECK (see the FAIL lines)");
    // Control: the game's layout as given (no doubling) fetches element Start + id for the twin's id' = 2 x id + focus:
    // the right eye's focus copy reads element Start + 3, not Start + 1.
    const uint32_t start = 1, gameRight = 1, twinRightFocus = 2 * gameRight + 1;
    const uint32_t kept = start + twinRightFocus / 1, twice = start + twinRightFocus / 2;
    std::printf(
        "d3d12 multiview gate F1 doubling logic control: step rate kept fetches %u, doubled %u (the game's %u) -> %s\n",
        kept, twice, start + gameRight,
        kept != start + gameRight && twice == start + gameRight ? "FAIL as it must" : "CHECK");

    // Batched argument copies: which game barriers end a run reading args/count (a write a later ExecuteIndirect reads
    // needs a transition into a read state after it, or names the buffers); the groups of a run.
    {
        int argsBuf = 0, countBuf = 0, other = 0;
        auto tr = [](void* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {static_cast<ID3D12Resource*>(r), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
            return b;
        };
        D3D12_RESOURCE_BARRIER uav{D3D12_RESOURCE_BARRIER_TYPE_UAV}, alias{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
        const D3D12_RESOURCE_STATES ia = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                                    rt = D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    cd = D3D12_RESOURCE_STATE_COPY_DEST;
        const bool cuts =
            mv::ei_batch_cut(tr(&argsBuf, ia, cd), &argsBuf, &countBuf) &&
            mv::ei_batch_cut(tr(&countBuf, ia, D3D12_RESOURCE_STATE_UNORDERED_ACCESS), &argsBuf, &countBuf) &&
            mv::ei_batch_cut(tr(&other, cd, ia), &argsBuf, &countBuf) &&
            mv::ei_batch_cut(tr(&other, cd, D3D12_RESOURCE_STATE_GENERIC_READ), &argsBuf, nullptr) &&
            mv::ei_batch_cut(uav, &argsBuf, nullptr) && mv::ei_batch_cut(alias, &argsBuf, nullptr);
        const bool keeps = !mv::ei_batch_cut(tr(&other, rt, ps), &argsBuf, &countBuf) &&
                           !mv::ei_batch_cut(tr(&other, ps, rt), &argsBuf, nullptr) &&
                           !mv::ei_batch_cut(tr(nullptr, ps, rt), &argsBuf, nullptr);
        const bool groups = mv::ei_batch_groups(0) == 0 && mv::ei_batch_groups(1) == 1 &&
                            mv::ei_batch_groups(256) == 1 && mv::ei_batch_groups(257) == 2 &&
                            mv::ei_batch_groups(mv::kArgBatchThreads) == 65535 &&
                            mv::kArgBatchHeader + mv::kArgBatchMost * mv::kArgBatchEntry <= 8192;
        std::printf("d3d12 multiview gate F1 ei batch logic: cuts=%d keeps=%d groups=%d -> %s\n", cuts, keeps, groups,
                    cuts && keeps && groups ? "PASS" : "CHECK (see the FAIL lines)");
        check(cuts && keeps && groups,
              "ei batch: a run ends at a barrier naming its buffers, one into INDIRECT_ARGUMENT, a UAV or aliasing "
              "barrier; render target barriers of other textures keep it; groups of 256 commands");
        // Control: a rule that only looks at the run's own buffers misses a COPY_DEST -> INDIRECT_ARGUMENT of another
        // buffer (one the run's next ExecuteIndirect may read with no barrier naming the old ones).
        const D3D12_RESOURCE_BARRIER x = tr(&other, cd, ia);
        const bool namesOnly = x.Transition.pResource == static_cast<void*>(&argsBuf) ||
                               x.Transition.pResource == static_cast<void*>(&countBuf);
        std::printf(
            "d3d12 multiview gate F1 ei batch logic control: names only, another buffer made readable cut=%d -> %s\n",
            namesOnly ? 1 : 0, !namesOnly ? "FAIL as it must" : "CHECK");
    }
}

// A mask the game draws at its own scale: a producer's eye found over a half-resolution target (an odd width's half
// eye at .5 too), never over a target larger than the atlas; one register's values in turn resolve for the one our
// producer drew, the one resolved before kept while it qualifies.
void mask_logic_checks() {
    mv::Geometry g;
    g.eyeW = 1089;
    g.eyeH = 875;
    int eye = -1;
    double sc[2] = {};
    const bool right = mv::eye_of_scaled_viewport(g, {544.5f, 0, 544.5f, 437, 0, 1}, 1089, 437, eye, sc) && eye == 1;
    const bool left = mv::eye_of_scaled_viewport(g, {0, 0, 544, 437, 0, 1}, 1089, 437, eye, sc) && eye == 0 &&
                      std::fabs(sc[0] - 0.5) < 1e-9 && std::fabs(sc[1] - 437.0 / 875) < 1e-9;
    const bool whole = mv::eye_of_scaled_viewport(g, {0, 0, 1089, 437, 0, 1}, 1089, 437, eye, sc);  // (both eyes)
    const bool bigger = mv::eye_of_scaled_viewport(g, {0, 0, 1089, 875, 0, 1}, 4356, 875, eye, sc);
    const bool atlas = mv::eye_of_scaled_viewport(g, {1089, 0, 1089, 875, 0, 1}, 2178, 875, eye, sc) && eye == 1;
    mv::MaskValueSeen v[3] = {{40, 100, 5, false}, {134, 99, 4, true}, {200, 100, 1, true}};
    const int pick = mv::mask_pick_value(v, 3, 101, 33, -1);  // 134: the hi-Z (40) not ours, 200 unstable
    v[2].stable = 3;                                          // 200 qualifies too and was read later
    const int later = mv::mask_pick_value(v, 3, 101, 33, -1);
    const int kept = mv::mask_pick_value(v, 3, 101, 33, 134);   // ... the one resolved before kept
    const int stale = mv::mask_pick_value(v, 3, 200, 33, 134);  // none read lately
    const bool ok = right && left && !whole && !bigger && atlas && pick == 1 && later == 2 && kept == 1 && stale == -1;
    std::printf(
        "d3d12 multiview gate screen masks logic: half-res eyes left=%d right=%d, both-eye viewport refused=%d, a "
        "target over the atlas refused=%d, atlas=%d; value picked %d (want 1), later %d (2), kept %d (1), stale %d "
        "(-1) -> %s\n",
        left, right, !whole, !bigger, atlas, pick, later, kept, stale, ok ? "PASS" : "CHECK");
    int oldEye = -1;  // (the control: the atlas-only rule)
    const bool oldHalf = mv::eye_of_viewport(g, {544.5f, 0, 544.5f, 437, 0, 1}, oldEye);
    std::printf(
        "d3d12 multiview gate screen masks logic control: the atlas-only eye rule on the half-res producer "
        "found=%d -> %s\n",
        oldHalf, !oldHalf ? "FAIL as it must" : "CHECK");
    check(ok && !oldHalf,
          "screen masks: a half-resolution producer's eye found at any scale; the value our producer "
          "drew picked among a register's values");
}

// The ghost probe's depth copy on WARP: slice 0 of a 4-sample two-slice depth (cleared 0.25, slice 1 0.75) and of a
// single-sample one with stencil (R24G8: 0.5 / 1.0), its region read by our compute through the views and the state
// moves the probe makes (DEPTH_WRITE -> NON_PIXEL_SHADER_RESOURCE on subresource 0 only). Control: today's rule takes
// no copy of the multisampled depth.
void ghost_depth_checks() {
    namespace gh = simqvfr::mv12::ghost;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> dev;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        check(false, "ghost depth: a WARP device");
        return;
    }
    ComPtr<ID3DBlob> code[2], errors, blob;
    for (int ms = 0; ms < 2; ++ms) {
        const D3D_SHADER_MACRO defs[] = {{"GHOST_MS", ms ? "1" : "0"}, {nullptr, nullptr}};
        if (FAILED(D3DCompile(gh::kDepthCs, sizeof(gh::kDepthCs) - 1, "g", defs, nullptr, "main", "cs_5_0", 0, 0,
                              &code[ms], &errors))) {
            std::printf("%s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            check(false, "ghost depth: the shader compiles");
            return;
        }
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants = {0, 0, 4};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {2, ranges};
    const D3D12_ROOT_SIGNATURE_DESC rd{2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3D12RootSignature> root;
    D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root));
    ComPtr<ID3D12PipelineState> pso[2];
    for (int ms = 0; ms < 2; ++ms) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.CS = {code[ms]->GetBufferPointer(), code[ms]->GetBufferSize()};
        dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso[ms]));
    }
    if (!root || !pso[0] || !pso[1]) {
        check(false, "ghost depth: the pipelines");
        return;
    }
    constexpr UINT W = 32, H = 16, X0 = 8, Y0 = 4, RW = 16, RH = 8;
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, rbp{D3D12_HEAP_TYPE_READBACK};
    const auto tex = [&](DXGI_FORMAT f, UINT64 w, UINT h, UINT slices, UINT samples, D3D12_RESOURCE_FLAGS fl,
                         D3D12_RESOURCE_STATES st) {
        const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h,
                                    static_cast<UINT16>(slices),        1, f, {samples, 0},
                                    D3D12_TEXTURE_LAYOUT_UNKNOWN,       fl};
        ComPtr<ID3D12Resource> r;
        dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    ComPtr<ID3D12Resource> depth[2] = {tex(DXGI_FORMAT_R24G8_TYPELESS, W, H, 2, 1,
                                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE),
                                       tex(DXGI_FORMAT_R32_TYPELESS, W, H, 2, 4,
                                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
    ComPtr<ID3D12Resource> ours = tex(DXGI_FORMAT_R32_FLOAT, RW, RH, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 256 * RH * 2,
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    ComPtr<ID3D12Resource> back;
    dev->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                 IID_PPV_ARGS(&back));
    ComPtr<ID3D12DescriptorHeap> heap, dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE},
        dd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4};
    dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    dev->CreateDescriptorHeap(&dd, IID_PPV_ARGS(&dsvs));
    const UINT step = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               dstep = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const auto dsvAt = [&](UINT k) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{dsvs->GetCPUDescriptorHandleForHeapStart().ptr + k * dstep};
    };
    for (UINT ms = 0; ms < 2; ++ms)
        for (UINT sl = 0; sl < 2; ++sl) {
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = ms ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D24_UNORM_S8_UINT;
            dv.ViewDimension = ms ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            if (ms)
                dv.Texture2DMSArray = {sl, 1};
            else
                dv.Texture2DArray = {0, sl, 1};
            dev->CreateDepthStencilView(depth[ms].Get(), &dv, dsvAt(ms * 2 + sl));
        }
    for (UINT ms = 0; ms < 2; ++ms) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        DXGI_FORMAT srv{};
        const char* why = nullptr;
        gh::depth_route(ms ? 4 : 1, ms ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS, srv, why);
        sv.Format = srv;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (ms) {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            sv.Texture2DMSArray = {0, 1};
        } else {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray = {0, 1, 0, 1, 0, 0.0f};
        }
        dev->CreateShaderResourceView(depth[ms].Get(), &sv,
                                      {heap->GetCPUDescriptorHandleForHeapStart().ptr + (ms * 2) * step});
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R32_FLOAT;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        dev->CreateUnorderedAccessView(ours.Get(), nullptr, &uv,
                                       {heap->GetCPUDescriptorHandleForHeapStart().ptr + (ms * 2 + 1) * step});
    }
    ComPtr<ID3D12CommandQueue> q;
    ComPtr<ID3D12CommandAllocator> a;
    ComPtr<ID3D12GraphicsCommandList> l;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
    dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), nullptr, IID_PPV_ARGS(&l));
    const float values[2][2] = {{0.5f, 1.0f}, {0.25f, 0.75f}};
    for (UINT ms = 0; ms < 2; ++ms)
        for (UINT sl = 0; sl < 2; ++sl)
            l->ClearDepthStencilView(dsvAt(ms * 2 + sl), D3D12_CLEAR_FLAG_DEPTH, values[ms][sl], 0, 0, nullptr);
    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(root.Get());
    const uint32_t k[4] = {X0, Y0, RW, RH};
    for (UINT ms = 0; ms < 2; ++ms) {
        D3D12_RESOURCE_BARRIER b[2] = {};
        b[0].Transition = {depth[ms].Get(), 0, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        b[1].Transition = {ours.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        l->ResourceBarrier(2, b);
        l->SetPipelineState(pso[ms].Get());
        l->SetComputeRoot32BitConstants(0, 4, k, 0);
        l->SetComputeRootDescriptorTable(
            1, {heap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(ms * 2) * step});
        l->Dispatch((RW + 7) / 8, (RH + 7) / 8, 1);
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        l->ResourceBarrier(1, &b[1]);
        D3D12_TEXTURE_COPY_LOCATION into{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
            from{ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        into.PlacedFootprint = {static_cast<UINT64>(256) * RH * ms, {DXGI_FORMAT_R32_FLOAT, RW, RH, 1, 256}};
        l->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
        std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
        l->ResourceBarrier(1, &b[0]);
    }
    l->Close();
    ID3D12CommandList* lists[] = {l.Get()};
    q->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    q->Signal(fence.Get(), 1);
    const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 20000);
    CloseHandle(ev);
    const uint8_t* m = nullptr;
    int wrong[2] = {};
    if (SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&m))))) {
        for (UINT ms = 0; ms < 2; ++ms)
            for (UINT y = 0; y < RH; ++y)
                for (UINT x = 0; x < RW; ++x) {
                    float v;
                    std::memcpy(&v, m + 256 * RH * ms + 256 * y + 4 * x, 4);
                    wrong[ms] += std::fabs(v - values[ms][0]) > 1e-3f ? 1 : 0;
                }
        back->Unmap(0, nullptr);
    } else {
        wrong[0] = wrong[1] = -1;
    }
    const bool removed = FAILED(dev->GetDeviceRemovedReason());
    const bool ok = wrong[0] == 0 && wrong[1] == 0 && !removed;
    std::printf(
        "d3d12 multiview gate ghost depth WARP: slice 0 of a x4 R32 depth (0.25; slice 1 0.75) wrong %d of %u, of a "
        "x1 R24G8 depth (0.5; slice 1 1.0) wrong %d of %u, device_removed=%d -> %s\n",
        wrong[1], RW * RH, wrong[0], RW * RH, removed ? 1 : 0, ok ? "PASS" : "CHECK");
    const bool todayCopies = gh::depth_route_before(4, DXGI_FORMAT_R32_TYPELESS) != gh::kDepthRefused;
    std::printf("d3d12 multiview gate ghost depth WARP control: today's probe on the x4 depth copies %d -> %s\n",
                todayCopies ? 1 : 0, todayCopies ? "CHECK" : "FAIL as it must");
    check(ok, "ghost depth: our compute reads slice 0's sample 0 of a multisampled depth, and a depth with stencil");
}

// The spray ghost's probe and bisect, offline. The probe's counters: a reader that read last frame's flags (the
// producer's frame before) counts its car's old place as stale; control, a reader of this frame's flags counts none.
// The bisect: its phases in order, 20 s each, one switch changed in each against the keys.
void ghost_logic_checks() {
    namespace gh = simqvfr::mv12::ghost;
    constexpr uint32_t kW = 16, kH = 4;
    // The flags: a car 4 px wide at x 2 in the frame before, at x 6 this frame (the head turned).
    std::vector<uint8_t> made0(kW * kH, 0), made1(kW * kH, 0);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < 4; ++x) made0[y * kW + 2 + x] = 1, made1[y * kW + 6 + x] = 1;
    const std::vector<uint8_t> staleSeen = made0, freshSeen = made1;
    const gh::Compare bad =
        gh::compare({made0.data(), kW}, {made0.data(), kW}, {made1.data(), kW}, {staleSeen.data(), kW}, kW, kH, 1);
    const gh::Compare good =
        gh::compare({made0.data(), kW}, {made0.data(), kW}, {made1.data(), kW}, {freshSeen.data(), kW}, kW, kH, 1);
    // (the car moved 4 px: 4 columns where only the old car is, 4 where only the new: 8 columns differ, all of them as
    // the frame before had them; the reader unchanged while the truth changed: the same 8 columns)
    const bool probeOk = bad.texels == kW * kH && bad.differ == 8 * kH && bad.stale == 8 * kH && bad.frozen == 8 * kH;
    std::printf(
        "d3d12 multiview gate ghost probe counters: a reader of last frame's flags: differ=%llu stale=%llu "
        "frozen=%llu of %llu (want %u, %u, %u) -> %s\n",
        static_cast<unsigned long long>(bad.differ), static_cast<unsigned long long>(bad.stale),
        static_cast<unsigned long long>(bad.frozen), static_cast<unsigned long long>(bad.texels), 8 * kH, 8 * kH,
        8 * kH, probeOk ? "PASS" : "CHECK");
    const bool controlStale = good.stale > 0 || good.differ > 0;
    std::printf(
        "d3d12 multiview gate ghost probe counters control: a reader of this frame's flags: differ=%llu stale=%llu "
        "-> %s\n",
        static_cast<unsigned long long>(good.differ), static_cast<unsigned long long>(good.stale),
        !controlStale ? "FAIL as it must" : "CHECK (a fresh reader counted stale)");
    check(probeOk && !controlStale, "ghost probe: last frame's flags at the reader counted stale, this frame's not");
    // Rows apart by their pitch (readback rows are 256-byte aligned): the same counts.
    std::vector<uint8_t> wide0(kH * 256, 0), wide1(kH * 256, 0), wideSeen(kH * 256, 0);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x)
            wide0[y * 256 + x] = made0[y * kW + x], wide1[y * 256 + x] = made1[y * kW + x],
                            wideSeen[y * 256 + x] = staleSeen[y * kW + x];
    const gh::Compare pitched =
        gh::compare({wide0.data(), 256}, {wide0.data(), 256}, {wide1.data(), 256}, {wideSeen.data(), 256}, kW, kH, 1);
    check(pitched.stale == bad.stale && pitched.differ == bad.differ, "ghost probe: rows read at their pitch");
    // The bisect.
    int order[gh::kPhases + 1];
    for (int i = 0; i <= gh::kPhases; ++i) order[i] = gh::phase_at(static_cast<uint64_t>(i) * 20000 + 19999, 20000);
    bool orderOk = order[gh::kPhases] == gh::kAllOn;
    for (int i = 0; i < gh::kPhases; ++i) orderOk = orderOk && order[i] == i;
    const gh::Switches keys;  // (the defaults: as configured with the keys at their defaults)
    int changed[gh::kPhases] = {};
    for (int p = 0; p < gh::kPhases; ++p) {
        const gh::Switches e = gh::effective(p, keys);
        changed[p] = (e.widen != keys.widen) + (e.wholeClear != keys.wholeClear) +
                     (e.twoViewports != keys.twoViewports) + (e.fadeSubst != keys.fadeSubst) +
                     (e.perEye != keys.perEye) + (e.composite != keys.composite) + (e.focusViews != keys.focusViews) +
                     (e.slice1 != keys.slice1) + (e.focusAa != keys.focusAa);
    }
    bool oneEach = changed[gh::kAllOn] == 0;
    for (int p = 1; p < gh::kPhases; ++p) oneEach = oneEach && changed[p] == 1;
    const gh::Switches none = gh::effective(-1, keys);
    const bool noneSame = none.widen && !none.wholeClear && !none.twoViewports && none.fadeSubst && none.perEye &&
                          none.composite && none.focusViews && none.slice1 && none.focusAa;
    const bool bisectOk =
        orderOk && oneEach && noneSame && gh::kPhases == 10 && !gh::effective(gh::kNoWiden, keys).widen &&
        gh::effective(gh::kWholeClear, keys).wholeClear && gh::effective(gh::kTwoViewports, keys).twoViewports &&
        !gh::effective(gh::kNoFadeSubst, keys).fadeSubst && !gh::effective(gh::kNoPerEye, keys).perEye &&
        !gh::effective(gh::kNoComposite, keys).composite && !gh::effective(gh::kNoFocusViews, keys).focusViews &&
        !gh::effective(gh::kNoSlice1, keys).slice1 && !gh::effective(gh::kNoFocusAa, keys).focusAa;
    std::string orderText;
    for (int i = 0; i <= gh::kPhases; ++i) orderText += (i ? " " : "") + std::to_string(order[i]);
    std::printf(
        "d3d12 multiview gate ghost bisect: %d phases at 20 s each, then round: %s; one switch changed in each (P0 "
        "none) %d; no bisect: the keys %d -> %s\n",
        gh::kPhases, orderText.c_str(), oneEach, noneSame, bisectOk ? "PASS" : "CHECK");
    const int noClock = gh::phase_at(140000, 0);
    std::printf("d3d12 multiview gate ghost bisect control: no phase length, phase %d at 140 s (stays P0) -> %s\n",
                noClock, noClock == gh::kAllOn ? "FAIL as it must" : "CHECK");
    check(bisectOk && noClock == gh::kAllOn, "ghost bisect: phases in order, one switch each, none without it");
    // The new phases latched by each list at its reset: focus views off as the GPU profile's P2 (the eyes alone, the
    // rooms still made), focus AA off as its P1; a profile phase of its own wins; slice 1 off is a flag of its own.
    // Control: today's latching (the profile's phase only) leaves a list in P0 in the focus-views-off phase.
    namespace pf = simqvfr::mv12::prof;
    const bool latchOk =
        gh::list_phase(gh::kNoFocusViews, pf::kP0) == pf::kP2 && gh::list_phase(gh::kNoFocusAa, pf::kP0) == pf::kP1 &&
        gh::list_phase(gh::kNoSlice1, pf::kP0) == pf::kP0 && gh::list_phase(gh::kNoFocusViews, pf::kP3) == pf::kP3 &&
        gh::list_phase(-1, pf::kP0) == pf::kP0;
    std::printf(
        "d3d12 multiview gate ghost bisect latch: focus views off -> P%d, focus AA off -> P%d, slice 1 off -> P%d, "
        "under the profile's P3 -> P%d, no bisect -> P%d -> %s\n",
        gh::list_phase(gh::kNoFocusViews, pf::kP0), gh::list_phase(gh::kNoFocusAa, pf::kP0),
        gh::list_phase(gh::kNoSlice1, pf::kP0), gh::list_phase(gh::kNoFocusViews, pf::kP3), gh::list_phase(-1, pf::kP0),
        latchOk ? "PASS" : "CHECK");
    const uint8_t latchedToday = pf::kP0;  // (today: a list latches prof::phase() alone)
    std::printf(
        "d3d12 multiview gate ghost bisect latch control: today's latching in the focus-views-off phase -> P%d -> %s\n",
        latchedToday, latchedToday == pf::kP2 ? "CHECK" : "FAIL as it must");
    check(latchOk, "ghost bisect: focus views off and focus AA off latch the GPU profile's P2 and P1 per list");

    // Frame-correct pairing. ACE records frame f's flags on one list and its reader on the other, a frame of ours
    // later (f1d34: two lists alternating), so our frame counter pairs frame f's reader with frame f + 1's producer.
    // The reader here reads its own frame's flags (no ghost): tagged by ACE's frame, no pixel counts as last frame's;
    // control, today's pairing by our frame counter counts the car's old place (the probe's own artifact).
    {
        constexpr uint32_t kPw = 24, kPh = 4, kFrames = 4;
        std::vector<uint8_t> made[kFrames + 1];
        for (uint32_t f = 1; f <= kFrames; ++f) {
            made[f].assign(kPw * kPh, 0);
            for (uint32_t y = 0; y < kH; ++y)
                for (uint32_t x = 0; x < 4; ++x) made[f][y * kW + 2 + 4 * f + x] = 1;  // (the car 4 px further a frame)
        }
        gh::Tagged truth[kFrames], seen[kFrames];
        for (uint32_t f = 1; f <= kFrames; ++f) {
            truth[f - 1] = {gh::shot_frame(f - 1, 1), f * 10ull, f};      // (its list's first marker clear: frame f)
            seen[f - 1] = {gh::shot_frame(f, 0), f * 10ull + 15, f + 1};  // (the next list, before its own clear)
        }
        const auto run = [&](const gh::Pairing& p) {
            uint64_t m = 0;
            for (const gh::Quad& q : p.quads) {
                const auto img = [&](const gh::Tagged* t, int i) {
                    // (each shot's image: the flags of the ACE frame it holds; a seen one reads its frame's flags)
                    const uint64_t f = t == truth ? t[i].frame : seen[i].frame;
                    return gh::Image{made[f].data(), kPw};
                };
                m += gh::compare(img(truth, q.truth0), img(seen, q.seen0), img(truth, q.truth1), img(seen, q.seen1), kW,
                                 kH, 1)
                         .stale;
            }
            return m;
        };
        const gh::Pairing byFrame = gh::pair_by_frame(truth, kFrames, seen, kFrames);
        const gh::Pairing byOurs = gh::pair_by_our_frame(truth, kFrames, seen, kFrames);
        const uint64_t mFrame = run(byFrame), mOurs = run(byOurs);
        const uint32_t cross = gh::cross_frame_pairs(byOurs, truth, seen);
        const bool ok = byFrame.quads.size() == 3 && byFrame.noBefore == 1 && byFrame.unresolved == 0 && mFrame == 0 &&
                        gh::shot_frame(7, 2) == 9;
        std::printf(
            "d3d12 multiview gate ghost pairing: by ACE's frame (GPU order) %zu pair(s), dropped %u (without the frame "
            "before %u), M=%llu -> %s\n",
            byFrame.quads.size(), byFrame.dropped(), byFrame.noBefore, static_cast<unsigned long long>(mFrame),
            ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate ghost pairing control: today's pairing by our frame counter, %zu pair(s), %u of them "
            "across ACE frames, M=%llu -> %s\n",
            byOurs.quads.size(), cross, static_cast<unsigned long long>(mOurs),
            mOurs > 0 && cross > 0 ? "FAIL as it must" : "CHECK (no artifact: the gate can't tell)");
        check(ok, "ghost pairing: a reader of its own frame's flags pairs with that frame's producer, nothing stale");
        check(mOurs > 0 && cross > 0, "ghost pairing control: our frame counter pairs different ACE frames");
        // A reader whose list was never submitted is dropped as unresolved, never paired.
        gh::Tagged lost[1] = {{0, 99, 9}};
        const gh::Pairing unresolved = gh::pair_by_frame(truth, kFrames, lost, 1);
        check(unresolved.unresolved == 1 && unresolved.quads.empty(), "ghost pairing: an unsubmitted reader dropped");
    }

    // The scene depth in every AA mode: under MSAA its sample 0 by our compute; control, today's rule (no copy of a
    // multisampled depth: f1d34's "the scene depth is multisampled (MSAA): no copy of it").
    {
        DXGI_FORMAT srv[6] = {};
        const char* why[6] = {};
        const gh::DepthRoute ms = gh::depth_route(4, DXGI_FORMAT_R32_TYPELESS, srv[0], why[0]);
        const gh::DepthRoute single = gh::depth_route(1, DXGI_FORMAT_R32_TYPELESS, srv[1], why[1]);
        const gh::DepthRoute typed = gh::depth_route(1, DXGI_FORMAT_D32_FLOAT, srv[2], why[2]);
        const gh::DepthRoute typedMs = gh::depth_route(4, DXGI_FORMAT_D32_FLOAT, srv[3], why[3]);
        const gh::DepthRoute stencil = gh::depth_route(1, DXGI_FORMAT_R24G8_TYPELESS, srv[4], why[4]);
        const gh::DepthRoute stencilMs = gh::depth_route(8, DXGI_FORMAT_R32G8X24_TYPELESS, srv[5], why[5]);
        const bool ok = ms == gh::kDepthSample0 && srv[0] == DXGI_FORMAT_R32_FLOAT && single == gh::kDepthCopy &&
                        typed == gh::kDepthCopy && typedMs == gh::kDepthRefused && why[3] &&
                        stencil == gh::kDepthSample0 && srv[4] == DXGI_FORMAT_R24_UNORM_X8_TYPELESS &&
                        stencilMs == gh::kDepthSample0 && srv[5] == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        std::printf(
            "d3d12 multiview gate ghost scene depth: x4 R32 %d (srv %d), x1 R32 %d, x1 D32 %d, x4 D32 %d (\"%s\"), x1 "
            "R24G8 %d, x8 R32G8X24 %d (0 copy, 1 sample 0, 2 refused) -> %s\n",
            ms, srv[0], single, typed, typedMs, why[3] ? why[3] : "-", stencil, stencilMs, ok ? "PASS" : "CHECK");
        const gh::DepthRoute before = gh::depth_route_before(4, DXGI_FORMAT_R32_TYPELESS);
        std::printf("d3d12 multiview gate ghost scene depth control: today's rule on the x4 depth -> %d -> %s\n",
                    before, before == gh::kDepthRefused ? "FAIL as it must" : "CHECK");
        check(ok && before == gh::kDepthRefused, "ghost scene depth: a multisampled depth's sample 0 compared too");
    }

    // The velocity check: rows that make a camera motion of 0.1 NDC in x (factor 0.5, -0.5: 0.05 a texel, 1.6 eye px
    // at 32 px wide) over a 16 x 8 region at 8,4 of a 32 x 16 eye; ACE's velocity matches it but for a car of 4 x 4
    // carrying last frame's motion (0.0625 more: 2 eye px off) and 2 x 2 texels ACE left zero. Control: today's probe
    // checks no velocity (nothing counted).
    {
        constexpr uint32_t kVw = 16, kVh = 8, kEyeW = 32, kEyeH = 16;
        gh::MotionRows m;
        for (int i = 0; i < 4; ++i) m.inv[i][i] = m.cur[i][i] = m.prev[i][i] = 1;
        m.prev[3][0] = -0.1f;  // (the previous frame's x 0.1 NDC to the left)
        m.factor[0] = 0.5f, m.factor[1] = -0.5f;
        std::vector<float> depth(kVw * kVh, 0.5f), vel(kVw * kVh * 2, 0.0f);
        for (uint32_t y = 0; y < kVh; ++y)
            for (uint32_t x = 0; x < kVw; ++x) {
                float* v = &vel[(y * kVw + x) * 2];
                v[0] = 0.05f;
                if (x >= 4 && x < 8 && y >= 2 && y < 6) v[0] += 0.0625f;  // (the car)
                if (x >= 12 && x < 14 && y < 2) v[0] = 0;                 // (ACE's zero texels)
            }
        float at[2] = {};
        const bool rebuilt = gh::camera_motion_at(m, 0.5f, 0.5f, 0.5f, at) && std::fabs(at[0] - 0.05f) < 1e-5f &&
                             std::fabs(at[1]) < 1e-5f;
        const gh::Velocity v =
            gh::velocity_check(m, depth.data(), kVw, vel.data(), kVw * 2, 8, 4, kVw, kVh, kEyeW, kEyeH, 1.0f);
        const double meanX = v.disagree ? v.dx / v.disagree : 0;
        const bool ok = rebuilt && v.texels == kVw * kVh && v.zero == 4 && v.compared == kVw * kVh - 4 &&
                        v.disagree == 16 && std::fabs(meanX - 2.0) < 1e-3 && gh::half_to_float(0x3c00) == 1.0f &&
                        gh::half_to_float(0xb800) == -0.5f;
        std::printf(
            "d3d12 multiview gate ghost velocity: rebuilt %.4f,%.4f (want 0.05,0); texels %llu, zero %llu, compared "
            "%llu, disagreeing %llu (want 16), their mean offset %.3f eye px (want 2) -> %s\n",
            at[0], at[1], static_cast<unsigned long long>(v.texels), static_cast<unsigned long long>(v.zero),
            static_cast<unsigned long long>(v.compared), static_cast<unsigned long long>(v.disagree), meanX,
            ok ? "PASS" : "CHECK");
        const gh::Velocity today{};  // (today's probe: no velocity check)
        std::printf("d3d12 multiview gate ghost velocity control: today's probe, disagreeing %llu -> %s\n",
                    static_cast<unsigned long long>(today.disagree),
                    today.disagree == 16 ? "CHECK" : "FAIL as it must");
        check(ok, "ghost velocity: ACE's velocity against the camera motion rebuilt from depth and the packing rows");
    }

    // Our writes to slice 0 of a room: which slice a subresource names (one mip and 8 mips, a stencil plane), and a
    // view's slices. Control: today's probe audits nothing (a slice-0 write of ours goes uncounted).
    {
        const bool ok = gh::slice_of(0, 1, 2) == 0 && gh::slice_of(1, 1, 2) == 1 && gh::slice_of(8, 8, 2) == 1 &&
                        gh::slice_of(7, 8, 2) == 0 && gh::slice_of(16, 8, 2) == 0 && gh::slice_of(25, 8, 2) == 1 &&
                        !gh::view_covers_slice0(true, true, 1, 1) && gh::view_covers_slice0(true, true, 0, 2) &&
                        gh::view_covers_slice0(false, false, 0, 0);
        std::printf(
            "d3d12 multiview gate ghost slice 0 audit: slices of subresources 0,1 (1 mip) %u,%u, 7,8 (8 mips) %u,%u, "
            "16,25 (plane 1) %u,%u; a slice-1 view covers slice 0 %d -> %s\n",
            gh::slice_of(0, 1, 2), gh::slice_of(1, 1, 2), gh::slice_of(7, 8, 2), gh::slice_of(8, 8, 2),
            gh::slice_of(16, 8, 2), gh::slice_of(25, 8, 2), gh::view_covers_slice0(true, true, 1, 1),
            ok ? "PASS" : "CHECK");
        check(ok, "ghost slice 0 audit: a subresource's slice and a view's slices");
    }
}

// A twin's screen-mask record beside its shaders in the cache: a hit keeps what the rules did; a damaged record (a slot
// that isn't its index's, a reg past 4096, a cut file) is no hit: the twin is made again.
void mask_cache_checks() {
    constexpr char kTriVs[] = R"(
struct O { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    const float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.tc = p;
    return o;
})";
    constexpr char kShadowPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
SamplerState samPoint : register(s0);
float2 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float4 w = mul(inverseViewProjection, float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1));
    return float2(w.x / w.w < edge.x ? 1 : 0, w.y / w.w);
})";
    std::string err;
    const auto vs = dxil::compile_hlsl(kTriVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
    const auto ps = dxil::compile_hlsl(kShadowPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
    const D3D12_SHADER_BYTECODE v{vs.data(), vs.size()}, p{ps.data(), ps.size()};
    const std::wstring dir = proc_temp(L"mv12-mask-cache");
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const mv::TwinShaders made = mv::twin_shaders(v, p, 999, 0, dir, true, true);
    const mv::TwinShaders hit = mv::twin_shaders(v, p, 999, 0, dir, true, true);
    const std::filesystem::path rec =
        std::filesystem::path(dir) /
        (mv::twin_cache_key(v, p, 999, 0, mv::kTwinRewriteVersion, true, true) + ".masks.txt");
    int damagedHits = 0;
    for (const char* bad :
         {"reads 1\n0 0 90 0 0 0 7\nproducer 1\nmapped 1 0\nunmapped 0\nwhy \n",
          "reads 1\n0 0 5000 0 0 0 0\nproducer 1\nmapped 1 0\nunmapped 0\nwhy \n", "reads 0\nproducer"}) {
        std::ofstream(rec, std::ios::binary | std::ios::trunc) << bad;
        const mv::TwinShaders again = mv::twin_shaders(v, p, 999, 0, dir, true, true);
        damagedHits += again.fromCache ? 1 : 0;
    }
    const bool ok = made.why.empty() && made.producer && !made.fromCache && hit.fromCache && hit.producer &&
                    hit.producerMapped == made.producerMapped && damagedHits == 0;
    std::printf(
        "d3d12 multiview gate screen masks cache: made producer=%d, hit=%d producer=%d, damaged records taken=%d "
        "of 3 -> %s\n",
        made.producer ? 1 : 0, hit.fromCache ? 1 : 0, hit.producer ? 1 : 0, damagedHits, ok ? "PASS" : "CHECK");
    check(ok, "screen masks: the twin cache keeps the rules' record; a damaged record is no hit (made again)");
}

// ---- focus screen masks on ACE's chain-off frame (WARP, real hooks, the debug layer) ----
// Each frame: a per-eye depth pass (a scene draw: 12 vertices) writing 0.5 + 0.5 x the eye's NDC x; a deferred-shadows
// shaped producer (a per-eye full-screen pass: TEXCOORD x k + c reads that depth, the world position rebuilt with an
// inverse block from (2 tc - 1, -(2 tc - 1), depth, 1); its mask 1 where world x < kMaskEdge); a per-eye material
// reading the mask at SV_Position / screen through a bindless index in its frame constants (at register 5.y, the
// screen at 3: nothing of ACE's layout). World x is the eye-local pixel / 64, so the edge sits at eye pixel 34.5: the
// middle of an eye texel, where the eye's mask (point-sampled) puts it at 34.0, two focus pixels off at density 4.
// Asserted on pixels: every focus pixel's mask is the analytic one at its own eye position, both eyes; the eyes as the
// eye pass draws them. `on` false: the same frame with the masks off (the paths of 817bda78): the control.
constexpr double kMaskEdgePx = 34.5;
// One run's switches: the masks; the material stereo (doubled by its twin through focus_pass: ACE's path) or per eye;
// its sampler linear; frames in flight (three lists, no wait per frame); once resolved, the mask texture let go by the
// game and made again at the same bindless index, then the lists moved to a heap made after that; the producer's depth
// a texture that isn't a room (its redraw must be refused).
struct MaskCase {
    bool on = true, stereo = false, linear = false, inFlight = false, churn = false, nonRoomDepth = false;
    // ACE's: the mask drawn at half resolution (half the atlas each way: never a room), and another pipeline reading
    // the depth room (the hi-Z) through the same register in turn with the materials.
    bool halfRes = false;
    bool hizFirst = false;  // (halfRes) the hi-Z reader always before the materials, one root signature for both
    bool decoy = false;     // (halfRes) a pass of the producer's shape into another plain target, a depth bound
    // ACE's: the producer also reads normals at the eye-atlas UV from a texture that isn't a room (the eye's size
    // only): read at the eye's resolution, the depth (a room) from slice 1
    bool normals = false;
    uint32_t tail = 0;   // the heap tail a grown heap gets (0: as without the tests' limit), as ACE's near the limit
    int postPasses = 0;  // then frames in flight with this many post passes each (doubled on slice 1, the chain on)
    bool p6 = false;     // then a few frames in the GPU profile's P6 (the masks off), then back to P0
    // (stereo) focus culling's split for the material (mode 2, its flag twin); then the producer no longer drawn (its
    // mask kept, never cleared): no slot resolved, as ACE's race; masksBlock the control (the old blocker)
    uint32_t split = 0;
    bool producerStops = false, masksBlock = false;
    bool writers = false;  // ace_multiview_mask_writers on for the run
    // ace_multiview_focus_textures on, the density past what the eye holds: the focus views in focus textures, the
    // mask's too (a room's, or ours one slice of their size); `scaleOff` the control: the store scale left at 1
    bool focusTextures = false, scaleOff = false;
    double density = 4.0;
};
struct MaskRun {
    int focusWrong = -1, eyesWrong = -1;
    int magnifiedWrong = -1;    // focus pixels that aren't the eye mask at their eye pixel (0: the eye mask magnified)
    int otherIndexWrong = -1;   // (on) the material's index changed to another slot naming the same texture
    double edge[2] = {-1, -1};  // each eye's edge (world x) as its focus view shows it
    uint32_t pixels = 0;
    mv::ScreenMaskCounts counts;
    uint64_t refused = 0;  // producer redraws refused in this run
    int errors = -1;
    bool held = false;     // (churn) the let-go texture still referenced by us when the game released it
    bool removed = false;  // the device removed
    int churnWrong = -1;   // (churn) focus pixels wrong at the end, after the new texture and the later heap
    int hizWrong = -1;     // (halfRes) the hi-Z reader's focus pixels that aren't its eye's texture at their eye pixel
    uint32_t hizPixels = 0;
    uint64_t postDoubled = 0, postRingFull = 0, postHeld = 0;  // (postPasses) over the loaded frames
    int postFrames = 0;
    bool tables = false;  // the heap got our mask tables
    // (p6) in P6: focus pixels against the analytic mask and the eye mask magnified, producer refusals counted; then
    // back in P0: focus pixels against the analytic mask
    int p6Wrong = -1, p6Magnified = -1, p6BackWrong = -1;
    uint64_t p6Refused = 0;
    // (producerStops) after it stopped: focus pixels against the eye mask magnified, the slots resolved, the blockers
    // and split draws with the eye masks over those frames, the focus views still shown
    int stopMagnified = -1;
    uint64_t stopBits = ~0ull, stopBlockers = 0, stopEyeMasks = 0, splitDraws = 0;
    bool stopReady = false;
};
MaskRun screen_mask_run(Run& r, const std::function<int(const char*)>& errors, const MaskCase& mc) {
    MaskRun out;
    mv::set_post_chain(false);
    mv::set_focus_aa_for_tests(false, 0);
    mv::set_stages(mv::kStagePost | mv::kStagePerEye, false);
    mv::set_screen_masks(mc.on);
    mv::set_mask_writers(mc.writers);
    mv::set_tail_wanted(mc.tail);
    mv::set_focus_textures(mc.focusTextures);
    mv::focus_textures_settle_ms(0);
    mv::focus_textures_scale_off(mc.scaleOff);
    const uint64_t refused0 = mv::screen_mask_counts().producerRefused;
    std::string err;
    constexpr char kQuadVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    return float4(p.x * 2 - 1, 1 - p.y * 2, 0.5, 1);
})";
    constexpr char kStereoQuadVs[] = R"(
struct O { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; };
O main(uint id : SV_VertexID, uint inst : SV_InstanceID) {
    const uint v = id % 6;
    const float2 p = float2(v == 1 || v == 4 || v == 5 ? 1 : 0, v == 2 || v == 3 || v == 5 ? 1 : 0);
    O o;
    o.pos = float4(p.x * 2 - 1, 1 - p.y * 2, 0.5, 1);
    o.vp = inst & 1;
    return o;
})";
    constexpr char kDepthPs[] = R"(
cbuffer E : register(b0) { float4 eye; };
float main(float4 pos : SV_Position) : SV_Target {
    const float x = pos.x >= eye.x ? pos.x - eye.x : pos.x;
    return 0.5 + 0.5 * (x / eye.x * 2 - 1);
})";
    constexpr char kTriVs[] = R"(
struct O { float4 pos : SV_Position; float2 tc : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    const float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    o.tc = p;
    return o;
})";
    constexpr char kShadowPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
SamplerState samPoint : register(s0);
float2 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float4 ndc = float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1);
    const float4 w = mul(inverseViewProjection, ndc);
    const float3 world = w.xyz / w.w;
    return float2(world.x < edge.x ? 1 : 0, world.y);
})";
    constexpr char kShadowNormalsPs[] = R"(
cbuffer Params : register(b0) { float4x4 inverseViewProjection; float4 uvScaleAndOffset; float4 edge; };
Texture2D<float> depthTex : register(t0);
Texture2D<float> normalTex : register(t1);
SamplerState samPoint : register(s0);
float2 main(float4 pos : SV_Position, float2 tc : TEXCOORD0) : SV_Target {
    const float2 uv = tc * uvScaleAndOffset.xy + uvScaleAndOffset.zw;
    const float d = depthTex.SampleLevel(samPoint, uv, 0);
    const float n = normalTex.SampleLevel(samPoint, uv, 0);
    const float4 ndc = float4(tc.x * 2 - 1, -(tc.y * 2 - 1), d, 1);
    const float4 w = mul(inverseViewProjection, ndc);
    const float3 world = w.xyz / w.w;
    return float2(world.x < edge.x ? 1 : 0, world.y + n);
})";
    constexpr char kMaterialPs[] = R"(
cbuffer Frame : register(b0) { float4 pad0[3]; float4 screen; float4 pad1; uint4 idx; };
Texture2D<float4> bindless[] : register(t0, space1);
SamplerState s : register(s0);
float4 main(float4 pos : SV_Position) : SV_Target {
    const float m = bindless[NonUniformResourceIndex(idx.y)].SampleLevel(s, pos.xy / screen.xy, 0).x;
    return float4(m, 0, 0, 1);
})";
    const std::vector<std::wstring> vsArgs{L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"},
        psArgs{L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto quadVs = dxil::compile_hlsl(kQuadVs, vsArgs, &err),
               stereoVs = dxil::compile_hlsl(kStereoQuadVs, vsArgs, &err),
               depthPs = dxil::compile_hlsl(kDepthPs, psArgs, &err), triVs = dxil::compile_hlsl(kTriVs, vsArgs, &err),
               shadowPs = dxil::compile_hlsl(mc.normals ? kShadowNormalsPs : kShadowPs, psArgs, &err),
               matPs = dxil::compile_hlsl(kMaterialPs, psArgs, &err);
    D3D12_STATIC_SAMPLER_DESC point{};
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    point.MaxLOD = D3D12_FLOAT32_MAX;
    point.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC matSampler = point;
    if (mc.linear) matSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;  // (ACE's: a bilinear read of the mask)
    D3D12_ROOT_PARAMETER dp{};
    dp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    dp.Constants = {0, 0, 4};
    const auto dBlob = serialize({1, &dp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    const D3D12_DESCRIPTOR_RANGE depthRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, mc.normals ? 2u : 1u, 0, 0, 0};
    const D3D12_DESCRIPTOR_RANGE bindlessRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0};
    D3D12_ROOT_PARAMETER pp[2] = {};
    pp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    pp[0].Descriptor = {0, 0};
    pp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    pp[1].DescriptorTable = {1, &depthRange};
    pp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto pBlob = serialize({2, pp, 1, &point, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    D3D12_ROOT_PARAMETER mp[2] = {pp[0], pp[1]};
    mp[1].DescriptorTable = {1, &bindlessRange};
    const auto mBlob = serialize({2, mp, 1, &matSampler, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> depthRoot, prodRoot, matRoot;
    r.device->CreateRootSignature(0, dBlob.data(), dBlob.size(), IID_PPV_ARGS(&depthRoot));
    r.device->CreateRootSignature(0, pBlob.data(), pBlob.size(), IID_PPV_ARGS(&prodRoot));
    r.device->CreateRootSignature(0, mBlob.data(), mBlob.size(), IID_PPV_ARGS(&matRoot));
    auto pso = [&](ID3D12RootSignature* root, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps,
                   DXGI_FORMAT f, DXGI_FORMAT depth = DXGI_FORMAT_UNKNOWN) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root;
        d.VS = {vs.data(), vs.size()};
        d.PS = {ps.data(), ps.size()};
        d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = f;
        d.DSVFormat = depth;  // (depth test off: bound only)
        d.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> p;
        r.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p));
        return p;
    };
    if (mc.split) {  // (before the material's pipeline: its focus-flag twin made with its twin)
        mv::FocusCullTest t;
        t.masksBlock = mc.masksBlock;
        mv::set_focus_cull(mc.split, 0, t);
    }
    const uint64_t twins0 = mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused);
    const ComPtr<ID3D12PipelineState> depthPso = pso(depthRoot.Get(), quadVs, depthPs, DXGI_FORMAT_R32_FLOAT),
                                      prodPso = pso(prodRoot.Get(), triVs, shadowPs, DXGI_FORMAT_R32G32_FLOAT),
                                      matPso = pso(matRoot.Get(), mc.stereo ? stereoVs : quadVs, matPs,
                                                   DXGI_FORMAT_R32G32B32A32_FLOAT),
                                      hizPso = pso(matRoot.Get(), quadVs, matPs, DXGI_FORMAT_R32G32B32A32_FLOAT),
                                      decoyPso = pso(prodRoot.Get(), triVs, shadowPs, DXGI_FORMAT_R32G32_FLOAT,
                                                     DXGI_FORMAT_D32_FLOAT);
    if (mc.stereo) {  // (the stereo twin made from its creation on)
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == twins0 &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> depthRoom, maskRoom, colourRoom, cb, plainDepth;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&depthRoom));
    D3D12_RESOURCE_DESC maskDesc = td;
    maskDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
    if (mc.halfRes) {  // (half the atlas each way: not a room)
        maskDesc.Width = kAtlasW / 2;
        maskDesc.Height = kEye / 2;
    }
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &maskDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      nullptr, IID_PPV_ARGS(&maskRoom));
    td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colourRoom));
    ComPtr<ID3D12Resource> hizOut, decoyOut, decoyDepth;  // (halfRes: the hi-Z reader's output; the decoy's targets)
    {
        D3D12_RESOURCE_DESC dd = maskDesc;  // (the mask's size and format: a plain target, never named by a reader)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&decoyOut));
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                          IID_PPV_ARGS(&decoyDepth));
    }
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&hizOut));
    D3D12_RESOURCE_DESC pd2 = td;  // (not the atlas size: never a room)
    pd2.Format = DXGI_FORMAT_R32_FLOAT;
    pd2.Width = kAtlasW + 2;
    pd2.Flags = D3D12_RESOURCE_FLAG_NONE;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pd2, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                      nullptr, IID_PPV_ARGS(&plainDepth));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 1024, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    constexpr UINT kMaskIndex = 2000, kDepthSlot = 100, kHizIndex = 2500;
    uint32_t* cbWords = nullptr;
    cb->Map(0, nullptr, reinterpret_cast<void**>(&cbWords));
    {
        float* c = reinterpret_cast<float*>(cbWords);
        for (int e = 0; e < 2; ++e) {  // the producer's params per eye (column-major: register r + j column j)
            float* p = c + e * 64;
            std::memset(p, 0, 256);
            p[2 * 4 + 0] = 1;  // world.x = depth
            p[1 * 4 + 1] = 1;  // world.y = ndc y
            p[3 * 4 + 3] = 1;  // w = 1
            p[16] = 0.5f, p[17] = 1, p[18] = 0.5f * e, p[19] = 0;
            p[20] = static_cast<float>(kMaskEdgePx / kEye);
        }
        float* f = c + 128;  // the material's frame constants: screen at register 3, the index at 5.y
        std::memset(f, 0, 256);
        f[12] = float(kAtlasW), f[13] = float(kEye);
        const uint32_t idx[4] = {7, kMaskIndex, 9, 11};
        std::memcpy(f + 20, idx, sizeof(idx));
        float* hz = c + 192;  // the hi-Z reader's: the same layout, its index naming the depth room
        std::memcpy(hz, f, 256);
        const uint32_t hidx[4] = {7, kHizIndex, 9, 11};
        std::memcpy(hz + 20, hidx, sizeof(hidx));
    }
    ComPtr<ID3D12DescriptorHeap> big, rtvs;
    D3D12_DESCRIPTOR_HEAP_DESC bigDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 70000,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&big));
    D3D12_DESCRIPTOR_HEAP_DESC rd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 6};
    r.device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&rtvs));
    ComPtr<ID3D12DescriptorHeap> dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC dsd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    r.device->CreateDescriptorHeap(&dsd, IID_PPV_ARGS(&dsvs));
    const D3D12_CPU_DESCRIPTOR_HANDLE decoyDsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateDepthStencilView(decoyDepth.Get(), nullptr, decoyDsv);
    // The post load (postPasses): a post room read through a table of 4 views of the colour room, doubled on slice 1.
    ComPtr<ID3D12Resource> postRoom;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&postRoom));
    D3D12_CPU_DESCRIPTOR_HANDLE postRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    postRtv.ptr += SIZE_T{3} * r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    r.device->CreateRenderTargetView(postRoom.Get(), nullptr, postRtv);
    constexpr char kPostPs[] = R"(
Texture2D<float4> a : register(t0); Texture2D<float4> b : register(t1);
Texture2D<float4> c : register(t2); Texture2D<float4> d : register(t3);
float4 main(float4 pos : SV_Position) : SV_Target {
    const int3 p = int3(pos.xy, 0);
    return a.Load(p) + b.Load(p) * 0.5 + c.Load(p) * 0.25 + d.Load(p) * 0.125;
})";
    const auto postPs = dxil::compile_hlsl(kPostPs, psArgs, &err);
    const D3D12_DESCRIPTOR_RANGE postRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0};
    D3D12_ROOT_PARAMETER pr{};
    pr.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    pr.DescriptorTable = {1, &postRange};
    pr.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto prBlob = serialize({1, &pr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> postRoot;
    r.device->CreateRootSignature(0, prBlob.data(), prBlob.size(), IID_PPV_ARGS(&postRoot));
    const ComPtr<ID3D12PipelineState> postPso = pso(postRoot.Get(), triVs, postPs, DXGI_FORMAT_R32G32B32A32_FLOAT);
    bool postOn = false;
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
               rinc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_CPU_DESCRIPTOR_HANDLE rt[3], hizRtv{}, decoyRtv{};
    auto views = [&](ID3D12DescriptorHeap* h) {  // the game's views (in `h`) and render targets
        auto cpuAt = [&](UINT i) {
            D3D12_CPU_DESCRIPTOR_HANDLE c = h->GetCPUDescriptorHandleForHeapStart();
            c.ptr += SIZE_T{i} * inc;
            return c;
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        r.device->CreateShaderResourceView(mc.nonRoomDepth ? plainDepth.Get() : depthRoom.Get(), &sv,
                                           cpuAt(kDepthSlot));
        r.device->CreateShaderResourceView(depthRoom.Get(), &sv, cpuAt(kHizIndex));
        r.device->CreateShaderResourceView(plainDepth.Get(), &sv, cpuAt(kDepthSlot + 1));  // (normals: not a room)
        sv.Format = DXGI_FORMAT_R32G32_FLOAT;
        r.device->CreateShaderResourceView(maskRoom.Get(), &sv, cpuAt(kMaskIndex));
        r.device->CreateShaderResourceView(maskRoom.Get(), &sv, cpuAt(kMaskIndex + 1));  // (another pass's index)
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        for (UINT i = 0; i < 4; ++i) r.device->CreateShaderResourceView(colourRoom.Get(), &sv, cpuAt(3000 + i));
        ID3D12Resource* const targets[3] = {depthRoom.Get(), maskRoom.Get(), colourRoom.Get()};
        for (UINT i = 0; i < 3; ++i) {
            rt[i] = rtvs->GetCPUDescriptorHandleForHeapStart();
            rt[i].ptr += SIZE_T{i} * rinc;
            r.device->CreateRenderTargetView(targets[i], nullptr, rt[i]);
        }
        hizRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        hizRtv.ptr += SIZE_T{4} * rinc;
        r.device->CreateRenderTargetView(hizOut.Get(), nullptr, hizRtv);
        decoyRtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        decoyRtv.ptr += SIZE_T{5} * rinc;
        r.device->CreateRenderTargetView(decoyOut.Get(), nullptr, decoyRtv);
    };
    views(big.Get());
    out.tables = mc.on && mv::heap_tail(big.Get()) > 0;
    ID3D12DescriptorHeap* heapNow = big.Get();
    // Frames in flight: three allocators and lists, each waited for only when used again.
    ComPtr<ID3D12CommandAllocator> alloc[3];
    ComPtr<ID3D12GraphicsCommandList> lists[3];
    uint64_t done[3] = {};
    for (int i = 0; i < 3; ++i) {
        r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc[i]));
        r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[i].Get(), nullptr,
                                    IID_PPV_ARGS(&lists[i]));
        lists[i]->Close();
    }
    int frameNo = 0;
    bool producerOn = true;  // (producerStops: off, the mask neither drawn nor cleared)
    auto record = [&]() {
        const int k = mc.inFlight ? frameNo % 3 : 0;
        ++frameNo;
        if (done[k] && r.fence->GetCompletedValue() < done[k]) {
            const HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            r.fence->SetEventOnCompletion(done[k], ev);
            WaitForSingleObject(ev, INFINITE);
            CloseHandle(ev);
        }
        ID3D12GraphicsCommandList* l = lists[k].Get();
        alloc[k]->Reset();
        l->Reset(alloc[k].Get(), nullptr);
        ID3D12DescriptorHeap* hs[] = {heapNow};
        l->SetDescriptorHeaps(1, hs);
        auto gpuAt = [&](UINT i) {
            D3D12_GPU_DESCRIPTOR_HANDLE h = heapNow->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64{i} * inc;
            return h;
        };
        const float clear[4] = {-1, -1, -1, -1};
        for (const auto& h : rt)
            if (producerOn || h.ptr != rt[1].ptr) l->ClearRenderTargetView(h, clear, 0, nullptr);
        if (mc.halfRes) l->ClearRenderTargetView(hizRtv, clear, 0, nullptr);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        auto eyes = [&](auto draw) {
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                l->RSSetViewports(1, &v);
                l->RSSetScissorRects(1, &sc);
                draw(e);
            }
        };
        l->SetPipelineState(depthPso.Get());
        l->SetGraphicsRootSignature(depthRoot.Get());
        const float eyeW[4] = {float(kEye), 0, 0, 0};
        l->SetGraphicsRoot32BitConstants(0, 4, eyeW, 0);
        l->OMSetRenderTargets(1, &rt[0], FALSE, nullptr);
        eyes([&](int) { l->DrawInstanced(12, 1, 0, 0); });  // (12 vertices: a scene draw)
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {depthRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        l->ResourceBarrier(1, &b);
        l->SetPipelineState(prodPso.Get());
        l->SetGraphicsRootSignature(prodRoot.Get());
        l->SetGraphicsRootDescriptorTable(1, gpuAt(kDepthSlot));
        l->OMSetRenderTargets(1, &rt[1], FALSE, nullptr);
        // (the producer: full screen over one eye of its target, at its scale)
        for (int e = 0; e < 2 && producerOn; ++e) {
            const float at = mc.halfRes ? 0.5f : 1.0f;
            const D3D12_VIEWPORT v{e * kEye * at, 0, kEye * at, kEye * at, 0, 1};
            const D3D12_RECT sc{LONG(e * kEye * at), 0, LONG((e + 1) * kEye * at), LONG(kEye * at)};
            l->RSSetViewports(1, &v);
            l->RSSetScissorRects(1, &sc);
            l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
            l->DrawInstanced(3, 1, 0, 0);
        }
        b.Transition.pResource = maskRoom.Get();
        l->ResourceBarrier(1, &b);
        if (mc.decoy) {  // (the producer's shape into a target no reader names, a depth target bound with it)
            l->SetPipelineState(decoyPso.Get());
            l->OMSetRenderTargets(1, &decoyRtv, FALSE, &decoyDsv);
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{e * kEye * 0.5f, 0, kEye * 0.5f, kEye * 0.5f, 0, 1};
                const D3D12_RECT sc{LONG(e * kEye / 2), 0, LONG((e + 1) * kEye / 2), LONG(kEye / 2)};
                l->RSSetViewports(1, &v);
                l->RSSetScissorRects(1, &sc);
                l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
                l->DrawInstanced(3, 1, 0, 0);
            }
        }
        // (halfRes: the hi-Z reader, the same register naming the depth room; first every other frame, so both values
        // are read back)
        auto hiz = [&] {
            l->SetPipelineState(hizPso.Get());
            l->SetGraphicsRootSignature(matRoot.Get());
            l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 768);
            l->SetGraphicsRootDescriptorTable(1, gpuAt(0));
            l->OMSetRenderTargets(1, &hizRtv, FALSE, nullptr);
            eyes([&](int) { l->DrawInstanced(12, 1, 0, 0); });
        };
        if (mc.halfRes && (mc.hizFirst || frameNo % 2)) hiz();
        l->SetPipelineState(matPso.Get());
        l->SetGraphicsRootSignature(matRoot.Get());
        l->SetGraphicsRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 512);
        l->SetGraphicsRootDescriptorTable(1, gpuAt(0));
        l->OMSetRenderTargets(1, &rt[2], FALSE, nullptr);
        if (mc.stereo) {  // (one draw, both eyes: two viewports side by side, the eye from the instance)
            const D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                         {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            const D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            l->RSSetViewports(2, v);
            l->RSSetScissorRects(2, sc);
            l->DrawInstanced(12, 2, 0, 0);
        } else {
            eyes([&](int) { l->DrawInstanced(12, 1, 0, 0); });
        }
        if (mc.halfRes && !mc.hizFirst && !(frameNo % 2)) hiz();
        if (postOn) {  // (ACE's post: many full-screen passes a frame, each table remade in the heap tail)
            D3D12_RESOURCE_BARRIER cb2{};
            cb2.Transition = {colourRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &cb2);
            l->SetPipelineState(postPso.Get());
            l->SetGraphicsRootSignature(postRoot.Get());
            l->SetGraphicsRootDescriptorTable(0, gpuAt(3000));
            l->OMSetRenderTargets(1, &postRtv, FALSE, nullptr);
            const D3D12_VIEWPORT whole{0, 0, float(kAtlasW), float(kEye), 0, 1};
            const D3D12_RECT wholeRect{0, 0, LONG(kAtlasW), LONG(kEye)};
            l->RSSetViewports(1, &whole);
            l->RSSetScissorRects(1, &wholeRect);
            for (int p = 0; p < mc.postPasses; ++p) l->DrawInstanced(3, 1, 0, 0);
            std::swap(cb2.Transition.StateBefore, cb2.Transition.StateAfter);
            l->ResourceBarrier(1, &cb2);
        }
        D3D12_RESOURCE_BARRIER back[2] = {b, b};
        back[0].Transition.pResource = depthRoom.Get();
        for (auto& x : back) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        l->ResourceBarrier(2, back);
        l->Close();
        ID3D12CommandList* ls[] = {l};
        r.queue->ExecuteCommandLists(1, ls);
        r.queue->Signal(r.fence.Get(), ++r.value);
        done[k] = r.value;
        if (!mc.inFlight) r.wait();
    };
    mv::Geometry g;
    g.box = 0.25;
    g.centre[1][0] = 0.05f;
    mv::Geometry used = g;
    used.eyeW = used.eyeH = kEye;
    mv::focus_size(used, mc.density, 0);
    float rr[mv::kRows * 4];
    mv::remap_rows(used, true, rr);
    auto frames = [&](int most, bool untilResolved) {
        const uint64_t perEye0 = mv::count(mv::kPerEyeTwins);
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        for (int f = 0; f < most && std::chrono::steady_clock::now() < by; ++f) {
            mv::frame_from(g, mc.density, 0);
            record();
            if (untilResolved && mc.on && mv::screen_mask_counts().resolvedBits && f > 12) break;
            if (mv::count(mv::kPerEyeTwins) == perEye0 && f < 30)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        mv::frame_from(g, mc.density, 0);  // (one frame more drawn with the last decision)
        record();
        r.wait();
    };
    // (focus textures: the focus views' size as made, the colour's focus texture read in place of slice 1)
    UINT sw = kAtlasW;
    auto focus_views = [&](ID3D12Resource* room) {
        if (!mc.focusTextures) return read_slice(r, room, 1);
        std::vector<float> f;
        uint32_t fw = 0, fh = 0;
        mv::focus_textures_size(fw, fh);
        if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(room); t && fw) {
            UINT w = 0, h = 0;
            const std::vector<uint8_t> b = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
            f.resize(b.size() / 4);
            std::memcpy(f.data(), b.data(), b.size());
            used.focusW = fw, used.focusH = fh, used.capped = false, used.companion = true;
            mv::remap_rows(used, true, rr);
            sw = w;
        }
        return f;
    };
    // Focus pixels against the analytic mask (wrong), and against the eye's own mask at their eye pixel (magnified).
    auto measure = [&](int& wrong, int& magnified, double (&edge)[2]) {
        const std::vector<float> s1 = focus_views(colourRoom.Get()), s0 = read_slice(r, colourRoom.Get(), 0);
        if (s1.size() < size_t(sw) * used.focusH * 4) return wrong = magnified = -1, -1;
        wrong = magnified = 0;
        out.pixels = 0;
        for (int e = 0; e < 2; ++e) {
            const float* m = rr + 8 + 8 * e;
            int edges = 0;
            double sum = 0;
            for (UINT y = 0; y < used.focusH; ++y) {
                int firstZero = -1;
                for (UINT x = 0; x < used.focusW; ++x) {
                    const UINT ax = e * used.focusW + x;
                    const double eyeAx = m[2] + (ax + 0.5 - m[0]) * m[4], eyeAy = m[3] + (y + 0.5 - m[1]) * m[5];
                    const float got = s1[(y * sw + ax) * 4];
                    wrong += got == (eyeAx - e * kEye < kMaskEdgePx ? 1.0f : 0.0f) ? 0 : 1;
                    magnified += got == s0[(static_cast<UINT>(eyeAy) * kAtlasW + static_cast<UINT>(eyeAx)) * 4] ? 0 : 1;
                    ++out.pixels;
                    if (firstZero < 0 && got == 0.0f && x > 0 && s1[(y * sw + ax - 1) * 4] == 1.0f)
                        firstZero = static_cast<int>(x);
                }
                if (firstZero > 0) {
                    sum += (m[2] + (e * used.focusW + firstZero - m[0]) * m[4] - e * kEye) / kEye;
                    ++edges;
                }
            }
            edge[e] = edges ? sum / edges : -1;
        }
        int eyes = 0;
        for (int e = 0; e < 2; ++e)
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kEye; ++x)
                    eyes += s0[(y * kAtlasW + e * kEye + x) * 4] == (x + 0.5 < kMaskEdgePx ? 1.0f : 0.0f) ? 0 : 1;
        return eyes;
    };
    frames(400, true);
    if (mc.halfRes) frames(16, false);  // (both values read back a few times over: the alternation settled)
    out.counts = mv::screen_mask_counts();
    out.eyesWrong = measure(out.focusWrong, out.magnifiedWrong, out.edge);
    if (mc.halfRes) {  // the hi-Z reader's focus views: its eye texture at their eye pixel (untouched)
        // (focus textures: its focus views in its own focus texture, `sw` wide; none: counted as all wrong)
        const std::vector<float> s1 = focus_views(hizOut.Get()), s0 = read_slice(r, hizOut.Get(), 0);
        out.hizWrong = 0;
        out.hizPixels = 0;
        for (int e = 0; e < 2 && s1.size() >= size_t(sw) * used.focusH * 4; ++e) {
            const float* m = rr + 8 + 8 * e;
            for (UINT y = 0; y < used.focusH; ++y)
                for (UINT x = 0; x < used.focusW; ++x) {
                    const UINT ax = e * used.focusW + x;
                    const double eyeAx = m[2] + (ax + 0.5 - m[0]) * m[4], eyeAy = m[3] + (y + 0.5 - m[1]) * m[5];
                    out.hizWrong +=
                        s1[(y * sw + ax) * 4] == s0[(static_cast<UINT>(eyeAy) * kAtlasW + static_cast<UINT>(eyeAx)) * 4]
                            ? 0
                            : 1;
                    ++out.hizPixels;
                }
        }
    }
    if (mc.p6) {  // the GPU profile's P6: as a refused producer leaves it (not counted), then the masks again in P0
        const uint64_t refusedP6 = mv::screen_mask_counts().producerRefused;
        prof::test_phase(prof::kP6);
        frames(6, false);
        double edge[2];
        measure(out.p6Wrong, out.p6Magnified, edge);
        out.p6Refused = mv::screen_mask_counts().producerRefused - refusedP6;
        prof::test_phase(-1);
        frames(6, false);
        int magnified = 0;
        measure(out.p6BackWrong, magnified, edge);
    }
    if (mc.producerStops) {  // ACE's race: the producer gone, no slot resolved, the materials still read the mask
        const mv::DoublingCounts d0 = mv::doubling_counts();
        const mv::FocusCullCounts c0 = mv::focus_cull_counts();
        producerOn = false;
        frames(40, false);  // (past the coverage gate's 30 frames: shown only if every stereo draw drew them)
        out.stopBits = mv::screen_mask_counts().resolvedBits;
        const mv::DoublingCounts d1 = mv::doubling_counts();
        const mv::FocusCullCounts c1 = mv::focus_cull_counts();
        out.stopBlockers = d1.blockers - d0.blockers;
        out.stopEyeMasks = c1.splitEyeMasks - c0.splitEyeMasks;
        out.splitDraws = c1.splitDraws - c0.splitDraws;
        out.stopReady = mv::focus_ready();
        int wrong = 0;
        double edge[2];
        measure(wrong, out.stopMagnified, edge);
        producerOn = true;
    }
    if (mc.on && !mc.nonRoomDepth && !mc.halfRes) {  // a draw whose index isn't the value resolved: the eye mask
        cbWords[128 + 21] = kMaskIndex + 1;
        record();
        r.wait();
        int magnified = 0;
        double edge[2];
        measure(out.otherIndexWrong, magnified, edge);
        cbWords[128 + 21] = kMaskIndex;
    }
    if (mc.postPasses) {  // frames in flight with the post load: every pass doubled, none left for want of slots
        mv::post_any_adapter(true);
        mv::set_post_chain(true);
        postOn = true;
        frames(4, false);  // (settle)
        const uint64_t d0 = mv::count(mv::kPostDraws), f0 = mv::count(mv::kPostRingFull), h0 = mv::count(mv::kPostHeld);
        out.postFrames = 30;
        for (int f = 0; f < out.postFrames; ++f) {
            mv::frame_from(g, mc.density, 0);
            record();
        }
        r.wait();
        out.postDoubled = mv::count(mv::kPostDraws) - d0;
        out.postRingFull = mv::count(mv::kPostRingFull) - f0;
        out.postHeld = mv::count(mv::kPostHeld) - h0;
        postOn = false;
        mv::set_post_chain(false);
        int magnified = 0;
        double edge[2];
        frames(2, false);
        measure(out.focusWrong, magnified, edge);  // (the masks still right beside the post load)
    }
    if (mc.churn) {
        // The game lets its mask texture go (the GPU idle, as a game must before) and makes another at the same index:
        // our tables' reference keeps the old one alive for the frames that may still read it.
        r.wait();
        ID3D12Resource* old = maskRoom.Get();
        old->AddRef();
        maskRoom.Reset();
        const ULONG others = old->Release();  // (the references left: ours, when held)
        out.held = others > 0;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &maskDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&maskRoom));
        views(heapNow);
        frames(12, false);  // (in flight, the new texture resolved again)
        // ... then the lists move to a heap made now: its table slots written at its creation.
        ComPtr<ID3D12DescriptorHeap> later;
        r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&later));
        views(later.Get());
        heapNow = later.Get();
        frames(12, false);
        int magnified = 0;
        double edge[2];
        measure(out.churnWrong, magnified, edge);
        heapNow = big.Get();  // (the later heap released at the run's end, the GPU idle)
    }
    r.wait();
    cb->Unmap(0, nullptr);
    out.refused = mv::screen_mask_counts().producerRefused - refused0;
    out.removed = r.device->GetDeviceRemovedReason() != S_OK;
    char when[64];
    std::snprintf(when, sizeof(when), "screen masks %s%s%s%s%s%s%s%s", mc.on ? "on" : "off", mc.stereo ? " stereo" : "",
                  mc.churn ? " churn" : "", mc.halfRes ? " half" : "", mc.hizFirst ? " hiz first" : "",
                  mc.decoy ? " decoy" : "", mc.normals ? " normals" : "",
                  mc.producerStops ? (mc.masksBlock ? " split stop old" : " split stop") : "");
    out.errors = errors(when);
    mv::set_screen_masks(false);
    mv::set_tail_wanted(0);
    if (mc.split) mv::set_focus_cull(0, 0);
    mv::set_mask_writers(false);
    if (mc.focusTextures) {
        mv::set_focus_textures(false);
        mv::focus_textures_scale_off(false);
        mv::focus_textures_settle_ms(500);
        mv::Geometry g0;
        g0.box = 0.25;
        mv::frame_from(g0, 4.0, 0);  // (the set let go)
    }
    return out;
}

// ---- focus screen masks: a compute mask producer's dispatches named (WARP, real hooks, the debug layer) ----
// A screen-space AO pass in compute (dxil_rewrite_test's, nothing of any game's layout) dispatched once per eye into a
// half-resolution mask (not a room), reading an atlas-size depth that is a room and was bound as the depth target,
// through a root CBV and a table (t0, u0); a blur after it on the same list. Asserted on the lines the core logs: the
// producer's (its threads, groups, dispatch index, list, root CBV address, u0 not a room and stored, t0 the depth room
// sampled), the one after it, its constant-buffer row 8 read back (rcpSize), and two dispatches a frame. Control: the
// same frames with the masks off: no line.
void ao_dispatch_checks(Run& r, const std::function<int(const char*)>& errors) {
    constexpr char kAoCs[] = R"(
cbuffer Data : register(b0) {
    float4x4 projection; float4x4 inverseProjection; float2 rcpSize; float radius; float pad0;
    float2 dispatchOffset; float2 pad1;
};
Texture2D<float> depth : register(t0);
SamplerState s : register(s0);
RWTexture2D<float> ao : register(u0);
float3 position_at(float2 uv, float z) {
    const float4 p = mul(inverseProjection, float4(uv.x * 2 - 1, -(uv.y * 2 - 1), z, 1));
    return p.xyz / p.w;
}
[numthreads(16, 16, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 px = uint2(float2(id.xy) + dispatchOffset);
    const float2 uv = (float2(px * 2) + 0.5) * rcpSize;
    const float z = depth.SampleLevel(s, uv, 0);
    const float3 c = position_at(uv, z);
    float occ = 0;
    for (int i = 0; i < 4; ++i) {
        const float2 o = float2(i & 1 ? radius : -radius, i & 2 ? radius : -radius) * rcpSize;
        const float3 q = position_at(uv + o, depth.SampleLevel(s, uv + o, 0));
        occ += saturate(dot(normalize(q - c), float3(0, 0, -1)));
    }
    ao[px] = 1 - occ * 0.25;
})";
    constexpr char kBlurCs[] = R"(
Texture2D<float> src : register(t0);
RWTexture2D<float> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    dst[id.xy] = (src[id.xy] + src[id.xy + uint2(1, 0)]) * 0.5;
})";
    std::string err;
    const std::vector<std::wstring> csArgs{L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"};
    const auto aoCs = dxil::compile_hlsl(kAoCs, csArgs, &err), blurCs = dxil::compile_hlsl(kBlurCs, csArgs, &err);
    if (aoCs.empty() || blurCs.empty()) {
        std::printf("d3d12 multiview gate screen masks ao dispatch: shaders not compiled (%s) -> CHECK\n", err.c_str());
        check(false, "screen masks ao dispatch: the test's shaders compile");
        return;
    }
    D3D12_STATIC_SAMPLER_DESC point{};
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    point.MaxLOD = D3D12_FLOAT32_MAX;
    const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                              {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
    D3D12_ROOT_PARAMETER p[2] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor = {0, 0};
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable = {2, ranges};
    const auto blob = serialize({2, p, 1, &point, D3D12_ROOT_SIGNATURE_FLAG_NONE});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root));
    // Depth (atlas size: a room), bound as the depth target; the mask at half resolution (never a room); constants.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC dd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R32_TYPELESS,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    D3D12_CLEAR_VALUE dc{};
    dc.Format = DXGI_FORMAT_D32_FLOAT;
    dc.DepthStencil.Depth = 1;
    ComPtr<ID3D12Resource> depthTex, mask, blurred, cb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                      IID_PPV_ARGS(&depthTex));
    D3D12_RESOURCE_DESC md = dd;
    md.Width = kAtlasW / 2;
    md.Height = kEye / 2;
    md.Format = DXGI_FORMAT_R32_FLOAT;
    md.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&mask));
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                      IID_PPV_ARGS(&blurred));
    const D3D12_RESOURCE_DESC bd{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, 512, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&cb));
    const float rcp[2] = {1.0f / kAtlasW, 1.0f / kEye};
    {
        float* c = nullptr;
        cb->Map(0, nullptr, reinterpret_cast<void**>(&c));
        for (int e = 0; e < 2; ++e) {  // per eye: the inverse projection identity, rcpSize, the eye's dispatch offset
            float* q = c + e * 64;
            std::memset(q, 0, 256);
            for (int i = 0; i < 4; ++i) q[(4 + i) * 4 + i] = 1;
            q[32] = rcp[0], q[33] = rcp[1], q[34] = 1, q[35] = 0;
            q[36] = static_cast<float>(e * kEye / 2), q[37] = 0;
        }
        cb->Unmap(0, nullptr);
    }
    ComPtr<ID3D12DescriptorHeap> heap, dsvs;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
    const D3D12_DESCRIPTOR_HEAP_DESC dsd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    r.device->CreateDescriptorHeap(&dsd, IID_PPV_ARGS(&dsvs));
    const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpuAt = [&](UINT i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T{i} * inc;
        return h;
    };
    auto gpuAt = [&](UINT i) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64{i} * inc;
        return h;
    };
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    r.device->CreateDepthStencilView(depthTex.Get(), &dv, dsv);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    r.device->CreateShaderResourceView(depthTex.Get(), &sv, cpuAt(0));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    r.device->CreateUnorderedAccessView(mask.Get(), nullptr, &uv, cpuAt(1));
    r.device->CreateShaderResourceView(mask.Get(), &sv, cpuAt(2));  // (the blur: the mask in, ours out)
    r.device->CreateUnorderedAccessView(blurred.Get(), nullptr, &uv, cpuAt(3));
    mv::Geometry g;
    g.box = 0.25;
    struct AoRun {
        std::vector<std::string> lines;
        int errors = 0;
    };
    auto run = [&](bool on) {
        AoRun out;
        mv::set_post_chain(false);
        mv::set_stages(mv::kStagePost | mv::kStagePerEye, false);
        mv::set_screen_masks(on);
        mv::screen_mask_ao_lines();  // (an earlier run's let go)
        // The pipelines made with the masks on (their compute shaders recognised on the worker from then on).
        auto make = [&](const std::vector<uint8_t>& code) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = root.Get();
            d.CS = {code.data(), code.size()};
            ComPtr<ID3D12PipelineState> pso;
            r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));
            return pso;
        };
        const ComPtr<ID3D12PipelineState> aoPso = make(aoCs), blurPso = make(blurCs);
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        bool values = false;
        for (int f = 0; f < 400 && std::chrono::steady_clock::now() < by; ++f) {
            mv::frame_from(g, 4.0, 0);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            ID3D12GraphicsCommandList* l = r.list.Get();
            ID3D12DescriptorHeap* hs[] = {heap.Get()};
            l->SetDescriptorHeaps(1, hs);
            l->OMSetRenderTargets(0, nullptr, FALSE, &dsv);  // (the depth target: the room the AO's depth is)
            l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {depthTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &b);
            l->SetComputeRootSignature(root.Get());
            l->SetPipelineState(aoPso.Get());
            l->SetComputeRootDescriptorTable(1, gpuAt(0));
            for (int e = 0; e < 2; ++e) {  // (one per eye: its half of the mask)
                l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + 256 * e);
                l->Dispatch(kEye / 2 / 16, kEye / 2 / 16, 1);
            }
            D3D12_RESOURCE_BARRIER m{};
            m.Transition = {mask.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            l->ResourceBarrier(1, &m);
            l->SetPipelineState(blurPso.Get());
            l->SetComputeRootDescriptorTable(1, gpuAt(2));
            l->Dispatch(kAtlasW / 2 / 8, kEye / 2 / 8, 1);
            std::swap(m.Transition.StateBefore, m.Transition.StateAfter);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            const D3D12_RESOURCE_BARRIER back[2] = {m, b};
            l->ResourceBarrier(2, back);
            l->Close();
            ID3D12CommandList* ls[] = {l};
            r.queue->ExecuteCommandLists(1, ls);
            r.wait();
            for (std::string& x : mv::screen_mask_ao_lines()) {
                values = values || x.find("ao cb values") != std::string::npos;
                out.lines.push_back(std::move(x));
            }
            if (!on && f >= 12) break;
            // (a second over: the per-frame line; the values read back)
            if (on && values && f > 12 && std::any_of(out.lines.begin(), out.lines.end(), [](const std::string& x) {
                    return x.find("per frame") != std::string::npos;
                }))
                break;
            if (on) std::this_thread::sleep_for(std::chrono::milliseconds(values ? 50 : 10));
        }
        out.errors = errors(on ? "screen masks ao dispatch on" : "screen masks ao dispatch off");
        mv::set_screen_masks(false);
        return out;
    };
    const AoRun on = run(true), off = run(false);
    auto find = [](const std::vector<std::string>& lines, const char* what) -> std::string {
        for (const std::string& x : lines)
            if (x.find(what) != std::string::npos) return x;
        return {};
    };
    auto has = [](const std::string& x, const std::string& what) { return x.find(what) != std::string::npos; };
    char cbText[64];
    std::snprintf(cbText, sizeof(cbText), "root CBV b0 space0 va 0x%llx",
                  static_cast<unsigned long long>(cb->GetGPUVirtualAddress()));
    const std::string producer = find(on.lines, "ao dispatch: producer"), after = find(on.lines, "1 after producer"),
                      values = find(on.lines, "ao cb values"), perFrame = find(on.lines, "per frame");
    const bool producerOk =
        has(producer, "16x16x1 threads") && has(producer, "groups 2x2x1 (32x32 threads)") &&
        has(producer, "dispatch #1 of a direct list") && has(producer, cbText) && has(producer, "u0 space0: ") &&
        has(producer, "(not a room) [stored at the thread's pixel]") &&
        has(producer, "the depth room last bound as a depth target) [sampled at the thread's UV]") &&
        has(producer, "cb values copied");
    const bool afterOk =
        has(after, "8x8x1 threads") && has(after, "dispatch #3 of a direct list") && has(after, "groups 8x4x1");
    float r8[4] = {-1, -1, -1, -1};
    const size_t at = values.find(" r8 = (");
    if (at != std::string::npos) sscanf_s(values.c_str() + at, " r8 = (%f, %f, %f, %f", &r8[0], &r8[1], &r8[2], &r8[3]);
    const bool valuesOk = r8[0] == rcp[0] && r8[1] == rcp[1] && r8[2] == 1.0f && !has(values, " r12 ") &&
                          !has(values, " r13 ");  // (rows 12, 13 past what it reads: never copied)
    const bool perFrameOk = has(perFrame, ": 2 to 2 a frame");
    const bool pass = producerOk && afterOk && valuesOk && perFrameOk && on.errors == 0;
    std::printf(
        "d3d12 multiview gate screen masks ao dispatch: lines=%zu producer=%d after=%d r8=%g,%g,%g (rcpSize %g,%g, "
        "radius 1) per_frame=%d debug_errors=%d -> %s\n",
        on.lines.size(), producerOk, afterOk, r8[0], r8[1], r8[2], rcp[0], rcp[1], perFrameOk, on.errors,
        pass ? "PASS" : "CHECK (see the lines below)");
    if (!pass)
        for (const std::string& x : on.lines) std::printf("  %s\n", x.c_str());
    else
        for (const std::string* x : {&producer, &after, &values, &perFrame}) std::printf("  line: %s\n", x->c_str());
    std::printf(
        "d3d12 multiview gate screen masks ao dispatch control: the masks off, lines=%zu debug_errors=%d -> %s\n",
        off.lines.size(), off.errors, off.lines.empty() ? "FAIL as it must" : "CHECK (lines with the masks off)");
    check(
        pass && off.lines.empty() && off.errors == 0,
        "screen masks: a compute mask producer's dispatch named with its threads, groups, list, root CBV, UAV (not a "
        "room, stored) and depth room (sampled); the dispatch after it; its rows read back; two a frame; nothing with "
        "the masks off");
}

void screen_mask_checks(Run& r, const std::function<int(const char*)>& errors) {
    const int changedStart = log_count("screen masks: mask texture changed");  // (the log holds earlier runs too)
    MaskCase c;
    c.on = false;
    const MaskRun off = screen_mask_run(r, errors, c);
    c.on = true;
    c.p6 = true;
    const MaskRun on = screen_mask_run(r, errors, c);
    c.p6 = false;
    const int changed0 = log_count("screen masks: mask texture changed") - changedStart;  // (one texture: none)
    MaskCase st;
    st.stereo = st.linear = st.inFlight = st.churn = true;
    const MaskRun ace = screen_mask_run(r, errors, st);
    const int changed1 = log_count("screen masks: mask texture changed") - changedStart;  // (made again: named)
    const bool changedOk = changed1 > changed0;
    std::printf("d3d12 multiview gate screen masks texture changed: the mask made again at its index, lines=%d -> %s\n",
                changed1 - changed0, changedOk ? "PASS" : "CHECK");
    if (changedOk) std::printf("     log: %s\n", log_last("screen masks: mask texture changed").c_str());
    std::printf(
        "d3d12 multiview gate screen masks texture changed control: one texture at the index throughout, lines=%d -> "
        "%s\n",
        changed0, changed0 == 0 ? "FAIL as it must" : "CHECK (named without a change)");
    check(changedOk && changed0 == 0,
          "screen masks: the texture behind a mask index named again when it changes, never while it stays");
    MaskCase nr;
    nr.nonRoomDepth = true;
    const MaskRun nonRoom = screen_mask_run(r, errors, nr);
    MaskCase at;  // ACE's tail: its heap near the device's limit leaves 576; the post load in flight beside the masks
    at.tail = 576;
    at.inFlight = true;
    at.postPasses = 40;
    const MaskRun aceTail = screen_mask_run(r, errors, at);
    MaskCase tight = at;  // the control: a tail of 128, no room for our tables beside post's share
    tight.tail = 128;
    const MaskRun smallTail = screen_mask_run(r, errors, tight);
    // Focus textures (density 6: 96 a view, the eye 64): the mask's focus views drawn into its room's focus texture (and
    // a half-resolution mask's into ours, one slice of their size), the materials' reads at SV_Position / k scaled to
    // the store by rows 3.w, 5.w. Control: the scale left at 1 (the atlas's size taken for the store's).
    MaskCase ftc;
    ftc.focusTextures = true;
    ftc.density = 6.0;
    const MaskRun ftOn = screen_mask_run(r, errors, ftc);
    MaskCase ftHalfCase = ftc;
    ftHalfCase.halfRes = true;
    const MaskRun ftHalf = screen_mask_run(r, errors, ftHalfCase);
    MaskCase ftScaleCase = ftc;
    ftScaleCase.scaleOff = true;
    const MaskRun ftScale = screen_mask_run(r, errors, ftScaleCase);
    {
        const double analytic6 = kMaskEdgePx / kEye, half6 = 0.5 / 6.0 / kEye;
        auto ftGood = [&](const MaskRun& m) {
            return m.focusWrong == 0 && m.eyesWrong == 0 && m.errors == 0 && !m.removed && m.pixels == 2u * 96 * 96 &&
                   (&m != &ftHalf || (m.hizWrong == 0 && m.hizPixels == 2u * 96 * 96)) &&
                   std::fabs(m.edge[0] - analytic6) <= half6 && std::fabs(m.edge[1] - analytic6) <= half6 &&
                   m.counts.producerDraws > 0 && m.counts.resolvedBits != 0;
        };
        for (const auto& [name, m] : {std::pair<const char*, const MaskRun*>{"room mask", &ftOn},
                                      std::pair<const char*, const MaskRun*>{"half resolution", &ftHalf}}) {
            std::printf(
                "d3d12 multiview gate focus-textures masks %s: producer_draws=%llu resolved_slots=%016llx "
                "focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f (analytic %.5f, a focus pixel %.5f) "
                "hiz_wrong=%d of %u errors=%d -> %s\n",
                name, static_cast<unsigned long long>(m->counts.producerDraws),
                static_cast<unsigned long long>(m->counts.resolvedBits), m->focusWrong, m->pixels, m->eyesWrong,
                m->edge[0], m->edge[1], analytic6, 2 * half6, m->hizWrong, m->hizPixels, m->errors,
                ftGood(*m) ? "PASS" : "CHECK (see the numbers)");
            const std::string what = std::string("focus textures: screen masks (") + name +
                                     "): the mask's focus views at the focus views' own size, read through the "
                                     "table at the store's UV; the eyes untouched";
            check(ftGood(*m), what.c_str());
        }
        std::printf(
            "d3d12 multiview gate focus-textures masks control: the store scale left at 1, focus_wrong=%d of %u "
            "edge_world=%.5f,%.5f -> %s\n",
            ftScale.focusWrong, ftScale.pixels, ftScale.edge[0], ftScale.edge[1],
            ftScale.focusWrong > 0 ? "FAIL as it must" : "CHECK (the scale changed nothing)");
        check(ftScale.focusWrong > 0, "focus textures: screen masks control, the atlas's size taken for the store's");
    }
    const double analytic = kMaskEdgePx / kEye, halfFocusPx = 0.5 / 4.0 / kEye;  // (density 4)
    auto good = [&](const MaskRun& m) {
        return m.focusWrong == 0 && m.eyesWrong == 0 && m.errors == 0 && !m.removed &&
               std::fabs(m.edge[0] - analytic) <= halfFocusPx && std::fabs(m.edge[1] - analytic) <= halfFocusPx &&
               m.counts.producerDraws > 0 && m.counts.copies > 0 && m.counts.resolvedBits != 0;
    };
    const bool pass = good(on);
    std::printf(
        "d3d12 multiview gate screen masks: producer_draws=%llu copies=%llu reads=%llu resolved_slots=%016llx "
        "focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f (analytic %.5f, a focus pixel %.5f) debug_errors=%d "
        "-> %s\n",
        static_cast<unsigned long long>(on.counts.producerDraws), static_cast<unsigned long long>(on.counts.copies),
        static_cast<unsigned long long>(on.counts.reads), static_cast<unsigned long long>(on.counts.resolvedBits),
        on.focusWrong, on.pixels, on.eyesWrong, on.edge[0], on.edge[1], analytic, 2 * halfFocusPx, on.errors,
        pass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks control: masks off (the paths of 817bda78), focus_wrong=%d of %u "
        "magnified_wrong=%d edge_world=%.5f,%.5f eyes_wrong=%d -> %s\n",
        off.focusWrong, off.pixels, off.magnifiedWrong, off.edge[0], off.edge[1], off.eyesWrong,
        off.focusWrong > 0 ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
    check(pass,
          "screen masks: the focus views' mask edge at its analytic world position to the focus pixel, both "
          "eyes, from our producer twin's slice 1 through the index's table slot; the eyes untouched");
    check(off.focusWrong > 0 && off.magnifiedWrong == 0 && off.eyesWrong == 0 && off.errors == 0,
          "screen masks: control, the masks off magnify the eye's mask in the focus views (the edge off)");
    std::printf(
        "d3d12 multiview gate screen masks other index control: the material's index changed to another (a second "
        "pass, "
        "a mirror), focus_wrong=%d (the eye mask, as off: %d) -> %s\n",
        on.otherIndexWrong, off.focusWrong,
        on.otherIndexWrong == off.focusWrong ? "FAIL as it must" : "CHECK (another index read our slice)");
    check(on.otherIndexWrong == off.focusWrong,
          "screen masks: a draw whose index differs from the value resolved reads the eye mask (the guard per draw)");
    // The GPU profile's P6 (mv12_gpu_profile_mask_phase): the masks off as a refused producer leaves them (the eye
    // mask magnified, as the masks off at the session), not counted as refused; back in P0 the masks right again.
    const bool p6Pass = on.p6Magnified == 0 && on.p6Wrong == off.focusWrong && on.p6Refused == 0 &&
                        on.p6BackWrong == 0 && on.errors == 0;
    std::printf(
        "d3d12 multiview gate screen masks profile P6: focus_wrong=%d (masks off: %d) magnified_wrong=%d refused=%llu; "
        "back in P0 focus_wrong=%d -> %s\n",
        on.p6Wrong, off.focusWrong, on.p6Magnified, static_cast<unsigned long long>(on.p6Refused), on.p6BackWrong,
        p6Pass ? "PASS" : "CHECK (P6 not as the masks off, counted as refused, or P0 not right after it)");
    std::printf(
        "d3d12 multiview gate screen masks profile P6 control: P0's focus views against the eye mask magnified, "
        "magnified_wrong=%d -> %s\n",
        on.magnifiedWrong, on.magnifiedWrong > 0 ? "FAIL as it must" : "CHECK (P0 can't be told from P6)");
    check(p6Pass, "screen masks: the GPU profile's P6 turns the masks off as a refused producer would, P0 after it");
    check(on.magnifiedWrong > 0, "screen masks: control, P0's focus views aren't the eye mask magnified");
    // ACE's path: a stereo material doubled by its twin (focus_pass), a bilinear sampler, frames in flight; then the
    // mask texture let go and made again at the same index, and the lists moved to a heap made later.
    const bool acePass = good(ace) && ace.held && ace.churnWrong == 0;
    std::printf(
        "d3d12 multiview gate screen masks stereo in flight: focus_wrong=%d of %u (bilinear) edge_world=%.5f,%.5f "
        "eyes_wrong=%d; mask texture let go: still held by us=%d; after it was made again and a later heap: "
        "focus_wrong=%d; device_removed=%d debug_errors=%d -> %s\n",
        ace.focusWrong, ace.pixels, ace.edge[0], ace.edge[1], ace.eyesWrong, ace.held ? 1 : 0, ace.churnWrong,
        ace.removed ? 1 : 0, ace.errors, acePass ? "PASS" : "CHECK (see the FAIL lines)");
    check(acePass,
          "screen masks: the stereo material (focus_pass, a bilinear read) right with frames in flight; a mask "
          "texture let go stays held while a table may name it; a texture made again and a heap made later "
          "come right again; no debug error, no device removal");
    // A producer whose depth isn't a room texture: its redraw refused, the focus views the eye mask magnified.
    const bool nrPass = nonRoom.refused > 0 && nonRoom.magnifiedWrong == 0 && nonRoom.errors == 0 && !nonRoom.removed &&
                        nonRoom.counts.resolvedBits == 0;
    std::printf(
        "d3d12 multiview gate screen masks producer refused: its depth not a room, refused=%llu resolved_slots=%016llx "
        "magnified_wrong=%d debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(nonRoom.refused), static_cast<unsigned long long>(nonRoom.counts.resolvedBits),
        nonRoom.magnifiedWrong, nonRoom.errors, nrPass ? "PASS" : "CHECK (see the FAIL lines)");
    check(nrPass,
          "screen masks: a producer reading a non-room texture at the eye-atlas UV is refused; the focus views "
          "keep the eye mask, no slot resolved");
    // ACE's shadow mask: drawn at half resolution (never a room), the hi-Z read through the same register by another
    // pipeline in turn. Its focus views from our texture at full focus density; the hi-Z reader untouched.
    MaskCase half;
    half.halfRes = true;
    half.p6 = true;
    const MaskRun halfOn = screen_mask_run(r, errors, half);
    half.on = false;
    half.p6 = false;
    const MaskRun halfOff = screen_mask_run(r, errors, half);
    const bool halfPass = good(halfOn) && halfOn.hizWrong == 0 && halfOn.hizPixels > 0;
    std::printf(
        "d3d12 multiview gate screen masks half resolution: mask %ux%u (not a room), producer_draws=%llu "
        "resolved_slots=%016llx focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f (analytic %.5f, a focus "
        "pixel %.5f) hiz_reader_wrong=%d of %u debug_errors=%d -> %s\n",
        kAtlasW / 2, kEye / 2, static_cast<unsigned long long>(halfOn.counts.producerDraws),
        static_cast<unsigned long long>(halfOn.counts.resolvedBits), halfOn.focusWrong, halfOn.pixels, halfOn.eyesWrong,
        halfOn.edge[0], halfOn.edge[1], analytic, 2 * halfFocusPx, halfOn.hizWrong, halfOn.hizPixels, halfOn.errors,
        halfPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks half resolution control: masks off, focus_wrong=%d of %u "
        "edge_world=%.5f,%.5f eyes_wrong=%d -> %s\n",
        halfOff.focusWrong, halfOff.pixels, halfOff.edge[0], halfOff.edge[1], halfOff.eyesWrong,
        halfOff.focusWrong > 0 ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
    check(halfPass,
          "screen masks: a half-resolution mask (not a room): its focus views drawn into our texture at focus "
          "resolution, the edge at its analytic world position in both eyes; another pipeline reading the hi-Z "
          "through the same register keeps the game's texture");
    check(halfOff.focusWrong > 0 && halfOff.eyesWrong == 0 && halfOff.errors == 0,
          "screen masks: control, the half-resolution mask off magnifies the eye's mask in the focus views");
    // ... and P6 on the half-resolution mask (our texture's producer not drawn): its focus views as the masks off.
    const bool halfP6 = halfOn.p6Wrong == halfOff.focusWrong && halfOn.p6Refused == 0 && halfOn.p6BackWrong == 0;
    std::printf(
        "d3d12 multiview gate screen masks half resolution profile P6: focus_wrong=%d (masks off: %d) "
        "magnified_wrong=%d refused=%llu; back in P0 focus_wrong=%d -> %s\n",
        halfOn.p6Wrong, halfOff.focusWrong, halfOn.p6Magnified, static_cast<unsigned long long>(halfOn.p6Refused),
        halfOn.p6BackWrong, halfP6 ? "PASS" : "CHECK (P6 not as the masks off, or P0 not right after it)");
    check(halfP6, "screen masks: P6 on a mask that isn't a room as the masks off, P0 right after it");
    // The hi-Z reader always first, one root signature for both: each buffer's index is copied, so the materials'
    // value is read back too (the copy taken once per list and root signature never read it).
    MaskCase first;
    first.halfRes = first.hizFirst = true;
    const MaskRun hizFirst = screen_mask_run(r, errors, first);
    const bool firstPass = good(hizFirst) && hizFirst.hizWrong == 0;
    std::printf(
        "d3d12 multiview gate screen masks hi-Z first: one root signature, the hi-Z reader before the materials every "
        "frame, resolved_slots=%016llx focus_wrong=%d of %u hiz_reader_wrong=%d copies=%llu debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(hizFirst.counts.resolvedBits), hizFirst.focusWrong, hizFirst.pixels,
        hizFirst.hizWrong, static_cast<unsigned long long>(hizFirst.counts.copies), hizFirst.errors,
        firstPass ? "PASS" : "CHECK (see the FAIL lines)");
    check(firstPass,
          "screen masks: the materials' index is read back though another pipeline reading the same register "
          "through the same root signature draws first in every list");
    // ACE's producer also reads normals that aren't a room: they're read at the eye's resolution, the depth (a room)
    // from slice 1; the mask at half resolution (a texture of ours) and at the atlas's (a room, its slice 1).
    for (const bool halfRes : {true, false}) {
        MaskCase nc;
        nc.normals = true;
        nc.halfRes = halfRes;
        const MaskRun nm = screen_mask_run(r, errors, nc);
        const bool nPass = good(nm) && nm.refused == 0;
        std::printf(
            "d3d12 multiview gate screen masks normals not a room (%s mask): refused=%llu resolved_slots=%016llx "
            "focus_wrong=%d of %u eyes_wrong=%d edge_world=%.5f,%.5f debug_errors=%d -> %s\n",
            halfRes ? "half-resolution" : "room", static_cast<unsigned long long>(nm.refused),
            static_cast<unsigned long long>(nm.counts.resolvedBits), nm.focusWrong, nm.pixels, nm.eyesWrong, nm.edge[0],
            nm.edge[1], nm.errors, nPass ? "PASS" : "CHECK (see the FAIL lines)");
        check(nPass, halfRes ? "screen masks: a producer reading a non-room input at the eye-atlas UV draws the "
                               "half-resolution mask's focus views (that input at the eye's resolution)"
                             : "screen masks: a producer reading a non-room input at the eye-atlas UV draws the room "
                               "mask's slice 1 (that input at the eye's resolution)");
    }
    // A pass of the producer's shape into another plain target with a depth bound: never named by a reader, so never
    // drawn for, refused or able to suspend the real mask.
    MaskCase dec;
    dec.halfRes = dec.decoy = true;
    const MaskRun decoy = screen_mask_run(r, errors, dec);
    const bool decoyPass = good(decoy) && decoy.refused == 0;
    std::printf(
        "d3d12 multiview gate screen masks decoy: a producer-shaped pass into an unread target with a depth bound, "
        "refused=%llu resolved_slots=%016llx focus_wrong=%d of %u debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(decoy.refused), static_cast<unsigned long long>(decoy.counts.resolvedBits),
        decoy.focusWrong, decoy.pixels, decoy.errors, decoyPass ? "PASS" : "CHECK (see the FAIL lines)");
    check(decoyPass,
          "screen masks: a producer-shaped pass into a target no reader names is left alone; the real mask still "
          "resolves");
    // ACE's rain race: focus culling's split (the material drawn by its focus-flag twin), then the producer no longer
    // drawn: no slot resolved. The split draw's focus views read the eye masks (identity reads, the eye mask
    // magnified) with no blocker, the focus views still shown. Control: the old way, such a draw a blocker.
    MaskCase sp;
    sp.stereo = true;
    sp.split = 2;
    sp.producerStops = true;
    sp.writers = true;
    const int clears0 = log_count_here("by a render target clear"), draws0 = log_count_here("by a draw into it");
    const MaskRun stop = screen_mask_run(r, errors, sp);
    const int clearLines = log_count_here("by a render target clear") - clears0,
              drawLines = log_count_here("by a draw into it") - draws0;
    sp.writers = false;
    sp.masksBlock = true;
    const int clearsOld0 = log_count_here("by a render target clear");
    const int mixedBefore = log_count_here("in a doubling list drawn by the game's pipeline"),
              mixedMaskBefore =
                  log_count_here("drawn by the game's pipeline (a split draw without its focus constants");
    const MaskRun stopOld = screen_mask_run(r, errors, sp);
    // The blocker's reason said in its run (a budget per reason, not per session), and the split's per-second line
    // naming its causes. Control: those lines read with the old label, every draw left to the eyes "no flag twin":
    // a line whose draws were left for the mask table (the old label misnames them).
    const int mixedMask =
        log_count_here("drawn by the game's pipeline (a split draw without its focus constants") - mixedMaskBefore;
    const std::string splitLine = log_last("focus cull split on: last second");
    const bool labels = splitLine.find("focus-flag twin not ready") != std::string::npos &&
                        splitLine.find("no slot resolved") != std::string::npos &&
                        splitLine.find("(no flag twin)") == std::string::npos;
    const int maskLeftLines = log_count_here("focus cull split on: last second") -
                              log_count_here("left to the eyes (0 focus-flag twin not ready, 0 no mask table bound)");
    const bool causePass = mixedMask > 0 && labels;
    std::printf(
        "d3d12 multiview gate blocker reasons: the mask table reason said %d time(s) in its run (mixed lines of "
        "every reason before it on this thread: %d); the split line by cause=%d -> %s\n",
        mixedMask, mixedBefore, labels ? 1 : 0, causePass ? "PASS" : "CHECK (a reason hidden, or the old label)");
    std::printf("     log: %s\n", splitLine.c_str());
    std::printf(
        "d3d12 multiview gate blocker reasons control: the old label (\"no flag twin\") on %d split line(s) whose "
        "draws were left to the eyes for a cause -> %s\n",
        maskLeftLines, maskLeftLines > 0 ? "FAIL as it must (misnamed)" : "CHECK (no draw left: can't tell)");
    check(causePass,
          "doubling: each blocker reason said within its own budget; the split line names its causes (flag twin, "
          "mask table, with the eye masks by why)");
    // ace_multiview_mask_writers: the resolved mask's other writer (the frame's clear before its producer) named, the
    // producer's own draws never; the slot's loss said with why. Control: the key off, no writer named.
    const int clearsOld = log_count_here("by a render target clear") - clearsOld0;
    const int lostLines = log_count_here("no longer resolved at frame");
    const bool writersPass = clearLines > 0 && drawLines == 0 && lostLines > 0;
    std::printf(
        "d3d12 multiview gate screen masks writers: a render target clear named %d line(s), the producer's draws %d; "
        "slot lost lines %d -> %s\n",
        clearLines, drawLines, lostLines, writersPass ? "PASS" : "CHECK (see the counts)");
    std::printf("     log: %s\n     log: %s\n", log_last("screen masks: writer: slot").c_str(),
                log_last("no longer resolved at frame").c_str());
    std::printf("d3d12 multiview gate screen masks writers control: the key off, lines=%d -> %s\n", clearsOld,
                clearsOld == 0 ? "FAIL as it must (no writer named)" : "CHECK (named with the key off)");
    check(writersPass && clearsOld == 0,
          "screen masks: a resolved mask's writer other than its producer named (the key on only), its producer "
          "never; a slot that stops being resolved said with why");
    const bool stopPass = good(stop) && stop.stopBits == 0 && stop.stopMagnified == 0 && stop.stopBlockers == 0 &&
                          stop.stopEyeMasks > 0 && stop.splitDraws > 0 && stop.stopReady;
    std::printf(
        "d3d12 multiview gate screen masks split no slot: resolved before=%016llx focus_wrong=%d; producer stopped: "
        "resolved=%016llx split_draws=%llu with_eye_masks=%llu blockers=%llu magnified_wrong=%d of %u shown=%d "
        "debug_errors=%d -> %s\n",
        static_cast<unsigned long long>(stop.counts.resolvedBits), stop.focusWrong,
        static_cast<unsigned long long>(stop.stopBits), static_cast<unsigned long long>(stop.splitDraws),
        static_cast<unsigned long long>(stop.stopEyeMasks), static_cast<unsigned long long>(stop.stopBlockers),
        stop.stopMagnified, stop.pixels, stop.stopReady ? 1 : 0, stop.errors,
        stopPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf(
        "d3d12 multiview gate screen masks split no slot control: such a draw a blocker (the old way), blockers=%llu "
        "magnified_wrong=%d shown=%d -> %s\n",
        static_cast<unsigned long long>(stopOld.stopBlockers), stopOld.stopMagnified, stopOld.stopReady ? 1 : 0,
        stopOld.stopBlockers > 0 && stopOld.stopMagnified > 0 ? "FAIL as it must" : "CHECK (the old way drew them)");
    std::printf("     log: %s\n", log_last("with no mask slot of ours to read here").c_str());
    check(stopPass,
          "screen masks: a split draw with no mask slot resolved draws its focus views reading the eye masks, no "
          "blocker, the focus views kept");
    if (stopOld.errors) std::printf("     note: the old way's run had %d debug error(s) (above)\n", stopOld.errors);
    check(stopOld.stopBlockers > 0 && stopOld.stopMagnified > 0,
          "screen masks: control, the old blocker leaves the focus views out");
    const uint64_t wantPost = static_cast<uint64_t>(at.postPasses) * aceTail.postFrames;
    // (this fixture has no final pass, so its image source is held whatever the tail: the hold for want of tail slots
    // is what ring_full counts, the reason the log names in the control)
    const bool tailPass = aceTail.tables && aceTail.postDoubled >= wantPost && aceTail.postRingFull == 0 &&
                          aceTail.focusWrong == 0 && aceTail.errors == 0 && aceTail.counts.resolvedBits != 0;
    std::printf(
        "d3d12 multiview gate screen masks ace tail: tail=576 tables=%d post_doubled=%llu of %llu ring_full=%llu "
        "held_no_final_pass=%llu focus_wrong=%d debug_errors=%d -> %s\n",
        aceTail.tables ? 1 : 0, static_cast<unsigned long long>(aceTail.postDoubled),
        static_cast<unsigned long long>(wantPost), static_cast<unsigned long long>(aceTail.postRingFull),
        static_cast<unsigned long long>(aceTail.postHeld), aceTail.focusWrong, aceTail.errors,
        tailPass ? "PASS" : "CHECK (see the FAIL lines)");
    std::printf("d3d12 multiview gate screen masks ace tail control: tail=128, ring_full=%llu -> %s\n",
                static_cast<unsigned long long>(smallTail.postRingFull),
                smallTail.postRingFull > 0 ? "FAIL as it must (the load needs the tail's share)" : "CHECK");
    check(tailPass,
          "screen masks: with ACE's 576-slot tail our tables leave the post stage its share: 40 post passes a "
          "frame in flight all doubled, none left for want of tail slots, the masks right");
    check(smallTail.postRingFull > 0 && smallTail.errors == 0,
          "screen masks: control, a 128-slot tail can't carry the post load (so the share above is what carries it)");
}

bool service_checks() {
    // The debug layer on before any device (ours in early too: its objects share one set of tables), so every list
    // below is validated; the twins' cache a folder of this test's own, emptied first.
    ComPtr<ID3D12Debug> debugLayer;
    const bool layer = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugLayer)));
    if (layer) {
        debugLayer->EnableDebugLayer();
        // GPU-based validation too (as d3d12_debug=2 does in a run): our copies and views checked on the GPU.
        ComPtr<ID3D12Debug1> gbv;
        if (SUCCEEDED(debugLayer.As(&gbv))) gbv->SetEnableGPUBasedValidation(TRUE);
        std::printf("note GPU-based validation %s\n", gbv ? "on" : "not available");
    } else
        std::puts("note no D3D12 debug layer (Graphics Tools): the error checks below see nothing");
    const std::wstring cache = proc_temp(L"mv12-twin-cache");
    std::error_code ec;
    std::filesystem::remove_all(cache, ec);
    // The service's hooks first (as a mod's early does, before the game's device).
    mv::Options o;
    o.eyeW = kEye;
    o.eyeH = kEye;
    o.debugImage = true;
    o.census = true;  // (the table census's hooks go in at early only; switched off just below, on where checked)
    o.stages = mv::kStagePost;  // (F1b stage 1's hooks too; its passes switched on where checked: set_stages)
    o.cacheDir = cache;
    o.roomsExtra = true;  // (stage 1's checks below need the UAV and plain rooms; the default is off)
    const bool on = mv::early(o);
    check(on, "service: its hooks are on");
    if (!on) return false;
    mv::set_switches(true, true, false);
    mv::set_stages(0, true);
    mv::doubling_frames(1);  // (all or none: on after one clean frame here; a game's 30)
    // (the post chain's own checks below run with it on, as ace_multiview_post_chain=1; the chain-off final pass has its
    // own; the source shown at once: the hysteresis has its own checks)
    mv::set_post_chain(true);
    mv::set_source_hold(0);
    Run r;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
        FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&r.device)))) {
        check(false, "service: a WARP device");
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    r.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&r.queue));
    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.allocator));
    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.allocator.Get(), nullptr, IID_PPV_ARGS(&r.list));
    r.list->Close();
    r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence));
    ComPtr<ID3D12InfoQueue> iq;
    r.device.As(&iq);
    auto errors = [&](const char* when) {  // the debug layer's errors since the last call, printed
        int n = 0;
        if (!iq) return 0;
        for (UINT64 i = 0; i < iq->GetNumStoredMessages(); ++i) {
            SIZE_T len = 0;
            iq->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            iq->GetMessage(i, m, &len);
            if (m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::printf("     debug layer (%s): %s\n", when, m->pDescription);
                ++n;
            }
        }
        iq->ClearStoredMessages();
        return n;
    };

    // The game's root signature (its constants at b0) and its stereo pipeline.
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp.Constants = {0, 0, 4};
    const std::vector<uint8_t> rootBlob =
        serialize({1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
    ComPtr<ID3D12RootSignature> root;
    r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&root));
    check(root && mv::count(mv::kRootsAppended) >= 1, "service: the game's root signature made with our parameter");
    std::string err;
    const auto vs = dxil::compile_hlsl(kStereoVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    const auto ps = dxil::compile_hlsl(kPixel, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
    D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = {vs.data(), vs.size()};
    pd.PS = {ps.data(), ps.size()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pd.InputLayout = {layout, 1};
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    // Twins are made from the game's pipeline creations on (no frame yet: a game's launch), its shaders a cache miss.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (mv::count(mv::kTwinsMade) + mv::count(mv::kTwinsRefused) == 0 && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    uint64_t hits = 0, misses = 0;
    mv::twin_queue(hits, misses);
    check(pso && mv::count(mv::kTwinsMade) == 1 && hits == 0 && misses == 1,
          "service: the stereo pipeline's twin made before any frame (a cache miss: dxil_rewrite, validated)");
    // The game's first frame (no geometry yet: ignored, but counted).
    mv::frame(mv::Geometry{});

    // The game's eye-atlas colour and depth: the room slice, GetDesc still one.
    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                           0,
                           kAtlasW,
                           kEye,
                           1,
                           1,
                           DXGI_FORMAT_R32G32B32A32_FLOAT,
                           {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN,
                           D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> colour, depth, vb;
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                      IID_PPV_ARGS(&colour));
    td.Format = DXGI_FORMAT_D32_FLOAT;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    const D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D32_FLOAT, {1.0f, 0}};
    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                      IID_PPV_ARGS(&depth));
    check(colour && depth && mv::count(mv::kRoomTextures) == 2 && colour->GetDesc().DepthOrArraySize == 1 &&
              depth->GetDesc().DepthOrArraySize == 1,
          "service: the atlas colour and depth made with a room slice; their GetDesc answers one layer");
    {  // Our own textures (the compositor's outer copy: an atlas-size colour texture) never become room textures
        const D3D12_RESOURCE_DESC od = colour->GetDesc();
        const uint64_t rooms0 = mv::count(mv::kRoomTextures);
        ComPtr<ID3D12Resource> ours, game;
        {
            const mv::OwnScope own;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&ours));
        }
        const bool oursNot = ours && mv::count(mv::kRoomTextures) == rooms0;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&game));
        const bool gameRoom = game && mv::count(mv::kRoomTextures) == rooms0 + 1;
        std::printf("d3d12 multiview gate F1b own textures: ours_room=%d -> %s\n", oursNot ? 0 : 1,
                    oursNot ? "PASS" : "CHECK (our texture became a room)");
        std::printf("d3d12 multiview gate F1b own textures control: the same texture made by the game, room=%d -> %s\n",
                    gameRoom ? 1 : 0, gameRoom ? "FAIL as it must" : "CHECK (not a room)");
        check(oursNot && gameRoom, "service: a texture made in our own scope is never a room texture (the game's is)");
    }

    const float verts[8] = {-0.5f, -0.5f, -0.5f, 0.0f, 0.0f, -0.5f, 0.0f, 0.0f};
    const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                 0,
                                 sizeof(verts),
                                 1,
                                 1,
                                 1,
                                 DXGI_FORMAT_UNKNOWN,
                                 {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                 D3D12_RESOURCE_FLAG_NONE};
    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&vb));
    void* p = nullptr;
    vb->Map(0, nullptr, &p);
    std::memcpy(p, verts, sizeof(verts));
    vb->Unmap(0, nullptr);
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsvHeap));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart(),
                                      dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rv{};  // as a game makes them: Texture2D views
    rv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    r.device->CreateRenderTargetView(colour.Get(), &rv, rtv);
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = DXGI_FORMAT_D32_FLOAT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    r.device->CreateDepthStencilView(depth.Get(), &dv, dsv);

    check(mv::session(r.device.Get(), r.queue.Get()), "service: the session started");
    // Stage 1 reaches slice 1 through views proven on NVIDIA (and WARP): on any other adapter it stays off. WARP isn't
    // NVIDIA: off until the tests' override.
    const bool gatedOff = !mv::post_on();
    mv::post_any_adapter(true);
    const bool overrideOn = mv::post_on();
    std::printf("d3d12 multiview gate F1b adapter: warp_held_off=%d override_on=%d -> %s\n", gatedOff ? 1 : 0,
                overrideOn ? 1 : 0, gatedOff && overrideOn ? "PASS" : "CHECK (see the FAIL lines)");
    check(gatedOff && overrideOn,
          "post: stage 1 held off on an adapter that isn't NVIDIA's (WARP), on when overridden");
    check(errors("setup") == 0,
          "service: no debug layer error making the room, its views, the root signature, the twin");
    {  // Launch 4's room (2076x833 x2, one sample): its slice-1 views and the probe's footprint on the device
        D3D12_RESOURCE_DESC xd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                               0,
                               2076,
                               833,
                               2,
                               1,
                               DXGI_FORMAT_R16G16B16A16_FLOAT,
                               {1, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> xt;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &xd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&xt));
        ComPtr<ID3D12DescriptorHeap> xh;
        D3D12_DESCRIPTOR_HEAP_DESC xhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
        r.device->CreateDescriptorHeap(&xhd, IID_PPV_ARGS(&xh));
        errors("before the room views");
        // ACE's own view (a Texture2DMS one: its MSAA shaders with MSAA off) as slice 1's: valid, kept as it is.
        D3D12_SHADER_RESOURCE_VIEW_DESC xv{};
        xv.Format = xd.Format;
        xv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        xv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        const bool msSliced = mv::slice_srv(xv) && !mv::srv_fault(&xd, &xv, false);
        r.device->CreateShaderResourceView(xt.Get(), &xv, xh->GetCPUDescriptorHandleForHeapStart());
        const int msErrors = errors("ACE's Texture2DMS view of a single-sample room as slice 1's");
        // A stale record (an MSAA texture of 8 mips at the same address before): made from the live desc.
        D3D12_SHADER_RESOURCE_VIEW_DESC stale{};
        stale.Format = xd.Format;
        stale.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        stale.Texture2D.MostDetailedMip = 3;
        stale.Texture2D.MipLevels = 1;
        D3D12_SHADER_RESOURCE_VIEW_DESC fit{};
        const bool made = !mv::view_record_current(2076, 833, xd.Format, 8, 4, xd) &&
                          mv::room_slice_srv_from_live(xd, false, &stale, false, fit) &&
                          fit.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY &&
                          fit.Texture2DArray.FirstArraySlice == 1 && fit.Texture2DArray.MipLevels == 1 &&
                          !mv::srv_fault(&xd, &fit, false);
        r.device->CreateShaderResourceView(xt.Get(), &fit, xh->GetCPUDescriptorHandleForHeapStart());
        const int fitErrors = errors("a stale record's slice-1 view made from the live desc");
        // The probe's footprint of launch 4's box (2076x724 of fmt 31) as the device sizes it.
        D3D12_RESOURCE_DESC pd2{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                0,
                                2076,
                                724,
                                1,
                                1,
                                DXGI_FORMAT_R8G8B8A8_SNORM,
                                {1, 0},
                                D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                D3D12_RESOURCE_FLAG_NONE};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT pfp{};
        UINT64 ptotal = 0;
        r.device->GetCopyableFootprints(&pd2, 0, 1, 0, &pfp, nullptr, nullptr, &ptotal);
        const bool sized = ptotal == mv::footprint_bytes(pfp.Footprint) && ptotal == 6116208;
        const bool ok = msSliced && !msErrors && made && !fitErrors && sized;
        std::printf(
            "d3d12 multiview gate F1b room views: ace_ms_view=%d ms_errors=%d stale_fit=%d fit_errors=%d "
            "probe_total=%llu footprint=%llu -> %s\n",
            msSliced, msErrors, made, fitErrors, static_cast<unsigned long long>(ptotal),
            static_cast<unsigned long long>(mv::footprint_bytes(pfp.Footprint)),
            ok ? "PASS" : "CHECK (see the FAIL lines)");
        check(ok, "service: launch 4's room views and probe footprint valid on the device (debug layer)");
    }

    auto record = [&](bool stereo, bool subresourceBarriers = false, int draws = 1) {
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), pso.Get());  // (the game's own pipeline; the twin chosen at the draw)
        const float clear[4] = {-1, -1, -1, -1};
        if (subresourceBarriers) {  // a game moving only subresource 0 (the one it knows): slice 1 must follow
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(1, &b);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
        }
        r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        r.list->SetGraphicsRootSignature(root.Get());
        const float shift[4] = {};
        r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
        D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                               {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
        D3D12_RECT s[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
        if (stereo) {
            r.list->RSSetScissorRects(2, s);
            r.list->RSSetViewports(2, v);
        } else {
            r.list->RSSetScissorRects(1, s);
            r.list->RSSetViewports(1, v);
        }
        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
        r.list->IASetVertexBuffers(0, 1, &vbv);
        for (int i = 0; i < draws; ++i) r.list->DrawInstanced(4, 2, 0, 0);
        // As a game leaves its scene colour after the pass (the debug compose copies slice 1 here), and back.
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
    };
    auto wrong_eyes = [&]() {
        const std::vector<float> eyes = read_slice(r, colour.Get(), 0);
        int wrong = 0;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const float* c = &eyes[(y * kAtlasW + x) * 4];
                const UINT lx = x % kEye;
                const bool in = lx >= kEye / 4 && lx < kEye / 2 && y >= kEye / 2 && y < kEye * 3 / 4;
                wrong += (in ? close_to(c[0], x + 0.5, 1e-3) && close_to(c[1], y + 0.5, 1e-3) : c[0] == -1.0f) ? 0 : 1;
            }
        return wrong;
    };
    char what[200];

    // Before any frame's geometry: the twin is bound with our constants as they start (zero: flag 0), no focus pass,
    // the eyes as the game draws them, nothing the debug layer objects to.
    record(true);
    const int wrongBefore = wrong_eyes();
    std::snprintf(
        what, sizeof(what),
        "service: a frame recorded before any geometry: the game's own pipeline (twin binds %llu), no focus pass, eyes "
        "right (%d wrong), no debug layer error",
        static_cast<unsigned long long>(mv::count(mv::kTwinBinds)), wrongBefore);
    check(mv::count(mv::kTwinBinds) == 0 && mv::count(mv::kDoubledDraws) == 0 && wrongBefore == 0 &&
              errors("before geometry") == 0,
          what);

    mv::Geometry g;
    g.box = 0.5;
    g.centre[1][0] = 0.25f;
    g.centre[1][1] = -0.25f;
    mv::frame_from(g, 1.0, 0);  // focus 32x32 each
    mv::Geometry bad = g;
    bad.box = std::nan("");
    mv::frame_from(bad, 1.0, 0);  // ignored (logged): the last geometry stays
    record(true, true);
    mv::Geometry used = g;
    used.eyeW = used.eyeH = kEye;
    mv::focus_size(used, 1.0, 0);
    const int wrongEyes = wrong_eyes();
    {   // A stereo pass through the real hooks into a colour room and a depth room (its draws doubled): both booked as
        // holding the focus views (the composite's inputs), not only its first render target. Control: the debug
        // source's tallies (each pass's first render target only: the rule f1d30 had) don't have the depth room.
        bool colourDrawn = false, colourFirst = false, depthDrawn = false, depthFirst = false;
        mv::slice1_booked(colour.Get(), colourDrawn, colourFirst);
        mv::slice1_booked(depth.Get(), depthDrawn, depthFirst);
        const bool ok = colourDrawn && depthDrawn && mv::count(mv::kDoubledDraws) > 0;
        std::printf(
            "d3d12 multiview gate oit composite inputs hooks: a doubled stereo pass into colour + depth rooms, booked "
            "colour=%d depth=%d -> %s\n",
            colourDrawn ? 1 : 0, depthDrawn ? 1 : 0, ok ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate oit composite inputs hooks control: the first render target only, colour=%d depth=%d "
            "-> %s\n",
            colourFirst ? 1 : 0, depthFirst ? 1 : 0, colourFirst && !depthFirst ? "FAIL as it must" : "CHECK");
        check(ok && colourFirst && !depthFirst,
              "post: every target of a pass with focus draws is booked through the real hooks (the depth too)");
    }
    const std::vector<float> focus = read_slice(r, colour.Get(), 1);
    const int wrongFocus = wrong_focus_pixels(focus, used);
    std::snprintf(
        what, sizeof(what),
        "service: subresource-0 barriers on the room texture mirrored to slice 1 (%llu), no debug layer error",
        static_cast<unsigned long long>(mv::count(mv::kBarriersMirrored)));
    check(mv::count(mv::kBarriersMirrored) >= 2 && errors("subresource barriers, focus pass") == 0, what);
    std::snprintf(what, sizeof(what), "service: slice 0 holds the eyes as drawn (%d wrong pixels)", wrongEyes);
    check(wrongEyes == 0, what);
    std::snprintf(
        what, sizeof(what),
        "service: slice 1 holds both focus views, remapped and mapped back (%d wrong pixels; draws made twice %llu)",
        wrongFocus, static_cast<unsigned long long>(mv::count(mv::kDoubledDraws)));
    check(wrongFocus == 0 && mv::count(mv::kDoubledDraws) == 1 && mv::count(mv::kSliceClears) >= 2, what);
    check(mv::count(mv::kTwinBinds) >= 1 && mv::count(mv::kTwinBinds) <= mv::count(mv::kDoubledDraws),
          "service: the twin bound for the doubled draw (left bound for the list's next doubled draw)");
    // Focus textures ([experiment] ace_multiview_focus_textures): the gates below, run later in the session; here too
    // (right after the first focus pass, before the coverage gate's own checks: those then see the gates' frames)
    // SIM_QVFR_FT_RUNS times when it is set (a loop for a fault seen once in a while).
    auto focus_textures_gates =
        [&]() {  // Focus textures ([experiment] ace_multiview_focus_textures): the asked size past the eye (64) drawn at its size
            // into a one-slice texture per room, every stereo draw split; a size that fits stays in slice 1.
            mv::set_focus_textures(true);
            mv::focus_textures_settle_ms(0);
            ComPtr<ID3D12CommandAllocator> a2;
            ComPtr<ID3D12GraphicsCommandList> l2;
            r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a2));
            r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2.Get(), nullptr, IID_PPV_ARGS(&l2));
            l2->Close();
            const uint16_t idx[4] = {0, 1, 2, 3};
            D3D12_RESOURCE_DESC ibd = vb->GetDesc();
            ibd.Width = 256;
            ComPtr<ID3D12Resource> ibuf, eiArgs;
            r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ibd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&ibuf));
            r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ibd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&eiArgs));
            void* m = nullptr;
            ibuf->Map(0, nullptr, &m);
            std::memcpy(m, idx, sizeof(idx));
            ibuf->Unmap(0, nullptr);
            const D3D12_DRAW_ARGUMENTS da{4, 2, 0, 0};
            eiArgs->Map(0, nullptr, &m);
            std::memcpy(m, &da, sizeof(da));
            eiArgs->Unmap(0, nullptr);
            D3D12_INDIRECT_ARGUMENT_DESC ead{};
            ead.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
            const D3D12_COMMAND_SIGNATURE_DESC esd{sizeof(D3D12_DRAW_ARGUMENTS), 1, &ead, 0};
            ComPtr<ID3D12CommandSignature> eiSig;
            r.device->CreateCommandSignature(&esd, nullptr, IID_PPV_ARGS(&eiSig));
            // A stereo pass into the colour and depth rooms (kind 0 DrawInstanced, 1 DrawIndexedInstanced, 2
            // ExecuteIndirect), recorded into `l` and closed, not submitted; the scene colour's whole-texture barrier
            // round trip after it (ALL_SUBRESOURCES).
            auto rec = [&](ID3D12GraphicsCommandList* l, ID3D12CommandAllocator* a, int kind) {
                a->Reset();
                l->Reset(a, pso.Get());
                const float clear[4] = {-1, -1, -1, -1};
                l->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                l->ClearRenderTargetView(rtv, clear, 0, nullptr);
                l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                l->SetGraphicsRootSignature(root.Get());
                const float shift[4] = {};
                l->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                l->RSSetScissorRects(2, sc);
                l->RSSetViewports(2, v);
                l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                l->IASetVertexBuffers(0, 1, &vbv);
                if (kind == 1) {
                    const D3D12_INDEX_BUFFER_VIEW ibv{ibuf->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
                    l->IASetIndexBuffer(&ibv);
                    l->DrawIndexedInstanced(4, 2, 0, 0, 0);
                } else if (kind == 2) {
                    l->ExecuteIndirect(eiSig.Get(), 1, eiArgs.Get(), 0, nullptr, 0);
                } else {
                    l->DrawInstanced(4, 2, 0, 0);
                }
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                l->ResourceBarrier(1, &b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                l->ResourceBarrier(1, &b);
                l->Close();
            };
            auto submit = [&](ID3D12GraphicsCommandList* l) {
                ID3D12CommandList* lists[] = {l};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            auto tex_px = [&](ID3D12Resource* t, UINT& w, UINT& h) {  // (a focus texture, at rest in COMMON)
                const std::vector<uint8_t> b = read_sub0(r, t, D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                return f;
            };
            auto focus_geometry = [&](double density, uint32_t w, uint32_t h) {
                mv::Geometry x = g;
                x.eyeW = x.eyeH = kEye;
                mv::focus_size(x, density, 0);
                if (w) x.focusW = w, x.focusH = h, x.capped = false;
                return x;
            };
            char line[320];
            const uint64_t doubled0 = mv::count(mv::kDoubledDraws);

            // On, the size fits (density 1: 32 a view): nothing made, slice 1 as before.
            mv::frame_from(g, 1.0, 0);
            record(true);
            const int fitWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            const bool fitNone = !mv::focus_texture_of(colour.Get()) && !mv::focus_texture_of(depth.Get());
            const int fitErr = errors("focus textures: on, the size fits");
            const bool fitOk = fitNone && fitWrong == 0 && fitErr == 0;
            std::printf("d3d12 multiview gate focus-textures fits: made=%d slice1_wrong=%d errors=%d -> %s\n",
                        fitNone ? 0 : 1, fitWrong, fitErr, fitOk ? "PASS" : "CHECK (see the numbers)");
            check(fitOk, "focus textures: a size slice 1 holds makes nothing and draws as before");

            // On, the size doesn't fit (density 3: 96 a view, the eye 64): textures of 192x96 per room, every stereo
            // draw split; each kind of draw compared with the focus views computed directly at 96x96.
            mv::frame_from(g, 3.0, 0);
            uint32_t fw = 0, fh = 0;
            mv::focus_textures_size(fw, fh);
            ComPtr<ID3D12Resource> ct = mv::focus_texture_of(colour.Get()), dt = mv::focus_texture_of(depth.Get());
            const mv::Geometry big = focus_geometry(3.0, fw, fh), capped = focus_geometry(3.0, 0, 0);
            const bool made = ct && dt && fw == 96 && fh == 96 && ct->GetDesc().Width == 192 &&
                              ct->GetDesc().DepthOrArraySize == 1 && mv::count(mv::kFocusTexturesMade) >= 1;
            const char* kinds[3] = {"DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect"};
            int kindWrong[3] = {-1, -1, -1}, kindEyes[3] = {-1, -1, -1}, kindErr[3] = {0, 0, 0}, controlWrong = 0;
            int depthWrong = -1;
            for (int k = 0; k < 3 && made; ++k) {
                rec(r.list.Get(), r.allocator.Get(), k);
                submit(r.list.Get());
                UINT w = 0, h = 0;
                const std::vector<float> px = tex_px(ct.Get(), w, h);
                kindWrong[k] = w == 2 * fw && h == fh ? wrong_focus_in(px, w, h, big) : -1;
                kindEyes[k] = wrong_eyes();
                kindErr[k] = errors(kinds[k]);
                if (k == 0) {
                    controlWrong = wrong_focus_in(px, w, h, capped);  // (the capped size's reference: must not match)
                    // The depth texture: 0.5 where a focus view's square was drawn (the colour says where), 1 elsewhere.
                    UINT dw = 0, dh = 0;
                    const std::vector<uint8_t> db = read_sub0(r, dt.Get(), D3D12_RESOURCE_STATE_COMMON, 4, dw, dh);
                    depthWrong = 0;
                    for (UINT i = 0; i < dw * dh && dw == w && dh == h; ++i) {
                        float z;
                        std::memcpy(&z, &db[size_t(i) * 4], 4);
                        depthWrong += z == (px[size_t(i) * 4] != -1.0f ? 0.5f : 1.0f) ? 0 : 1;
                    }
                }
            }
            const bool kindsOk = made && kindWrong[0] == 0 && kindWrong[1] == 0 && kindWrong[2] == 0 && !kindEyes[0] &&
                                 !kindEyes[1] && !kindEyes[2] && !kindErr[0] && !kindErr[1] && !kindErr[2] &&
                                 depthWrong == 0 && mv::count(mv::kDoubledDraws) == doubled0 + 1;
            std::snprintf(
                line, sizeof(line),
                "made=%d size=%ux%u draw=%d/%d indexed=%d/%d indirect=%d/%d (focus/eyes wrong) depth_wrong=%d "
                "errors=%d,%d,%d doubled_since=%llu",
                made, fw, fh, kindWrong[0], kindEyes[0], kindWrong[1], kindEyes[1], kindWrong[2], kindEyes[2],
                depthWrong, kindErr[0], kindErr[1], kindErr[2],
                static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - doubled0));
            std::printf("d3d12 multiview gate focus-textures draws: %s -> %s\n", line,
                        kindsOk ? "PASS" : "CHECK (see the numbers)");
            std::printf(
                "d3d12 multiview gate focus-textures draws control: the capped size's reference, %d wrong -> %s\n",
                controlWrong, controlWrong > 0 ? "FAIL as it must" : "CHECK (it matched)");
            check(kindsOk && controlWrong > 0,
                  "focus textures: draws, indexed draws and ExecuteIndirect split into 96x96 focus views, exact; the "
                  "eyes as drawn; depth written; no doubled draw; no debug layer error");
            if (mv::focus_ready()) {  // The focus image the compositor shows: the focus views at full size (once shown at all).
                ID3D12Resource* img = nullptr;
                D3D12_RESOURCE_STATES ist{};
                const bool got = mv::debug_image(img, ist) && img;
                const bool full = got && img->GetDesc().Width == 2 * fw && img->GetDesc().Height == fh;
                const int imgErr = errors("focus textures: the focus image");
                std::printf("d3d12 multiview gate focus-textures image: %llux%u (focus views %ux%u) errors=%d -> %s\n",
                            got ? static_cast<unsigned long long>(img->GetDesc().Width) : 0ull,
                            got ? img->GetDesc().Height : 0u, 2 * fw, fh, imgErr, full && !imgErr ? "PASS" : "CHECK");
                check(full && !imgErr, "focus textures: the focus image at the focus views' full size");
            }

            // A room-to-room copy (the scene colour into another room, whole): its focus texture copied too.
            D3D12_RESOURCE_DESC cd2 = colour->GetDesc();
            ComPtr<ID3D12Resource> colour2;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd2, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&colour2));
            mv::frame_from(g, 3.0, 0);  // (a room came: the set made again at once, the others kept)
            ComPtr<ID3D12Resource> ct2 = mv::focus_texture_of(colour2.Get());
            const bool kept = mv::focus_texture_of(colour.Get()) == ct.Get();
            int copyWrong = -1, copyErr = -1;
            if (ct2) {
                rec(r.list.Get(), r.allocator.Get(), 0);
                submit(r.list.Get());
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION to{colour2.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                    from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                submit(r.list.Get());
                UINT w = 0, h = 0;
                copyWrong = wrong_focus_in(tex_px(ct2.Get(), w, h), w, h, big);
                copyErr = errors("focus textures: a room-to-room copy");
            }
            const bool copyOk = ct2 && kept && copyWrong == 0 && copyErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures copy: new_room_texture=%d others_kept=%d copy_wrong=%d "
                "errors=%d -> %s\n",
                ct2 ? 1 : 0, kept ? 1 : 0, copyWrong, copyErr, copyOk ? "PASS" : "CHECK (see the numbers)");
            check(copyOk,
                  "focus textures: a room made later gets its texture at once; a room-to-room copy copies them");
            colour2.Reset();
            mv::frame_from(g, 3.0, 0);  // (the room gone: the set made again without it)

            // Live size changes with a list recorded before each and submitted after: it draws where its own set (or
            // slice 1) is, at its own size. 96 -> fits (32) -> 112 -> fits.
            rec(l2.Get(), a2.Get(), 0);  // recorded with the 96 set
            mv::frame_from(g, 1.0, 0);   // fits: the set let go (the list keeps its own alive)
            const bool dropped = !mv::focus_texture_of(colour.Get());
            submit(l2.Get());
            UINT w = 0, h = 0;
            const int oldListWrong = wrong_focus_in(tex_px(ct.Get(), w, h), w, h, big);
            record(true);  // (slice 1 at 32, as before)
            const int sliceWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            rec(l2.Get(), a2.Get(), 0);  // recorded in slice 1 at 32
            mv::frame_from(g, 3.5, 0);   // 112: a new set
            submit(l2.Get());
            const int beforeWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            ComPtr<ID3D12Resource> ct3 = mv::focus_texture_of(colour.Get());
            uint32_t fw3 = 0, fh3 = 0;
            mv::focus_textures_size(fw3, fh3);
            int newWrong = -1;
            if (ct3) {
                rec(r.list.Get(), r.allocator.Get(), 0);
                submit(r.list.Get());
                const std::vector<float> px3 = tex_px(ct3.Get(), w, h);
                newWrong = wrong_focus_in(px3, w, h, focus_geometry(3.5, fw3, fh3));
            }
            mv::frame_from(g, 1.0, 0);
            record(true);
            const int backWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
            const int liveErr = errors("focus textures: live size changes");
            const bool liveOk = dropped && oldListWrong == 0 && sliceWrong == 0 && beforeWrong == 0 && ct3 &&
                                fw3 == 112 && newWrong == 0 && backWrong == 0 && liveErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures live: 96 list after drop wrong=%d, slice 1 at 32 wrong=%d, a "
                "slice-1 "
                "list submitted after the 112 set wrong=%d, 112 wrong=%d (made %ux%u), back to 32 wrong=%d, errors=%d "
                "-> "
                "%s\n",
                oldListWrong, sliceWrong, beforeWrong, newWrong, fw3, fh3, backWrong, liveErr,
                liveOk ? "PASS" : "CHECK (see the numbers)");
            check(liveOk,
                  "focus textures: fits -> larger -> fits, each list drawn where and at the size its own reset took");
            if (!liveOk) log_print("focus textures:");  // (what the service decided at each change)

            // Past the guard (85% of 1000 MB with 900 used): made all the same, counted for the mod's notice.
            const uint64_t past0 = mv::count(mv::kFocusTexturesPastGuard);
            mv::vram_test(900ull << 20, 1000ull << 20);
            mv::frame_from(g, 3.0, 0);
            const bool pastMade = mv::focus_texture_of(colour.Get()) != nullptr;
            const uint64_t pastN = mv::count(mv::kFocusTexturesPastGuard) - past0;
            mv::vram_test(0, 0);
            mv::frame_from(g, 1.0, 0);
            std::printf("d3d12 multiview gate focus-textures guard: made=%d counted_past=%llu -> %s\n",
                        pastMade ? 1 : 0, static_cast<unsigned long long>(pastN),
                        pastMade && pastN == 1 ? "PASS" : "CHECK");
            check(pastMade && pastN == 1, "focus textures: made past the memory guard, never smaller, counted");

            // A creation that fails: slice 1's capped size, said; the next size made.
            const uint64_t failed0 = mv::count(mv::kFocusTexturesFailed);
            mv::focus_textures_fail_next(1);
            mv::frame_from(g, 3.0, 0);
            const bool none = !mv::focus_texture_of(colour.Get());
            record(true);
            const int cappedWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), capped);
            mv::frame_from(g, 2.5, 0);  // (another size: asked again at once)
            ComPtr<ID3D12Resource> ct4 = mv::focus_texture_of(colour.Get());
            int recoverWrong = -1;
            uint32_t fw4 = 0, fh4 = 0;
            mv::focus_textures_size(fw4, fh4);
            if (ct4) {
                rec(r.list.Get(), r.allocator.Get(), 0);
                submit(r.list.Get());
                const std::vector<float> px4 = tex_px(ct4.Get(), w, h);
                recoverWrong = wrong_focus_in(px4, w, h, focus_geometry(2.5, fw4, fh4));
            }
            const int failErr = errors("focus textures: a failed creation");
            const bool failOk = none && mv::count(mv::kFocusTexturesFailed) == failed0 + 1 && cappedWrong == 0 && ct4 &&
                                recoverWrong == 0 && failErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures failure: none_made=%d counted=%llu capped_slice1_wrong=%d "
                "recovered=%d "
                "(%ux%u, wrong %d) errors=%d -> %s\n",
                none ? 1 : 0, static_cast<unsigned long long>(mv::count(mv::kFocusTexturesFailed) - failed0),
                cappedWrong, ct4 ? 1 : 0, fw4, fh4, recoverWrong, failErr, failOk ? "PASS" : "CHECK (see the numbers)");
            check(failOk, "focus textures: a failed creation draws slice 1 at its capped size, then recovers");
            {  // A growing set that fails while the 80 set is in use: that set let go in the same frame, slice 1 whole at
                // its capped size from the next list on; asked again once the old set is freed (the grave's frames), made.
                const uint64_t f0 = mv::count(mv::kFocusTexturesFailed);
                mv::focus_textures_fail_next(1);
                mv::frame_from(g, 3.5, 0);  // (112: fails)
                const bool gone = !mv::focus_texture_of(colour.Get());
                record(true);
                const int growCapped = wrong_focus_pixels(read_slice(r, colour.Get(), 1), focus_geometry(3.5, 0, 0));
                const int growEyes = wrong_eyes();
                bool againMade = false;
                for (int i = 0; i < 20 && !againMade; ++i) {  // (no size change: only the once-only retry can make it)
                    mv::frame_from(g, 3.5, 0);
                    againMade = mv::focus_texture_of(colour.Get()) != nullptr;
                }
                uint32_t gw = 0, gh = 0;
                mv::focus_textures_size(gw, gh);
                const int growErr = errors("focus textures: a growing set that failed");
                const bool growOk = gone && growCapped == 0 && growEyes == 0 && againMade && gw == 112 &&
                                    mv::count(mv::kFocusTexturesFailed) == f0 + 1 && growErr == 0;
                std::printf(
                    "d3d12 multiview gate focus-textures grow failure: old_set_let_go=%d capped_slice1_wrong=%d "
                    "eyes_wrong=%d "
                    "made_after_free=%d (%ux%u) counted=%llu errors=%d -> %s\n",
                    gone ? 1 : 0, growCapped, growEyes, againMade ? 1 : 0, gw, gh,
                    static_cast<unsigned long long>(mv::count(mv::kFocusTexturesFailed) - f0), growErr,
                    growOk ? "PASS" : "CHECK (see the numbers)");
                check(growOk,
                      "focus textures: a failed larger set shows slice 1 whole at the capped size at once, then is "
                      "made once the old set is freed");
            }

            // Off again: the set let go; slice 1 at the capped size, as before the key.
            mv::set_focus_textures(false);
            mv::frame_from(g, 3.0, 0);
            record(true);
            const bool offNone = !mv::focus_texture_of(colour.Get());
            const int offWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), capped);
            const int offErr = errors("focus textures: off");
            std::printf("d3d12 multiview gate focus-textures off: set=%d capped_slice1_wrong=%d errors=%d -> %s\n",
                        offNone ? 0 : 1, offWrong, offErr, offNone && !offWrong && !offErr ? "PASS" : "CHECK");
            std::printf(
                "d3d12 multiview gate focus-textures off control: slice 1 against the asked 96x96, %d wrong -> %s\n",
                wrong_focus_pixels(read_slice(r, colour.Get(), 1), big),
                wrong_focus_pixels(read_slice(r, colour.Get(), 1), big) > 0 ? "FAIL as it must" : "CHECK");
            check(offNone && !offWrong && !offErr, "focus textures: off lets the set go, slice 1 as before");
            mv::focus_textures_settle_ms(500);
            mv::frame_from(g, 1.0, 0);
            record(true);
            ID3D12Resource* img =
                nullptr;  // (the image composed from these passes: the serial checks below start here)
            D3D12_RESOURCE_STATES ist{};
            mv::debug_image(img, ist);
        };
    uint64_t ftDoubled = 0;  // (doubled draws the gates add: the absolute counts checked later are without them)
    {
        wchar_t runs[16] = {};
        const int n = GetEnvironmentVariableW(L"SIM_QVFR_FT_RUNS", runs, 16) ? std::max(0, _wtoi(runs)) : 0;
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        for (int i = 0; i < n; ++i) focus_textures_gates();
        ftDoubled = mv::count(mv::kDoubledDraws) - d0;
    }

    // The coverage gate: no focus image until the stereo draws are covered for its frames in a row (here one).
    ID3D12Resource* image = nullptr;
    D3D12_RESOURCE_STATES imageState{};
    const uint64_t heldBefore = mv::count(mv::kFramesHeld);
    const bool held =
        !mv::debug_image(image, imageState) && !mv::focus_ready() && mv::count(mv::kFramesHeld) == heldBefore + 1;
    mv::coverage_gate(0.995, 1);
    mv::frame_from(g, 1.0, 0);  // the frame that drew it: 1 draw made twice, none waiting
    check(held && mv::focus_ready(),
          "coverage gate: held back before the frame that covered the stereo draws, on after");
    // The debug compose: our image of both focus views, tonemapped (sqrt(c / (1 + c))) from slice 1.
    bool debugOk = mv::debug_image(image, imageState) && image && image->GetDesc().Width == 2 * used.focusW &&
                   image->GetDesc().Height == used.focusH;
    int wrongDebug = -1;
    if (debugOk) {
        r.queue->Wait(r.fence.Get(), 0);
        const UINT w = 2 * used.focusW, h = used.focusH, pitch = 256;
        const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC rbd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                      0,
                                      pitch * h,
                                      1,
                                      1,
                                      1,
                                      DXGI_FORMAT_UNKNOWN,
                                      {1, 0},
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                      D3D12_RESOURCE_FLAG_NONE};
        ComPtr<ID3D12Resource> back;
        r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&back));
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {image, 0, imageState, D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
        D3D12_TEXTURE_COPY_LOCATION src{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        uint8_t* q = nullptr;
        back->Map(0, nullptr, reinterpret_cast<void**>(&q));
        wrongDebug = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const float* c = &focus[(y * kAtlasW + x) * 4];  // slice 1 as read above
                const uint8_t* t = q + y * pitch + x * 4;
                auto tone = [](float v) { return std::sqrt(std::max(v, 0.0f) / (1 + std::max(v, 0.0f))); };
                wrongDebug +=
                    close_to(t[0] / 255.0, tone(c[0]), 1.5 / 255) && close_to(t[1] / 255.0, tone(c[1]), 1.5 / 255) ? 0
                                                                                                                   : 1;
            }
        back->Unmap(0, nullptr);
    }
    std::snprintf(what, sizeof(what),
                  "debug compose: the image is both focus views from slice 1, tonemapped (%d wrong pixels)",
                  wrongDebug);
    check(debugOk && wrongDebug == 0, what);
    check(imageState == D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
          "debug compose: the image rests in ALL_SHADER_RESOURCE (a compositor reads it as it is: no same-state "
          "barrier)");

    // The A/B switches: no second draw (slice 1 cleared only), then the room not bound (no four viewports: no stereo
    // pass seen), each draws the eyes as the game does.
    {
        const uint64_t doubled = mv::count(mv::kDoubledDraws), passes = mv::count(mv::kStereoPasses);
        mv::set_switches(false, true, false);
        record(true);
        const int wrongA = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used), eyesA = wrong_eyes();
        mv::set_switches(true, false, false);
        record(true);
        const int eyesB = wrong_eyes();
        const uint64_t passesB = mv::count(mv::kStereoPasses);
        mv::set_switches(true, true, true);
        std::snprintf(
            what, sizeof(what),
            "A/B: second draw off: no focus pass (%d focus pixels missing), eyes right (%d); room unbound: no stereo "
            "pass (%llu), eyes right (%d)",
            wrongA, eyesA, static_cast<unsigned long long>(passesB - passes - 1), eyesB);
        check(mv::count(mv::kDoubledDraws) == doubled && wrongA > 0 && eyesA == 0 && eyesB == 0 &&
                  passesB == passes + 1 && errors("A/B switches") == 0,
              what);
    }
    // The census: a pipeline whose vertex shader isn't a stereo one, drawn in a stereo pass, counted as such.
    {
        const auto vs1 = dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
        one.VS = {vs1.data(), vs1.size()};
        ComPtr<ID3D12PipelineState> onePso;
        r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&onePso));
        const uint64_t before = mv::count(mv::kNoTwinNotStereoVs);
        ComPtr<ID3D12PipelineState> keep = pso;
        pso = onePso;
        record(true);
        pso = keep;
        check(onePso && mv::count(mv::kNoTwinNotStereoVs) == before + 1 && errors("census") == 0,
              "census: a one-view pipeline's draw in a stereo pass counted (not a stereo vertex shader)");
        mv::set_switches(true, true, false);
    }

    // The bisect switches: without second slices an atlas texture is made as asked; without the root append a root
    // signature too; a pipeline with a cached blob made for another desc is counted refused.
    {
        const uint64_t rooms0 = mv::count(mv::kRoomTextures), roots0 = mv::count(mv::kRootsAppended);
        mv::set_touch(false, false);
        D3D12_RESOURCE_DESC plain = td;
        plain.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        plain.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> asMade;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&asMade));
        ComPtr<ID3D12RootSignature> rootAsMade;
        r.device->CreateRootSignature(0, rootBlob.data(), rootBlob.size(), IID_PPV_ARGS(&rootAsMade));
        mv::set_touch(true, true);
        check(asMade && rootAsMade && mv::count(mv::kRoomTextures) == rooms0 &&
                  mv::count(mv::kRootsAppended) == roots0 && errors("bisect switches") == 0,
              "bisect: rooms and root off: the atlas texture and the root signature made as asked");
        const uint8_t junk[64] = {1, 2, 3};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC cached = pd;
        cached.CachedPSO = {junk, sizeof(junk)};
        ComPtr<ID3D12PipelineState> refused;
        const HRESULT hr = r.device->CreateGraphicsPipelineState(&cached, IID_PPV_ARGS(&refused));
        errors("cached blob (expected)");
        check(FAILED(hr) && mv::count(mv::kCachedGiven) >= 1 && mv::count(mv::kCachedRefused) >= 1,
              "census: a pipeline's cached blob made for another desc counted refused");
    }

    // The memory guard: an atlas texture whose second slice wouldn't fit under the guard is made as the game asked (one
    // slice, no room); with room under it (the control) the same texture gets its room.
    {
        D3D12_RESOURCE_DESC plain = td;
        plain.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        plain.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        constexpr uint64_t kMB = 1ull << 20;
        const uint64_t rooms0 = mv::count(mv::kRoomTextures), refused0 = mv::vram_refused();
        mv::set_vram_guard_rooms(true);              // (the guard as before: rooms left out too)
        mv::vram_test(8500 * kMB - 1, 10000 * kMB);  // a byte under the 85% guard: no slice fits
        ComPtr<ID3D12Resource> asked;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&asked));
        mv::vram_test(1000 * kMB, 10000 * kMB);  // the control: plenty of room
        ComPtr<ID3D12Resource> roomed;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plain, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&roomed));
        mv::vram_test(0, 0);
        mv::set_vram_guard_rooms(false);
        const bool asMade = asked && mv::vram_refused() == refused0 + 1 && mv::count(mv::kRoomTextures) == rooms0 + 1;
        check(asMade && roomed && errors("vram guard") == 0,
              "vram gate room: usage=8500MB-1 budget=10000MB guard=85% -> the atlas texture made as asked (no room); "
              "usage=1000MB (control) -> its room made");
    }
    // The f1d30 run's MSAA x4, made live (07:57:24): ACE makes its scene targets again at 4 samples while the process
    // uses 12207 of a 12686 MB budget (98%), past the kit's 95% guard (12052 MB). Each must get its room (the guard
    // rooms setting 0, the default): a room left out keeps its passes off the focus views for that texture's life (no
    // post: msaa line, no focus area). Its optional buffers stay the guard's (the focus image is not one: below).
    // Control: the guard as before (ace_multiview_vram_guard_rooms=1) leaves every one out, as the run did.
    {
        constexpr uint64_t kMB = 1ull << 20;
        D3D12_RESOURCE_DESC ms = td;
        ms.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ms.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{ms.Format, 4};
        ms.SampleDesc.Count =
            SUCCEEDED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) &&
                    q.NumQualityLevels
                ? 4
                : 1;
        D3D12_RESOURCE_DESC msDepth = ms;
        msDepth.Format = DXGI_FORMAT_R32_TYPELESS;
        msDepth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        auto makeSet = [&](std::vector<ComPtr<ID3D12Resource>>& out) {
            for (const D3D12_RESOURCE_DESC* d : {&ms, &msDepth, &ms}) {
                ComPtr<ID3D12Resource> t;
                r.device->CreateCommittedResource(
                    &def, D3D12_HEAP_FLAG_NONE, d,
                    d == &msDepth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                    IID_PPV_ARGS(&t));
                out.push_back(t);
            }
        };
        mv::set_vram_guard(95);
        mv::vram_test(12207 * kMB, 12686 * kMB);
        const uint64_t rooms0 = mv::count(mv::kRoomTextures), refused0 = mv::vram_refused(), past0 = mv::vram_past();
        std::vector<ComPtr<ID3D12Resource>> set;
        makeSet(set);
        const uint64_t rooms1 = mv::count(mv::kRoomTextures), refused1 = mv::vram_refused(), past1 = mv::vram_past();
        const bool layers = std::all_of(set.begin(), set.end(),
                                        [&](const ComPtr<ID3D12Resource>& t) { return t && mv::is_room(t.Get()); });
        mv::set_vram_guard_rooms(true);  // the control: the guard as before
        std::vector<ComPtr<ID3D12Resource>> before;
        makeSet(before);
        const uint64_t rooms2 = mv::count(mv::kRoomTextures), refused2 = mv::vram_refused();
        mv::set_vram_guard_rooms(false);
        mv::vram_test(0, 0);
        mv::set_vram_guard(85);
        const bool ok = rooms1 - rooms0 == 3 && refused1 == refused0 && past1 - past0 == 3 && layers &&
                        errors("vram guard msaa set") == 0;
        const bool ctlOut = rooms2 == rooms1 && refused2 - refused1 == 3;
        std::printf(
            "d3d12 multiview gate vram rooms: usage=12207MB budget=12686MB guard=95%% samples=%u rooms=%llu of 3 "
            "past=%llu refused=%llu all_rooms=%d -> %s\n",
            ms.SampleDesc.Count, static_cast<unsigned long long>(rooms1 - rooms0),
            static_cast<unsigned long long>(past1 - past0), static_cast<unsigned long long>(refused1 - refused0),
            layers ? 1 : 0, ok ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf(
            "d3d12 multiview gate vram rooms control: the guard as before (ace_multiview_vram_guard_rooms=1), "
            "rooms=%llu "
            "left out=%llu -> %s\n",
            static_cast<unsigned long long>(rooms2 - rooms1), static_cast<unsigned long long>(refused2 - refused1),
            ctlOut ? "FAIL as it must" : "CHECK (made)");
        check(ok && ctlOut,
              "vram guard: a game's MSAA targets made live past the guard get their rooms (the focus views' own); "
              "the guard as before leaves them out");
        // The same set made with the process past its OS budget (f1d30: the old targets released only at 07:57:27, the
        // new ones made at :24): our optional buffers are shed at once, before the first room is made (focus
        // culling's let go, the guard shedding); a second set while shedding still gets its rooms, no second shed.
        // Control: past the guard but under the budget (12207 of 12686 MB): no shed.
        mv::vram_guard_reset();
        mv::set_vram_guard(95);
        mv::vram_test(12207 * kMB, 12686 * kMB);
        std::vector<ComPtr<ID3D12Resource>> under;
        makeSet(under);
        const bool ctlNoShed = !mv::vram_shedding();
        const int shedLines0 = log_count("SHEDDING now, before it is made");
        mv::vram_test(12700 * kMB, 12686 * kMB);  // (f1d30 07:57:06: 12184 of a 12166 MB budget: past it already)
        const uint64_t rooms3 = mv::count(mv::kRoomTextures);
        std::vector<ComPtr<ID3D12Resource>> atBudget, whileShedding;
        makeSet(atBudget);
        const bool shedNow = mv::vram_shedding();
        const int shedLines1 = log_count("SHEDDING now, before it is made");
        makeSet(whileShedding);
        const uint64_t rooms4 = mv::count(mv::kRoomTextures);
        const int shedLines2 = log_count("SHEDDING now, before it is made");
        mv::vram_test(0, 0);
        mv::vram_guard_reset();
        mv::set_vram_guard(85);
        // (released here, as ACE releases its MSAA set live: the gates after run on the addresses they free)
        const uint64_t dropped0 = mv::count(mv::kRoomsDropped);
        for (auto* v : {&under, &atBudget, &whileShedding}) v->clear();
        const uint64_t roomsDropped = mv::count(mv::kRoomsDropped) - dropped0;
        const bool shedOk = shedNow && shedLines1 == shedLines0 + 1 && shedLines2 == shedLines1 &&
                            rooms4 - rooms3 == 6 && roomsDropped == 9 && errors("vram guard shed for rooms") == 0;
        std::printf(
            "d3d12 multiview gate vram rooms shed: usage=12700MB budget=12686MB: shed before the first room=%d "
            "(lines %d), rooms while shedding=%llu of 6, a second shed line=%d, released=%llu of 9 -> %s\n",
            shedNow ? 1 : 0, shedLines1 - shedLines0, static_cast<unsigned long long>(rooms4 - rooms3),
            shedLines2 - shedLines1, static_cast<unsigned long long>(roomsDropped), shedOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate vram rooms shed control: past the guard, under the budget (12207 of 12686 MB), "
            "shedding=%d -> %s\n",
            ctlNoShed ? 0 : 1, ctlNoShed ? "FAIL as it must (nothing shed)" : "CHECK (shed)");
        check(shedOk && ctlNoShed,
              "vram guard: a room past the OS's budget sheds our optional buffers at once, before it is made; rooms "
              "still made while shedding; under the budget nothing shed");
        // Records naming a texture by address (a screen mask's read values): a room texture named, then released, is
        // dropped at once; a plain texture named, released, and another made at its address (ACE making its targets
        // again on an MSAA or rain change) is never taken for it. Control: the records kept (as before), the new
        // texture at the old address is taken for the named one (the decoy gate's refusals, f0 runs).
        bool wasRoom = false;
        auto addressRun = [&](bool forget, bool& reused, bool& roomNamed, bool& newNamed) {
            mv::set_records_forget(forget);
            ComPtr<ID3D12Resource> room;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ms, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&room));
            ID3D12Resource* const roomAt = room.Get();
            wasRoom = room && mv::is_room(roomAt);
            mv::mask_test_name(roomAt);
            room.Reset();
            roomNamed = mv::mask_test_named(roomAt);
            D3D12_RESOURCE_DESC plainDesc = td;
            plainDesc.Width = 64;
            plainDesc.Height = 32;
            plainDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            auto makePlain = [&]() {
                ComPtr<ID3D12Resource> t;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plainDesc,
                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&t));
                return t;
            };
            ComPtr<ID3D12Resource> old = makePlain();
            ID3D12Resource* const oldAt = old.Get();
            mv::mask_test_name(oldAt);
            old.Reset();
            std::vector<ComPtr<ID3D12Resource>> tries;  // (held until one lands at the old address)
            ComPtr<ID3D12Resource> again;
            for (int i = 0; i < 64 && !again; ++i) {
                ComPtr<ID3D12Resource> t = makePlain();
                if (t.Get() == oldAt)
                    again = t;
                else
                    tries.push_back(t);
            }
            reused = again != nullptr;
            newNamed = reused && mv::mask_test_named(again.Get());
            mv::set_records_forget(true);
        };
        const uint64_t forgotten0 = mv::mask_records_forgotten();
        bool reused = false, roomNamed = true, newNamed = true;
        addressRun(true, reused, roomNamed, newNamed);
        const uint64_t forgotten = mv::mask_records_forgotten() - forgotten0;
        bool ctlReused = false, ctlRoomNamed = false, ctlNewNamed = false;
        addressRun(false, ctlReused, ctlRoomNamed, ctlNewNamed);
        const bool addrOk =
            wasRoom && reused && !roomNamed && !newNamed && forgotten >= 2 && errors("records by address") == 0;
        std::printf(
            "d3d12 multiview gate records by address: a named room (a room=%d) released: still named=%d; a named "
            "texture released and another made at its address (reused=%d): taken for it=%d; dropped=%llu -> %s\n",
            wasRoom ? 1 : 0, roomNamed ? 1 : 0, reused ? 1 : 0, newNamed ? 1 : 0,
            static_cast<unsigned long long>(forgotten),
            addrOk   ? "PASS"
            : reused ? "CHECK (a record kept past its texture)"
                     : "CHECK (no address reused)");
        std::printf(
            "d3d12 multiview gate records by address control: kept as before, the released room still named=%d, the "
            "new texture at the old address (reused=%d) taken for it=%d -> %s\n",
            ctlRoomNamed ? 1 : 0, ctlReused ? 1 : 0, ctlNewNamed ? 1 : 0,
            ctlRoomNamed && ctlNewNamed ? "FAIL as it must" : "CHECK (the control didn't keep them)");
        check(addrOk,
              "records by address: a texture released, or another made at its address, is dropped from the mask "
              "read values");
        check(ctlRoomNamed && ctlNewNamed, "records by address control: kept, the new texture is taken for the old");
    }

    // The control: one viewport (no stereo pass): nothing doubled, slice 1 only cleared, the check fails as it must.
    // With the census on, that draw into the room targets is in the room census (F1b's list of passes to cover).
    mv::set_switches(true, true, true);
    mv::census_sample_now(0.5, true);
    const uint64_t perEye0 = mv::count(mv::kPerEyeDraws);
    record(false);
    mv::RoomCensusRow row;
    const bool listed = mv::room_census_first(row) && row.draws >= 1 && row.viewports == 1 && row.colourTargets == 1;
    check(listed && mv::count(mv::kPerEyeDraws) > perEye0,
          "room census: a one-viewport draw into the room targets listed by pipeline (1 viewport, 1 colour target)");
    // The table census: a compute pass reading the room colour through a descriptor table and writing a texture of
    // its own (a non-room output: never doubled), and a region copy out of the room colour (ACE's per-view DLSS inputs).
    {
        constexpr char kCs[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { dst[p] = src[p]; })";
        mv::set_switches(true, true,
                         true);  // (on from the game's start in a census run: roots, heaps and views recorded)
        const auto cs = dxil::compile_hlsl(kCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER tp{};
        tp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        tp.DescriptorTable = {2, ranges};
        const std::vector<uint8_t> csRootBlob = serialize({1, &tp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> csRoot;
        r.device->CreateRootSignature(0, csRootBlob.data(), csRootBlob.size(), IID_PPV_ARGS(&csRoot));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = csRoot.Get();
        cd.CS = {cs.data(), cs.size()};
        ComPtr<ID3D12PipelineState> csPso;
        r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&csPso));
        D3D12_RESOURCE_DESC ud = colour->GetDesc();
        ud.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ud.Width = kEye;  // (not the atlas's size: no room)
        ComPtr<ID3D12Resource> out;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ud, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&out));
        // As a game does: views made in a CPU heap, copied into its shader-visible heap.
        ComPtr<ID3D12DescriptorHeap> staging, visible;
        D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2};
        r.device->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&staging));
        sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        r.device->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&visible));
        const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE c = staging->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        r.device->CreateShaderResourceView(colour.Get(), &sv, c);
        c.ptr += step;
        r.device->CreateUnorderedAccessView(out.Get(), nullptr, nullptr, c);
        r.device->CopyDescriptorsSimple(2, visible->GetCPUDescriptorHandleForHeapStart(),
                                        staging->GetCPUDescriptorHandleForHeapStart(),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ComPtr<ID3D12Resource> perView;
        D3D12_RESOURCE_DESC pv = colour->GetDesc();
        pv.Width = kEye;
        pv.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pv, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&perView));
        mv::census_sample_now(0.5, true);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE};
        r.list->ResourceBarrier(1, &b);
        ID3D12DescriptorHeap* heaps[] = {visible.Get()};
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(csRoot.Get());
        r.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
        r.list->Dispatch(kEye / 8, kEye / 8, 1);
        D3D12_TEXTURE_COPY_LOCATION to{perView.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_BOX half{kEye, 0, 0, 2 * kEye, kEye, 1};  // the right eye's half, as ACE's per-view DLSS copies
        r.list->CopyTextureRegion(&to, 0, 0, 0, &from, &half);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        ID3D12CommandList* run[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, run);
        r.wait();
        mv::PassCensusRow pass;
        const bool passListed = mv::pass_census_of(csPso.Get(), pass) && pass.dispatches == 1 && pass.roomSrv == 1 &&
                                pass.otherUav == 1 && pass.roomUav == 0;
        const size_t copies = mv::copy_census_rows();
        mv::set_switches(true, true, false);
        check(csPso && passListed && copies == 1 && errors("table census") == 0,
              "table census: a dispatch reading the room through its table, writing its own texture, and a region "
              "copy out of the room, listed");
        std::printf("d3d12 multiview gate F1b census: dispatch room_srv=%u room_uav=%u other_uav=%u copies=%zu -> %s\n",
                    pass.roomSrv, pass.roomUav, pass.otherUav, copies,
                    passListed && copies == 1 ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: the same dispatch with the census off is not counted (the census costs nothing outside a census run).
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(csRoot.Get());
        r.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        r.list->Dispatch(kEye / 8, kEye / 8, 1);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        r.queue->ExecuteCommandLists(1, run);
        r.wait();
        mv::PassCensusRow after;
        mv::pass_census_of(csPso.Get(), after);
        std::printf("d3d12 multiview gate F1b census control: a dispatch with the census off, counted %llu -> %s\n",
                    static_cast<unsigned long long>(after.dispatches - pass.dispatches),
                    after.dispatches == pass.dispatches ? "FAIL as it must" : "CHECK (the control was counted)");
        check(after.dispatches == pass.dispatches && errors("table census control") == 0,
              "table census: off, a dispatch isn't counted");

        // The census's cost in a race (ACE: ~17k draws a second outside stereo passes): one sample frame of 17,000
        // draws, against the same frame with the census off. Only the first sight of a pair is scanned.
        constexpr int kDraws = 17000;
        auto timed = [&](bool census) {
            mv::set_switches(true, true, census);
            if (census) mv::census_sample_now(0.5, true);
            LARGE_INTEGER a, z, f;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&a);
            record(false, false, kDraws);
            QueryPerformanceCounter(&z);
            return 1000.0 * static_cast<double>(z.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart);
        };
        const double off = timed(false), withCensus = timed(true);
        const mv::CensusCost cost = mv::census_cost();
        mv::set_switches(true, true, false);
        const double perDrawUs = (withCensus - off) * 1000.0 / kDraws;
        // (The debug layer's list wraps the runtime's: each draw reaches our hooks on both, as two pairs.)
        const bool cheap =
            cost.ms < 0.5 && cost.scanned >= 1 && cost.scanned <= 2 && cost.repeats >= kDraws - 1 && !cost.spent;
        check(cheap, "census cost: a 17,000-draw sample frame scans its one pair once, under 0.5 ms of its own");
        std::printf(
            "d3d12 multiview gate F1b census cost: draws=%d scanned=%u repeats=%u census_ms=%.3f frame_ms on=%.1f "
            "off=%.1f (%.2f us a draw incl. WARP's noise) -> %s\n",
            kDraws, cost.scanned, cost.repeats, cost.ms, withCensus, off, perDrawUs,
            cheap ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: a budget of nothing: the sample frame's first scan spends it, the next pass is skipped.
        mv::set_switches(true, true, true);
        mv::census_sample_now(1e-9, true);
        record(false);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        r.list->SetDescriptorHeaps(1, heaps);
        r.list->SetComputeRootSignature(csRoot.Get());
        r.list->SetComputeRootDescriptorTable(0, visible->GetGPUDescriptorHandleForHeapStart());
        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        r.list->ResourceBarrier(1, &b);
        r.list->Dispatch(kEye / 8, kEye / 8, 1);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        r.list->ResourceBarrier(1, &b);
        r.list->Close();
        r.queue->ExecuteCommandLists(1, run);
        r.wait();
        const mv::CensusCost over = mv::census_cost();
        mv::set_switches(true, true, false);
        std::printf("d3d12 multiview gate F1b census control: no budget, scanned=%u skipped=%u -> %s\n", over.scanned,
                    over.skipped,
                    over.spent && over.skipped >= 1 ? "FAIL as it must" : "CHECK (the control wasn't cut)");
        check(over.spent && over.skipped >= 1 && errors("census budget") == 0,
              "census budget: spent, the passes after it skipped until the next sample frame");
    }
    const int wrongCtrl = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
    std::printf("d3d12 multiview gate F1a control: one-viewport pass, focus pixels wrong=%d doubled=%llu -> %s\n",
                wrongCtrl, static_cast<unsigned long long>(mv::count(mv::kDoubledDraws)),
                wrongCtrl > 0 ? "FAIL as it must" : "CHECK (the control passed)");
    check(wrongCtrl > 0 && mv::count(mv::kDoubledDraws) == 1 + ftDoubled,
          "service: control, a one-viewport pass draws no focus views");
    {
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        focus_textures_gates();
        ftDoubled += mv::count(mv::kDoubledDraws) - d0;
    }
    // Focus textures: two render targets, overlapping draws at different depths, then a read-only depth pass; the eyes
    // and both focus textures compared with a reference worked out at the focus views' own size (run near the end: its
    // pipelines and room would move the absolute counts checked before then).
    auto focus_textures_cases = [&]() {
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        constexpr char kDepthVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, shift.z, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
        constexpr char kTwoPs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct POut { float4 a : SV_Target0; float4 b : SV_Target1; };
POut main(float4 pos : SV_Position) {
    POut o;
    o.a = float4(pos.xy, shift.w, 1.0);
    o.b = float4(pos.yx, shift.w, 2.0);
    return o;
})";
        mv::set_focus_textures(true);
        mv::focus_textures_settle_ms(0);
        const auto dvs = dxil::compile_hlsl(kDepthVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        const auto tps = dxil::compile_hlsl(kTwoPs, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC two = pd;
        two.VS = {dvs.data(), dvs.size()};
        two.PS = {tps.data(), tps.size()};
        two.NumRenderTargets = 2;
        two.RTVFormats[1] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        two.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC ro = two;  // (the read-only depth pass: tested, not written)
        ro.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        const uint64_t twins0 = mv::count(mv::kTwinsMade), flags0 = mv::focus_cull_counts().flagTwins;
        ComPtr<ID3D12PipelineState> twoPso, roPso;
        r.device->CreateGraphicsPipelineState(&two, IID_PPV_ARGS(&twoPso));
        r.device->CreateGraphicsPipelineState(&ro, IID_PPV_ARGS(&roPso));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while ((mv::count(mv::kTwinsMade) < twins0 + 2 || mv::focus_cull_counts().flagTwins < flags0 + 2) &&
               std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const bool twinsMade =
            mv::count(mv::kTwinsMade) >= twins0 + 2 && mv::focus_cull_counts().flagTwins >= flags0 + 2;
        // The second target: another room of the atlas's size; its focus texture made with the set.
        D3D12_RESOURCE_DESC bdesc = colour->GetDesc();
        ComPtr<ID3D12Resource> colourB;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &bdesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&colourB));
        ComPtr<ID3D12DescriptorHeap> rh, dh;
        D3D12_DESCRIPTOR_HEAP_DESC hd2{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
        r.device->CreateDescriptorHeap(&hd2, IID_PPV_ARGS(&rh));
        hd2.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        r.device->CreateDescriptorHeap(&hd2, IID_PPV_ARGS(&dh));
        const UINT rstep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV),
                   dstep = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        D3D12_CPU_DESCRIPTOR_HANDLE rts[2] = {rh->GetCPUDescriptorHandleForHeapStart(),
                                              rh->GetCPUDescriptorHandleForHeapStart()};
        rts[1].ptr += rstep;
        D3D12_CPU_DESCRIPTOR_HANDLE dsvW = dh->GetCPUDescriptorHandleForHeapStart(), dsvR = dsvW;
        dsvR.ptr += dstep;
        D3D12_RENDER_TARGET_VIEW_DESC rv2{};
        rv2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rv2.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        r.device->CreateRenderTargetView(colour.Get(), &rv2, rts[0]);
        r.device->CreateRenderTargetView(colourB.Get(), &rv2, rts[1]);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv2{};
        dv2.Format = DXGI_FORMAT_D32_FLOAT;
        dv2.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        r.device->CreateDepthStencilView(depth.Get(), &dv2, dsvW);
        dv2.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
        r.device->CreateDepthStencilView(depth.Get(), &dv2, dsvR);
        // The squares (clip -0.5..0 moved by dx, dy) at depth z, their pixels tagged `tag`; the last one drawn by the
        // read-only pass.
        struct Sq {
            float dx, dy, z, tag;
        };
        const Sq sq[4] = {{0, 0, 0.6f, 1}, {0.2f, 0.2f, 0.4f, 2}, {-0.2f, 0.15f, 0.8f, 3}, {0.1f, -0.2f, 0.7f, 4}};
        auto pass = [&](bool readOnly) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), twoPso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(2, rts, FALSE, &dsvW);
            r.list->ClearRenderTargetView(rts[0], clear, 0, nullptr);
            r.list->ClearRenderTargetView(rts[1], clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsvW, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            r.list->RSSetScissorRects(2, sc);
            r.list->RSSetViewports(2, v);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
            r.list->IASetVertexBuffers(0, 1, &vbv);
            for (int i = 0; i < 3; ++i) {
                r.list->SetGraphicsRoot32BitConstants(0, 4, &sq[i], 0);
                r.list->DrawInstanced(4, 2, 0, 0);
            }
            if (readOnly) {
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                D3D12_RESOURCE_STATE_DEPTH_READ};
                r.list->ResourceBarrier(1, &b);
                r.list->OMSetRenderTargets(2, rts, FALSE, &dsvR);
                r.list->SetPipelineState(roPso.Get());
                r.list->SetGraphicsRoot32BitConstants(0, 4, &sq[3], 0);
                r.list->DrawInstanced(4, 2, 0, 0);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
            }
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        // The reference at a pixel of eye NDC (nx, ny): the tag and depth left by the draws (the read-only one tested,
        // never written; `noTest`: the control, the depth test left out).
        auto expect = [&](double nx, double ny, bool readOnly, bool noTest, float& depthOut) {
            float tag = -1, z = 1;
            for (int i = 0; i < (readOnly ? 4 : 3); ++i) {
                const bool in = nx > -0.5 + sq[i].dx && nx < sq[i].dx && ny > -0.5 + sq[i].dy && ny < sq[i].dy;
                if (!in || (!noTest && !(sq[i].z < z))) continue;
                tag = sq[i].tag;
                if (i < 3) z = sq[i].z;
            }
            depthOut = z;
            return tag;
        };
        // Wrong pixels of target `t` (0: pos.xy; 1: pos.yx) in an eye atlas slice (focus null) or a focus texture.
        auto wrong_in = [&](const std::vector<float>& px, UINT w, UINT h, const mv::Geometry* f, int t, bool readOnly,
                            bool noTest) {
            int wrong = 0;
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    double nx, ny, ex, ey;
                    if (f) {
                        const int e = x < f->focusW ? 0 : x < 2 * f->focusW ? 1 : -1;
                        if (e < 0 || y >= f->focusH) continue;
                        const double fx = (x - e * f->focusW + 0.5) / f->focusW * 2 - 1,
                                     fy = 1 - (y + 0.5) / f->focusH * 2;
                        nx = f->centre[e][0] + f->box * fx, ny = f->centre[e][1] + f->box * fy;
                        ex = e * kEye + (nx + 1) * kEye / 2, ey = (1 - ny) * kEye / 2;
                    } else {
                        const UINT e = x / kEye;
                        nx = (x - e * kEye + 0.5) / kEye * 2 - 1, ny = 1 - (y + 0.5) / kEye * 2;
                        ex = x + 0.5, ey = y + 0.5;
                    }
                    float z = 1;
                    const float tag = expect(nx, ny, readOnly, noTest, z);
                    const float* c = &px[(size_t(y) * w + x) * 4];
                    const double a = t ? ey : ex, b = t ? ex : ey;
                    const bool ok = tag < 0 ? c[0] == -1.0f
                                            : close_to(c[0], a, 1e-2) && close_to(c[1], b, 1e-2) && c[2] == tag &&
                                                  c[3] == float(t + 1);
                    wrong += ok ? 0 : 1;
                }
            return wrong;
        };
        mv::Geometry big = g;
        big.eyeW = big.eyeH = kEye;
        mv::focus_size(big, 3.0, 0);
        mv::Geometry capped = big;
        mv::frame_from(g, 3.0, 0);
        uint32_t fw = 0, fh = 0;
        mv::focus_textures_size(fw, fh);
        big.focusW = fw, big.focusH = fh, big.capped = false;
        ComPtr<ID3D12Resource> ta = mv::focus_texture_of(colour.Get()), tb = mv::focus_texture_of(colourB.Get()),
                               td2 = mv::focus_texture_of(depth.Get());
        int wrong[2][3] = {{-1, -1, -1}, {-1, -1, -1}}, eyes[2][2] = {{-1, -1}, {-1, -1}}, errs[2] = {-1, -1};
        int ctlCapped = 0, ctlNoTest = 0, ctlReadOnlyIgnored = 0;
        for (int ro2 = 0; ro2 < 2 && ta && tb && td2 && twinsMade; ++ro2) {
            pass(ro2 != 0);
            pass(ro2 != 0);  // (the second recording: every twin bound since the first)
            UINT w = 0, h = 0;
            auto floats = [&](ID3D12Resource* t2, UINT bpp) {
                const std::vector<uint8_t> b = read_sub0(r, t2, D3D12_RESOURCE_STATE_COMMON, bpp, w, h);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                return f;
            };
            const std::vector<float> pa = floats(ta.Get(), 16), pb = floats(tb.Get(), 16), pz = floats(td2.Get(), 4);
            wrong[ro2][0] = wrong_in(pa, w, h, &big, 0, ro2 != 0, false);
            wrong[ro2][1] = wrong_in(pb, w, h, &big, 1, ro2 != 0, false);
            int zWrong = 0;  // (the depth texture: the three written draws' depth, never the read-only one's)
            for (UINT y = 0; y < fh; ++y)
                for (UINT x = 0; x < 2 * fw; ++x) {
                    const int e = x < fw ? 0 : 1;
                    const double fx = (x - e * fw + 0.5) / fw * 2 - 1, fy = 1 - (y + 0.5) / fh * 2;
                    float z = 1;
                    expect(big.centre[e][0] + big.box * fx, big.centre[e][1] + big.box * fy, ro2 != 0, false, z);
                    zWrong += pz[size_t(y) * w + x] == z ? 0 : 1;
                }
            wrong[ro2][2] = zWrong;
            eyes[ro2][0] = wrong_in(read_slice(r, colour.Get(), 0), kAtlasW, kEye, nullptr, 0, ro2 != 0, false);
            eyes[ro2][1] = wrong_in(read_slice(r, colourB.Get(), 0), kAtlasW, kEye, nullptr, 1, ro2 != 0, false);
            errs[ro2] = errors(ro2 ? "focus textures: read-only depth" : "focus textures: two targets, depth test");
            if (ro2) {
                ctlCapped = wrong_in(pa, w, h, &capped, 0, true, false);
                ctlNoTest = wrong_in(pa, w, h, &big, 0, true, true);
                ctlReadOnlyIgnored = wrong_in(pa, w, h, &big, 0, false, false);  // (as if the last draw were left out)
            }
        }
        const bool depthOk = twinsMade && wrong[0][0] == 0 && wrong[0][1] == 0 && wrong[0][2] == 0 && eyes[0][0] == 0 &&
                             eyes[0][1] == 0 && errs[0] == 0;
        const bool roOk = wrong[1][0] == 0 && wrong[1][1] == 0 && wrong[1][2] == 0 && eyes[1][0] == 0 &&
                          eyes[1][1] == 0 && errs[1] == 0;
        std::printf(
            "d3d12 multiview gate focus-textures targets-depth: twins=%d size=%ux%u target0/target1/depth wrong "
            "%d/%d/%d eyes %d/%d errors=%d -> %s\n",
            twinsMade, fw, fh, wrong[0][0], wrong[0][1], wrong[0][2], eyes[0][0], eyes[0][1], errs[0],
            depthOk ? "PASS" : "CHECK (see the numbers)");
        std::printf(
            "d3d12 multiview gate focus-textures read-only-depth: target0/target1/depth wrong %d/%d/%d eyes %d/%d "
            "errors=%d -> %s\n",
            wrong[1][0], wrong[1][1], wrong[1][2], eyes[1][0], eyes[1][1], errs[1], roOk ? "PASS" : "CHECK");
        std::printf(
            "d3d12 multiview gate focus-textures targets-depth control: the capped size %d, no depth test %d, the "
            "read-only draw left out %d wrong -> %s\n",
            ctlCapped, ctlNoTest, ctlReadOnlyIgnored,
            ctlCapped > 0 && ctlNoTest > 0 && ctlReadOnlyIgnored > 0 ? "FAIL as it must" : "CHECK (one matched)");
        check(depthOk && roOk && ctlCapped > 0 && ctlNoTest > 0 && ctlReadOnlyIgnored > 0,
              "focus textures: two render targets, overlapping draws' depth test and a read-only depth pass drawn "
              "into the focus textures at their size, exact; the eyes as drawn");
        {  // The upscaler's path (stage 3) with a set: colour, depth and a second target (as the vectors) copied out of
            // their focus textures at the focus views' size, our image handed back into the colour's focus texture.
            // Controls: the rect at the capped size (slice 1's) reads other pixels; slice 1 isn't handed out.
            mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
            const D3D12_HEAP_PROPERTIES dh2{D3D12_HEAP_TYPE_DEFAULT};
            auto tex = [&](UINT w2, UINT h2, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS fl) {
                ComPtr<ID3D12Resource> t;
                const D3D12_RESOURCE_DESC d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w2, h2, 1, 1, f, {1, 0},
                                            D3D12_TEXTURE_LAYOUT_UNKNOWN,       fl};
                r.device->CreateCommittedResource(&dh2, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&t));
                return t;
            };
            auto floats_of = [&](ID3D12Resource* t2, UINT bpp, UINT& w2, UINT& h2) {
                const std::vector<uint8_t> b = read_sub0(r, t2, D3D12_RESOURCE_STATE_COMMON, bpp, w2, h2);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                return f;
            };
            ID3D12Resource* in[3] = {colour.Get(), depth.Get(), colourB.Get()};
            ID3D12Resource* comps[3] = {ta.Get(), td2.Get(), tb.Get()};
            const UINT bpps[3] = {16, 4, 16};
            const DXGI_FORMAT oursFmt[3] = {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32_FLOAT,
                                            DXGI_FORMAT_R32G32B32A32_FLOAT};
            ComPtr<ID3D12Resource> ours[3][2], ctl = tex(fw, fh, oursFmt[0], D3D12_RESOURCE_FLAG_NONE);
            for (int i = 0; i < 3; ++i)
                for (int e = 0; e < 2; ++e) ours[i][e] = tex(fw, fh, oursFmt[i], D3D12_RESOURCE_FLAG_NONE);
            errors("focus textures: before the upscaler");
            mv::FocusSource src[3]{};
            bool got[3] = {}, keyed = true, sized = true;
            int copied = 0;
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            for (int i = 0; i < 3; ++i) {
                got[i] = mv::focus_source(r.list.Get(), in[i], src[i]);
                keyed = keyed && got[i] && src[i].room == comps[i] && src[i].key == in[i] && src[i].subresource == 0 &&
                        src[i].stateFrom == 1;
                for (int e = 0; e < 2; ++e) {
                    sized = sized && src[i].rect[e][2] == fw && src[i].rect[e][3] == fh &&
                            src[i].rect[e][0] == UINT(e) * fw;
                    copied +=
                        mv::focus_copy(r.list.Get(), src[i], e, ours[i][e].Get(), D3D12_RESOURCE_STATE_COMMON) > 0;
                }
            }
            mv::FocusSource capSrc = src[0];  // (control: eye 1's rect where slice 1 holds it, the capped size)
            capSrc.rect[1][0] = capped.focusW, capSrc.rect[1][2] = capped.focusW, capSrc.rect[1][3] = capped.focusH;
            mv::focus_copy(r.list.Get(), capSrc, 1, ctl.Get(), D3D12_RESOURCE_STATE_COMMON);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            // Each copy against its focus texture at the rect (bounds from the textures read).
            int wrongIn[3] = {}, ctlWrong = 0;
            for (int i = 0; i < 3; ++i) {
                UINT cw = 0, chh = 0;
                const std::vector<float> c = floats_of(comps[i], bpps[i], cw, chh);
                const UINT ch = bpps[i] / 4;
                for (int e = 0; e < 2; ++e) {
                    UINT ow = 0, oh = 0;
                    const std::vector<float> o = floats_of(ours[i][e].Get(), bpps[i], ow, oh);
                    if (ow != fw || oh != fh || c.size() < size_t(cw) * chh * ch) {
                        ++wrongIn[i];
                        continue;
                    }
                    for (UINT y = 0; y < oh && y < chh; ++y)
                        for (UINT x = 0; x < ow && e * fw + x < cw; ++x)
                            for (UINT k = 0; k < ch; ++k)
                                wrongIn[i] +=
                                    o[(size_t(y) * ow + x) * ch + k] != c[(size_t(y) * cw + e * fw + x) * ch + k];
                }
                if (i == 0) {
                    UINT ow = 0, oh = 0;
                    const std::vector<float> o = floats_of(ctl.Get(), 16, ow, oh);
                    for (UINT y = 0; y < oh && y < chh; ++y)
                        for (UINT x = 0; x < ow && fw + x < cw; ++x)
                            ctlWrong += o[(size_t(y) * ow + x) * 4] != c[(size_t(y) * cw + fw + x) * 4];
                }
            }
            // The hand-back: our image (a cleared render target, fw x fh) into eye 1 of the colour's focus texture.
            ComPtr<ID3D12Resource> up = tex(fw, fh, oursFmt[0], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
            ComPtr<ID3D12DescriptorHeap> uh;
            D3D12_DESCRIPTOR_HEAP_DESC uhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&uhd, IID_PPV_ARGS(&uh));
            r.device->CreateRenderTargetView(up.Get(), &rv2, uh->GetCPUDescriptorHandleForHeapStart());
            UINT bw = 0, bh = 0;
            const std::vector<float> before = floats_of(ta.Get(), 16, bw, bh);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER ub{};
            ub.Transition = {up.Get(), 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET};
            r.list->ResourceBarrier(1, &ub);
            const float upv[4] = {7, 8, 9, 10};
            r.list->ClearRenderTargetView(uh->GetCPUDescriptorHandleForHeapStart(), upv, 0, nullptr);
            const int handed =
                mv::focus_hand_back(r.list.Get(), colour.Get(), 1, up.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            std::swap(ub.Transition.StateBefore, ub.Transition.StateAfter);
            r.list->ResourceBarrier(1, &ub);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            UINT aw = 0, ah = 0;
            const std::vector<float> after = floats_of(ta.Get(), 16, aw, ah);
            int handWrong = aw == bw && ah == bh ? 0 : 1, keptWrong = 0;
            for (UINT y = 0; y < ah && !handWrong; ++y)
                for (UINT x = 0; x < aw; ++x)
                    for (int k = 0; k < 4; ++k) {
                        const size_t at = (size_t(y) * aw + x) * 4 + k;
                        if (x >= fw && x < 2 * fw && y < fh)
                            handWrong += after[at] != upv[k];
                        else
                            keptWrong += after[at] != before[at];
                    }
            const int upErr = errors("focus textures: upscaler");
            const bool upOk = keyed && sized && copied == 6 && !wrongIn[0] && !wrongIn[1] && !wrongIn[2] &&
                              handed == 1 && !handWrong && !keptWrong && upErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures upscaler: sources %d%d%d keyed=%d rects %ux%u=%d copied=%d wrong "
                "colour %d depth %d vectors %d, hand-back=%d wrong %d (the rest changed %d), errors=%d -> %s\n",
                got[0], got[1], got[2], keyed, fw, fh, sized, copied, wrongIn[0], wrongIn[1], wrongIn[2], handed,
                handWrong, keptWrong, upErr, upOk ? "PASS" : "CHECK (see the numbers)");
            std::printf(
                "d3d12 multiview gate focus-textures upscaler control: eye 1 read at slice 1's capped rect (%ux%u at "
                "%u), %d wrong -> %s\n",
                capped.focusW, capped.focusH, capped.focusW, ctlWrong, ctlWrong > 0 ? "FAIL as it must" : "CHECK");
            check(upOk && ctlWrong > 0,
                  "focus textures: the upscaler's inputs out of the focus textures at their size, its hand-back in");
            mv::set_stages(0, true);
        }
        {  // Per-eye draws (stage 2): each eye's draw made again into its focus view, in the focus texture.
            mv::set_stages(mv::kStagePost | mv::kStagePerEye, true);
            const auto vs1 =
                dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
            one.VS = {vs1.data(), vs1.size()};
            ComPtr<ID3D12PipelineState> eyePso;
            r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&eyePso));
            auto eyes_pass = [&]() {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), eyePso.Get());
                const float clear[4] = {-1, -1, -1, -1};
                r.list->OMSetRenderTargets(1, &rts[0], FALSE, &dsvW);
                r.list->ClearRenderTargetView(rts[0], clear, 0, nullptr);
                r.list->ClearDepthStencilView(dsvW, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                r.list->SetGraphicsRootSignature(root.Get());
                const float shift[4] = {};
                r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                r.list->IASetVertexBuffers(0, 1, &vbv);
                for (int e = 0; e < 2; ++e) {
                    const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                    const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                    r.list->RSSetViewports(1, &v);
                    r.list->RSSetScissorRects(1, &sc);
                    r.list->DrawInstanced(4, 1, 0, 0);
                }
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            const uint64_t pe0 = mv::count(mv::kPerEyeDoubled);
            for (int f = 0; f < 60 && mv::count(mv::kPerEyeDoubled) == pe0; ++f) {
                eyes_pass();
                mv::frame_from(g, 3.0, 0);
                if (mv::count(mv::kPerEyeDoubled) == pe0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            const uint64_t pe1 = mv::count(mv::kPerEyeDoubled);
            eyes_pass();
            const bool doubled = mv::count(mv::kPerEyeDoubled) == pe1 + 2 && pe1 > pe0;
            UINT w = 0, h = 0;
            int peWrong = -1, peCtl = 0;
            if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(colour.Get())) {
                const std::vector<uint8_t> b = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                std::vector<float> f(b.size() / 4);
                std::memcpy(f.data(), b.data(), b.size());
                peWrong = wrong_focus_in(f, w, h, big);
                peCtl = wrong_focus_in(f, w, h, capped);
            }
            const int peErr = errors("focus textures: per-eye draws");
            const bool peOk = doubled && peWrong == 0 && peErr == 0;
            std::printf(
                "d3d12 multiview gate focus-textures per-eye: made again=%llu focus wrong=%d (%ux%u) errors=%d -> %s\n",
                static_cast<unsigned long long>(mv::count(mv::kPerEyeDoubled) - pe1), peWrong, w, h, peErr,
                peOk ? "PASS" : "CHECK (see the numbers)");
            std::printf("d3d12 multiview gate focus-textures per-eye control: the capped size, %d wrong -> %s\n", peCtl,
                        peCtl > 0 ? "FAIL as it must" : "CHECK (it matched)");
            check(peOk && peCtl > 0, "focus textures: per-eye draws made again into the focus texture at its size");
            mv::set_stages(0, true);
        }
        {  // All or nothing: an upscaler that can't take the focus textures (its texture of a format the focus texture
            // doesn't copy into) refuses them: the next frames draw every focus view in slice 1 at its capped size,
            // said once; another asked size tries them again. Control: the same frame without the refusal keeps them.
            mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
            mv::frame_from(g, 3.0, 0);
            const bool keptBefore = mv::focus_texture_of(colour.Get()) != nullptr;
            const int said0 = log_count("focus textures: off: a reader can't take them");
            ComPtr<ID3D12Resource> bad;
            const D3D12_HEAP_PROPERTIES bh{D3D12_HEAP_TYPE_DEFAULT};
            const D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                         0,
                                         64,
                                         64,
                                         1,
                                         1,
                                         DXGI_FORMAT_R8G8B8A8_UNORM,
                                         {1, 0},
                                         D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                         D3D12_RESOURCE_FLAG_NONE};
            r.device->CreateCommittedResource(&bh, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&bad));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            mv::FocusSource rs{};
            const bool sourced = mv::focus_source(r.list.Get(), colour.Get(), rs);
            const int badCopy = mv::focus_copy(r.list.Get(), rs, 0, bad.Get(), D3D12_RESOURCE_STATE_COMMON);
            r.list->Close();
            mv::frame_from(g, 3.0, 0);
            mv::frame_from(g, 3.0, 0);
            uint32_t rw = 0, rh2 = 0;
            mv::focus_textures_size(rw, rh2);
            const bool dropped = !mv::focus_texture_of(colour.Get()) && rw == 0;
            const int said = log_count("focus textures: off: a reader can't take them") - said0;
            mv::Geometry now{};
            mv::geometry_latest(now);
            const bool cappedWhole = now.capped && !now.companion && now.focusW == capped.focusW;
            mv::frame_from(g, 2.9, 0);  // (another asked size: tried again)
            const bool again = mv::focus_texture_of(colour.Get()) != nullptr;
            const bool rfOk = keptBefore && sourced && badCopy == 0 && dropped && said == 1 && cappedWhole && again;
            std::printf(
                "d3d12 multiview gate focus-textures refused: set before=%d source=%d copy=%d set after=%d (%ux%u) "
                "capped slice 1 whole=%d (%ux%u) its line=%d, another size made again=%d -> %s\n",
                keptBefore, sourced, badCopy, !dropped, rw, rh2, cappedWhole, now.focusW, now.focusH, said, again,
                rfOk ? "PASS" : "CHECK (see the numbers)");
            std::printf("     log: %s\n", log_last("focus textures: off: a reader can't take them").c_str());
            std::printf("d3d12 multiview gate focus-textures refused control: no refusal, the set kept=%d -> %s\n",
                        keptBefore, keptBefore ? "FAIL as it must (no fallback without a refusal)" : "CHECK");
            check(rfOk, "focus textures: an upscaler that can't take them sends every focus view to capped slice 1");
            // A refusal by a list of the old set, in the frame the asked size changes, leaves the new set in use.
            // Control: the epoch check off, the new set refused for the old one's failure.
            auto late_refusal = [&](double from, double to, bool anyEpoch, uint32_t& newW, bool& kept) {
                mv::focus_textures_refuse_any_epoch(anyEpoch);
                mv::frame_from(g, from, 0);
                mv::frame_from(g, from, 0);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);  // (takes the set made for `from`)
                mv::FocusSource os{};
                const bool src = mv::focus_source(r.list.Get(), colour.Get(), os);
                uint32_t ow = 0, oh = 0, nh = 0;
                mv::focus_textures_size(ow, oh);
                mv::frame_from(g, to, 0);  // (a new set at another size)
                mv::focus_textures_size(newW, nh);
                const int c = src ? mv::focus_copy(r.list.Get(), os, 0, bad.Get(), D3D12_RESOURCE_STATE_COMMON) : -1;
                r.list->Close();
                mv::frame_from(g, to, 0);
                mv::frame_from(g, to, 0);
                uint32_t kw = 0, kh = 0;
                mv::focus_textures_size(kw, kh);
                kept = src && c == 0 && newW && newW != ow && kw == newW && mv::focus_texture_of(colour.Get());
                mv::focus_textures_refuse_any_epoch(false);
            };
            const int ign0 = log_count("focus textures: a refusal by a list of set");
            uint32_t lw = 0, cw = 0;
            bool lateKept = false, ctlKept = true;
            late_refusal(3.0, 2.8, false, lw, lateKept);
            const int ignored = log_count("focus textures: a refusal by a list of set") - ign0;
            late_refusal(3.0, 2.7, true, cw, ctlKept);
            mv::frame_from(g, 2.6, 0);  // (the control's refusal let go)
            const bool lateOk = lateKept && ignored >= 1;
            std::printf(
                "d3d12 multiview gate focus-textures late refusal: new set %u wide kept=%d ignored lines=%d -> %s\n",
                lw, lateKept, ignored, lateOk ? "PASS" : "CHECK (see the numbers)");
            std::printf("     log: %s\n", log_last("focus textures: a refusal by a list of set").c_str());
            std::printf(
                "d3d12 multiview gate focus-textures late refusal control: epoch check off, new set %u wide kept=%d -> "
                "%s\n",
                cw, ctlKept, !ctlKept ? "FAIL as it must" : "CHECK (kept without the check)");
            check(lateOk && !ctlKept, "focus textures: a refusal of the old set leaves the new set in use");
            mv::set_stages(0, true);
        }
        mv::set_focus_textures(false);
        mv::focus_textures_settle_ms(500);
        mv::frame_from(g, 1.0, 0);
        ftDoubled += mv::count(mv::kDoubledDraws) - d0;
    };

    // The disk cache: the same shaders again come from it.
    const mv::TwinShaders t = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache);
    check(t.fromCache && !t.vs.empty() && !t.ps.empty(),
          "twin cache: the same pipeline's shaders read back from the disk cache");
    const std::string key = mv::twin_cache_key(pd.VS, pd.PS, 999, 0);
    check(key != mv::twin_cache_key(pd.VS, pd.PS, 998, 0) &&
              key != mv::twin_cache_key(pd.VS, pd.PS, 999, 0, mv::kTwinRewriteVersion + 1) &&
              key != mv::twin_cache_key(pd.VS, D3D12_SHADER_BYTECODE{}, 999, 0),
          "twin cache: the key changes with the options, the rewrite's version and the shaders");
    {   // Texture detail per view: its own cache files (a sidecar says whether the PS carries the bias), the old names
        // unchanged without it; the bias clamped to 0-4 into row 6.y / 6.z.
        const std::string biasKey =
            mv::twin_cache_key(pd.VS, pd.PS, 999, 0, mv::kTwinRewriteVersion, false, false, false, true);
        const mv::TwinShaders b1 = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache, false, false, false, true);
        const mv::TwinShaders b2 = mv::twin_shaders(pd.VS, pd.PS, 999, 0, cache, false, false, false, true);
        float rows[mv::kRows * 4] = {};
        mv::periphery_mip_rows(rows, 9.0f, std::nanf(""));
        const float neg = mv::periphery_mip_clamp(-1.0f);
        const bool ok = biasKey != key && key == mv::twin_cache_key(pd.VS, pd.PS, 999, 0) && b1.why.empty() &&
                        !b1.fromCache && b2.fromCache && b1.biased == b2.biased &&
                        b1.biasedSamples == b2.biasedSamples && b1.biasWhy == b2.biasWhy && rows[25] == 4.0f &&
                        rows[26] == 0.0f && neg == 0.0f;
        std::printf(
            "d3d12 multiview gate periphery-mip cache: key own=%d old kept=%d; made biased=%d samples=%d why=\"%s\"; "
            "cache hit=%d same=%d; rows clamp 9->%.0f NaN->%.0f -1->%.0f -> %s\n",
            biasKey != key, key == mv::twin_cache_key(pd.VS, pd.PS, 999, 0), b1.biased, b1.biasedSamples,
            b1.biasWhy.c_str(), b2.fromCache, b1.biased == b2.biased && b1.biasedSamples == b2.biasedSamples, rows[25],
            rows[26], neg, ok ? "PASS" : "CHECK");
        check(ok, "periphery mip: its own cache files with the bias state beside them; the bias clamped to 0-4");
    }
    int leftovers = 0;
    for (const auto& f : std::filesystem::directory_iterator(cache, ec))
        leftovers += f.path().wstring().find(L".tmp") != std::wstring::npos ? 1 : 0;
    check(leftovers == 0, "twin cache: written whole (no temporary file left)");

    // Lifetimes: a pipeline made again (its twin from the cache) then released lets its twin go; the room texture
    // released drops its record and views.
    {
        ComPtr<ID3D12PipelineState> again;
        r.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&again));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsMade) < 2 && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        uint64_t hitsAgain = 0, missesAgain = 0;
        mv::twin_queue(hitsAgain, missesAgain);
        check(hitsAgain == 1 && missesAgain == 1,
              "twin cache: the same shaders made again are queued as a disk-cache hit (first in the queue)");
        const uint64_t before = mv::count(mv::kTwinsDropped);
        again.Reset();
        check(mv::count(mv::kTwinsMade) == 2 && mv::count(mv::kTwinsFromCache) >= 1 &&
                  mv::count(mv::kTwinsDropped) == before + 1,
              "lifetime: a released game pipeline's twin goes with it");
    }
    // The image's serial: unchanged until the game's passes copy new focus views (the compositor's stale-image rule).
    {
        const uint64_t first = mv::debug_serial();
        ID3D12Resource* again = nullptr;
        D3D12_RESOURCE_STATES againState{};
        mv::debug_image(again, againState);
        const uint64_t same = mv::debug_serial();
        record(true);
        mv::debug_image(again, againState);
        const uint64_t next = mv::debug_serial();
        check(first > 0 && same == first && next > first,
              "debug compose: the image's serial stays without a new pass, and moves with one");
    }
    // The guard in the service: at 99% of the budget (past the guard) the focus views stay on; over the budget itself
    // it sheds (nothing new of ours) and the focus views STAY on, slice 1 right; under 97% for its restore time it
    // restores. Control: the guard at 0, over the budget nothing is shed.
    {
        constexpr uint64_t kMB = 1ull << 20;
        auto frames = [&](double seconds) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
            while (std::chrono::steady_clock::now() < until) {
                mv::frame_from(g, 1.0, 0);
                record(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        };
        mv::vram_guard_reset();
        mv::vram_restore_ms(1500);
        const int shed0 = log_count("memory: over the OS's budget for"), restored0 = log_count("RESTORED:");
        mv::vram_test(9900 * kMB, 10000 * kMB);  // 99%: past the 85% guard (blocks new things only): stays on
        frames(2.5);
        const bool notYet = mv::focus_ready();
        mv::vram_test(10100 * kMB, 10000 * kMB);  // over the budget itself
        frames(0.8);
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        frames(0.3);
        const int shedLines = log_count("memory: over the OS's budget for") - shed0;
        const int overWrong = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        const bool kept = mv::focus_ready() && mv::count(mv::kDoubledDraws) > d0 && overWrong == 0 &&
                          wrong_eyes() == 0 && shedLines == 1;
        mv::vram_test(9500 * kMB, 10000 * kMB);  // 95%: under the lower mark (97%)
        frames(2.0);
        const bool restored = log_count("RESTORED:") - restored0 == 1 && mv::focus_ready();
        mv::set_vram_guard(0);  // the control: over the budget with the guard off
        mv::vram_test(10100 * kMB, 10000 * kMB);
        frames(0.8);
        const int ctlLines = log_count("memory: over the OS's budget for") - shed0 - shedLines;
        mv::set_vram_guard(85);
        mv::vram_test(0, 0);
        mv::vram_restore_ms(0);
        mv::vram_guard_reset();
        std::printf(
            "d3d12 multiview gate vram shed: on_at_99%%_for_2.5s=%d over_budget: shed_lines=%d focus_kept=%d "
            "focus_wrong=%d; restored=%d debug_errors=%d -> %s\n",
            notYet ? 1 : 0, shedLines, kept ? 1 : 0, overWrong, restored ? 1 : 0, errors("vram shed"),
            notYet && kept && restored ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf("     log: %s\n", log_last("memory: over the OS's budget for").c_str());
        std::printf("d3d12 multiview gate vram shed control: the guard 0 over the budget, shed lines=%d -> %s\n",
                    ctlLines, ctlLines == 0 ? "FAIL as it must (nothing shed)" : "CHECK (shed with the guard off)");
        check(notYet && kept && restored && ctlLines == 0,
              "vram guard: in the service, 99% of the budget stays on; over the budget sheds with the focus views "
              "kept (slice 1 right, the eyes right); restored under the lower mark; the guard 0 sheds nothing");
    }
    // The focus image past the guard (session-20261221-160023: a live focus size change at 12185 of 13001 MB, the guard
    // 85%: the new image refused each frame, the area frozen at the old box, still so back at the old size). The image
    // and its copy are the focus views' own: at 95% the first image, a size change live, the size back, and the same
    // while shedding and with ace_multiview_vram_guard_rooms=1 are all composed at their box; the optional kinds stay
    // refused. A creation that fails keeps the old image (the size back shows at once), is asked again every 30 frames
    // (not each frame), said once. Control: the old rule (the image optional) has no image after the size change.
    {
        constexpr uint64_t kMB = 1ull << 20;
        mv::Geometry g2 = g;
        g2.box = 0.25;
        mv::Geometry used2 = g2;
        used2.eyeW = used2.eyeH = kEye;
        mv::focus_size(used2, 1.0, 0);
        // Frames of `gg` until the image answers at its size and box: the frames it took (0: not within `tries`).
        auto shown = [&](const mv::Geometry& gg, const mv::Geometry& size, int tries) {
            for (int i = 0; i < tries; ++i) {
                mv::frame_from(gg, 1.0, 0);
                record(true);
                ID3D12Resource* img = nullptr;
                D3D12_RESOURCE_STATES st{};
                mv::Geometry drawn;
                if (mv::debug_image(img, st) && img && img->GetDesc().Width == 2 * size.focusW &&
                    img->GetDesc().Height == size.focusH && mv::debug_geometry(drawn) && drawn.box == gg.box)
                    return i + 1;
            }
            return 0;
        };
        auto overFor = [&](double seconds) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
            while (std::chrono::steady_clock::now() < until) {
                mv::frame_from(g, 1.0, 0);
                record(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        };
        mv::vram_guard_reset();
        mv::vram_test(9500 * kMB, 10000 * kMB);  // 95%: past the 85% guard, under the budget
        const uint64_t past0 = mv::vram_past(), refused0 = mv::vram_refused();
        const int remade0 = log_count("made for the new focus size");
        mv::focus_image_release();
        const int first = shown(g, used, 3), bigger = shown(g2, used2, 3), back = shown(g, used, 3);
        const int remadeLines = log_count("made for the new focus size") - remade0;
        const bool remadePast =
            log_last("made for the new focus size").find("past the guard: yes") != std::string::npos;
        int optRefused = 0, imageMade = 0;
        mv::vram_kinds(optRefused, imageMade);
        const uint64_t refusedPast = mv::vram_refused() - refused0;
        const bool pastOk = first && bigger && back && mv::vram_past() > past0 && refusedPast == 0 &&
                            remadeLines == 2 && remadePast && optRefused == 3 && imageMade == 2;
        // Over the OS's budget a while (shedding): the same.
        mv::vram_restore_ms(60000);
        mv::vram_test(10100 * kMB, 10000 * kMB);
        overFor(0.8);
        const bool shedding = mv::vram_shedding();
        const int shedBigger = shown(g2, used2, 3), shedBack = shown(g, used, 3);
        int shedOptRefused = 0, shedImageMade = 0;
        mv::vram_kinds(shedOptRefused, shedImageMade);
        mv::vram_test(9500 * kMB, 10000 * kMB);
        mv::vram_guard_reset();
        mv::vram_restore_ms(0);
        const bool shedOk = shedding && shedBigger && shedBack && shedOptRefused == 3 && shedImageMade == 2;
        // ace_multiview_vram_guard_rooms=1: rooms as before, the focus image made past it all the same.
        mv::set_vram_guard_rooms(true);
        const int roomsBigger = shown(g2, used2, 3), roomsBack = shown(g, used, 3);
        mv::set_vram_guard_rooms(false);
        const bool roomsOk = roomsBigger && roomsBack;
        // A creation that fails (a full heap): the eyes alone, asked again every 30 frames (2 failures in 40 frames,
        // not 40), said once; the size back shows the old image at once; the failure over, the new size made.
        const uint32_t failed0 = mv::focus_image_failures();
        const int failLines0 = log_count("not made (out of video memory"),
                  backLines0 = log_count("failure(s): the focus");
        mv::focus_image_fail_next(1000);
        const int failedShown = shown(g2, used2, 40);
        const uint32_t failedTimes = mv::focus_image_failures() - failed0;
        const int failBack = shown(g, used, 1);
        mv::focus_image_fail_next(0);
        const int afterFail = shown(g2, used2, 40), afterBack = shown(g, used, 3);
        const int failLines = log_count("not made (out of video memory") - failLines0;
        const int recoverLines = log_count("failure(s): the focus") - backLines0;
        const bool failOk = !failedShown && failedTimes >= 1 && failedTimes <= 2 && failBack == 1 && afterFail &&
                            afterBack && failLines == 1 && recoverLines == 1;
        // The control: the old rule, the image optional to the guard.
        mv::focus_image_old_rule(true);
        const int ctlBigger = shown(g2, used2, 40);
        mv::focus_image_old_rule(false);
        mv::vram_test(0, 0);
        const int restored = shown(g, used, 3);
        const bool ok = pastOk && shedOk && roomsOk && failOk && restored && errors("focus image past the guard") == 0;
        std::printf(
            "d3d12 multiview gate focus image guard: usage=9500MB budget=10000MB guard=85%% first=%d size_change=%d "
            "(%ux%u box %.2f) back=%d (%ux%u) remade_lines=%d past=%d refused=%llu optional_refused=%d of 3 "
            "image_kinds_made=%d of 2; shedding=%d change=%d back=%d optional_refused=%d; guard_rooms=1 change=%d "
            "back=%d; create fails: shown=%d failures=%u in 40 frames back_at_once=%d after=%d lines=%d+%d -> %s\n",
            first, bigger, 2 * used2.focusW, used2.focusH, g2.box, back, 2 * used.focusW, used.focusH, remadeLines,
            remadePast ? 1 : 0, static_cast<unsigned long long>(refusedPast), optRefused, imageMade, shedding ? 1 : 0,
            shedBigger, shedBack, shedOptRefused, roomsBigger, roomsBack, failedShown, failedTimes, failBack, afterFail,
            failLines, recoverLines, ok ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf("     log: %s\n", log_last("made for the new focus size").c_str());
        std::printf("     log: %s\n", log_last("not made (out of video memory").c_str());
        std::printf(
            "d3d12 multiview gate focus image guard control: the old rule (the focus image optional), size change at "
            "95%%: shown=%d -> %s\n",
            ctlBigger, !ctlBigger ? "FAIL as it must (no image of the new size)" : "CHECK (shown)");
        check(ok && !ctlBigger,
              "vram guard: the focus image is the focus views' own: made past the guard on a live size change, the "
              "size back, while shedding and with guard_rooms=1; a failed creation retried at a bounded rate, the old "
              "size shown at once; the old rule leaves the area without its new image");
    }

    // F1 stage 2, instance doubling through the service: a stereo pipeline with a per-instance element (step rate 1)
    // drawn from StartInstanceLocation 1, directly and by an ExecuteIndirect whose signature sets the game's root
    // constants before its draw, its arguments and count written by a compute pass on the GPU (2 commands at most, the
    // count 1: the second, 7 instances, must not draw).
    {
        constexpr char kInstVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, float2 off : OFFSET, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + off + shift.xy, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
        constexpr char kArgsCs[] = R"(
RWByteAddressBuffer args : register(u0);
RWByteAddressBuffer count : register(u1);
[numthreads(1, 1, 1)] void main() {
    args.Store4(0, uint4(0, 0, 0, 0));
    args.Store4(16, uint4(4, 2, 0, 1));
    args.Store4(48, uint4(0, 0, 0, 0));
    args.Store4(64, uint4(4, 7, 0, 0));
    count.Store(0, 1);
})";
        const auto ivs = dxil::compile_hlsl(kInstVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        const auto acs = dxil::compile_hlsl(kArgsCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        const D3D12_INPUT_ELEMENT_DESC il[2] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"OFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC ipd = pd;
        ipd.VS = {ivs.data(), ivs.size()};
        ipd.InputLayout = {il, 2};
        const uint64_t twins0 = mv::count(mv::kTwinsMade);
        ComPtr<ID3D12PipelineState> ipso;
        r.device->CreateGraphicsPipelineState(&ipd, IID_PPV_ARGS(&ipso));
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsMade) == twins0 && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        // The per-instance data: elements 1 and 2 (the game's two instances from 1) the eyes' offset 0; every other
        // element moves the square (a wrong fetch shows).
        float inst[16];
        for (int i = 0; i < 8; ++i) inst[2 * i] = inst[2 * i + 1] = (i == 1 || i == 2) ? 0.0f : 0.25f;
        ComPtr<ID3D12Resource> ivb, args, cnt;
        D3D12_RESOURCE_DESC ib = bd;
        ib.Width = sizeof(inst);
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ib, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&ivb));
        ivb->Map(0, nullptr, &p);
        std::memcpy(p, inst, sizeof(inst));
        ivb->Unmap(0, nullptr);
        D3D12_RESOURCE_DESC ab = bd;
        ab.Width = 256;
        ab.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&args));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&cnt));
        D3D12_ROOT_PARAMETER up2[2] = {};
        for (UINT i = 0; i < 2; ++i) {
            up2[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            up2[i].Descriptor = {i, 0};
        }
        const std::vector<uint8_t> csBlob = serialize({2, up2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> csRoot;
        r.device->CreateRootSignature(0, csBlob.data(), csBlob.size(), IID_PPV_ARGS(&csRoot));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = csRoot.Get();
        cpd.CS = {acs.data(), acs.size()};
        ComPtr<ID3D12PipelineState> csPso;
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso));
        D3D12_INDIRECT_ARGUMENT_DESC ad[2] = {};
        ad[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        ad[0].Constant = {0, 0, 4};
        ad[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
        const D3D12_COMMAND_SIGNATURE_DESC sd{48, 2, ad, 0};
        ComPtr<ID3D12CommandSignature> sig;
        r.device->CreateCommandSignature(&sd, root.Get(), IID_PPV_ARGS(&sig));
        const mv::IndirectLayout lay = mv::indirect_layout(sd);
        auto draw = [&](bool indirect) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), csPso.Get());
            r.list->SetComputeRootSignature(csRoot.Get());
            r.list->SetComputeRootUnorderedAccessView(0, args->GetGPUVirtualAddress());
            r.list->SetComputeRootUnorderedAccessView(1, cnt->GetGPUVirtualAddress());
            r.list->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Transition = {args.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            b[1].Transition = {cnt.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            r.list->ResourceBarrier(2, b);
            r.list->SetPipelineState(ipso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            const float shift[4] = {0.5f, 0.5f, 0, 0}, zero[4] = {};  // (the signature's constants set 0 again)
            r.list->SetGraphicsRoot32BitConstants(0, 4, indirect ? shift : zero, 0);
            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            r.list->RSSetScissorRects(2, sc);
            r.list->RSSetViewports(2, v);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{vb->GetGPUVirtualAddress(), sizeof(verts), 8},
                                                      {ivb->GetGPUVirtualAddress(), sizeof(inst), 8}};
            r.list->IASetVertexBuffers(0, 2, vbvs);
            if (indirect)
                r.list->ExecuteIndirect(sig.Get(), 2, args.Get(), 0, cnt.Get(), 0);
            else
                r.list->DrawInstanced(4, 2, 0, 1);
            std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
            std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
            r.list->ResourceBarrier(2, b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        // Depth against colour: 0.5 exactly where a copy of the square was drawn, 1 elsewhere (both slices).
        auto depth_wrong = [&](UINT slice, const std::vector<float>& c) {
            const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
            const UINT pitch = kAtlasW * 4;  // (512: 256-aligned)
            D3D12_RESOURCE_DESC rbd = bd;
            rbd.Width = pitch * kEye;
            ComPtr<ID3D12Resource> back;
            r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&back));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_D32_FLOAT, kAtlasW, kEye, 1, pitch};
            D3D12_TEXTURE_COPY_LOCATION src{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            src.SubresourceIndex = slice;
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
            void* mapped = nullptr;
            back->Map(0, nullptr, &mapped);
            const float* z = static_cast<const float*>(mapped);
            int wrong = 0;
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kAtlasW; ++x) {
                    const float d = z[y * kAtlasW + x];
                    wrong += (c[(y * kAtlasW + x) * 4] != -1.0f ? d == 0.5f : d == 1.0f) ? 0 : 1;
                }
            back->Unmap(0, nullptr);
            return wrong;
        };
        struct Seen {
            int eyes, focus, depth0, depth1;
        };
        auto look = [&]() {
            const std::vector<float> s0 = read_slice(r, colour.Get(), 0), s1 = read_slice(r, colour.Get(), 1);
            return Seen{wrong_eyes(), wrong_focus_pixels(s1, used), depth_wrong(0, s0), depth_wrong(1, s1)};
        };
        errors("before doubling");
        const uint64_t d0 = mv::count(mv::kDoubledDraws), i0 = mv::count(mv::kDoubledIndirect);
        draw(false);
        const Seen direct = look();
        const int directErrors = errors("doubled draw");
        draw(true);
        const Seen indirect = look();
        const int indirectErrors = errors("doubled ExecuteIndirect");
        const bool counted = mv::count(mv::kDoubledDraws) == d0 + 1 && mv::count(mv::kDoubledIndirect) == i0 + 1;
        const bool ok = ipso && sig && mv::count(mv::kTwinsMade) > twins0 && lay.kind == 1 &&
                        lay.instanceOffset == 20 && lay.commandBytes == 32 && direct.eyes == 0 && direct.focus == 0 &&
                        direct.depth0 == 0 && direct.depth1 == 0 && indirect.eyes == 0 && indirect.focus == 0 &&
                        indirect.depth0 == 0 && indirect.depth1 == 0 && directErrors == 0 && indirectErrors == 0 &&
                        counted;
        std::printf(
            "d3d12 multiview gate F1 doubling: direct eyes=%d focus=%d depth=%d/%d errors=%d; indirect eyes=%d "
            "focus=%d "
            "depth=%d/%d errors=%d (signature: constants then DRAW at +%u, stride 48, GPU-written args and count); "
            "doubled draws=%llu indirect=%llu -> %s\n",
            direct.eyes, direct.focus, direct.depth0, direct.depth1, directErrors, indirect.eyes, indirect.focus,
            indirect.depth0, indirect.depth1, indirectErrors, lay.instanceOffset - 4,
            static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - d0),
            static_cast<unsigned long long>(mv::count(mv::kDoubledIndirect) - i0),
            ok ? "PASS" : "CHECK (see the FAIL lines)");
        check(ok,
              "doubling: a direct draw and an ExecuteIndirect (GPU-written arguments and count) each draw the eyes "
              "in slice 0 and both focus views in slice 1, colour and depth, no debug layer error");
        // Control: the second draw off (no doubling): the eyes only, the focus check fails.
        mv::set_switches(false, true, false);
        draw(false);
        const Seen offDirect = look();
        draw(true);
        const Seen offIndirect = look();
        mv::set_switches(true, true, false);
        const bool ctrl = offDirect.eyes == 0 && offDirect.focus > 0 && offIndirect.eyes == 0 &&
                          offIndirect.focus > 0 && errors("doubling control") == 0;
        std::printf(
            "d3d12 multiview gate F1 doubling control: no doubling, direct focus wrong=%d, indirect focus wrong=%d "
            "(eyes "
            "%d/%d) -> %s\n",
            offDirect.focus, offIndirect.focus, offDirect.eyes, offIndirect.eyes,
            ctrl ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
        check(ctrl, "doubling control: without doubling the focus views stay empty, the eyes right");
        // The GPU profile's P4 and P5 (each list latches its phase at reset): P4 draws the stereo ExecuteIndirect for
        // the eyes only and still doubles the direct draw; P5 the other way round. The eyes stay right in both.
        {
            auto phase_run = [&](int phase, bool indirect) {
                prof::test_phase(phase);
                const uint64_t dd = mv::count(mv::kDoubledDraws), di = mv::count(mv::kDoubledIndirect);
                draw(indirect);
                prof::test_phase(-1);
                const bool eyesOk = wrong_eyes() == 0;
                return std::pair<uint64_t, bool>{
                    (mv::count(mv::kDoubledDraws) - dd) + (mv::count(mv::kDoubledIndirect) - di), eyesOk};
            };
            const auto p4Ei = phase_run(prof::kP4, true), p4Draw = phase_run(prof::kP4, false);
            const auto p5Ei = phase_run(prof::kP5, true), p5Draw = phase_run(prof::kP5, false);
            const int phaseErrors = errors("GPU profile phases P4/P5");
            const bool phasesOk = p4Ei.first == 0 && p4Draw.first == 1 && p5Ei.first == 1 && p5Draw.first == 0 &&
                                  p4Ei.second && p4Draw.second && p5Ei.second && p5Draw.second && phaseErrors == 0;
            std::printf(
                "d3d12 multiview gate GP phases: P4 doubled ei=%llu draw=%llu, P5 doubled ei=%llu draw=%llu, eyes "
                "right=%d/%d/%d/%d errors=%d -> %s\n",
                static_cast<unsigned long long>(p4Ei.first), static_cast<unsigned long long>(p4Draw.first),
                static_cast<unsigned long long>(p5Ei.first), static_cast<unsigned long long>(p5Draw.first), p4Ei.second,
                p4Draw.second, p5Ei.second, p5Draw.second, phaseErrors,
                phasesOk ? "PASS" : "CHECK (a phase doubled what it must leave to the eyes, or the reverse)");
            check(phasesOk, "gpu profile P4: stereo ExecuteIndirects eyes only, P5: stereo direct draws eyes only");
            // Control: P3 (no split) must double the ExecuteIndirect: P4's "eyes only" fails there.
            const auto ctrlEi = phase_run(prof::kP3, true);
            std::printf(
                "d3d12 multiview gate GP phases control: P3's ExecuteIndirect doubled=%llu (eyes only: %d) -> %s\n",
                static_cast<unsigned long long>(ctrlEi.first), ctrlEi.first == 0,
                ctrlEi.first == 1 ? "FAIL as it must" : "CHECK (P3 left the ExecuteIndirect alone)");
            check(ctrlEi.first == 1, "gpu profile control: without P4 the ExecuteIndirect is doubled");
        }
        mv::frame_from(g, 1.0, 0);  // (the frame that drew them ends: the next one starts whole)
        // Focus culling, stage 1 (compute only): an ACE-shaped visibility list. Its culling shader (the names ACE's
        // reflection holds: visibilityGlobals at 54 root constants, instanceOutputs, perActorLodInstanceCount, stats)
        // keeps an entry in either frustum (or one of the last carProximityCount); a dual-frustum dispatch for the eyes
        // (entries 0-3: inside both focus boxes, straddling the left one's edge, in the eye outside both boxes, out of
        // the eye but kept by car proximity) and a single one (entries 4-7, a "shadow" view); the finalize writes
        // instanceCount = count x 2 into 32-byte commands copied each frame from an upload template, as ACE's.
        {
            constexpr char kCullCs[] = R"(
cbuffer visibilityGlobals : register(b0) {
    column_major float4x4 viewProjectionTransform;
    float3 cameraPosition; float lodDistanceScale;
    uint2 outputInstancesBufferAddress; uint tupleBase; uint statsSlot;
    uint ignoreNearPlaneCulling; float additionalFrustumExtent; uint2 hiZBufferSize;
    column_major float4x4 mainViewProjectionTransform;
    float3 negatedCameraLocation; uint receiverBoundsEnable;
    float currentTimeSec; uint dualFrustumCull; float receiverBoundsMargin; uint receiverBoundsSlot;
    uint carProximityCount; float hiZScreenMarginPixels;
};
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
RWByteAddressBuffer instanceOutputs : register(u0);
RWStructuredBuffer<uint> perActorLodInstanceCount : register(u1);
RWStructuredBuffer<uint> stats : register(u2);
bool inside(float4x4 m, float3 lo, float3 hi) {
    bool l = true, r = true, b = true, t = true, behind = true;
    for (uint c = 0; c < 8; ++c) {
        float3 p = float3((c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z);
        float4 q = mul(m, float4(p, 1));
        l = l && q.x < -q.w; r = r && q.x > q.w; b = b && q.y < -q.w; t = t && q.y > q.w; behind = behind && q.w <= 0;
    }
    return !(l || r || b || t || behind);
}
[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint i = tupleBase + id.x;
    InstanceVisibilityEntry e = visibilityEntries[i];
    bool keep = id.x >= 4 - min(carProximityCount, 4u);
    keep = keep || inside(viewProjectionTransform, e.meshBoundsMin, e.meshBoundsMax);
    keep = keep || (dualFrustumCull != 0 && inside(mainViewProjectionTransform, e.meshBoundsMin, e.meshBoundsMax));
    if (hiZScreenMarginPixels > 1e30 || lodDistanceScale > 1e30) keep = false;
    if (!keep) return;
    uint k;
    InterlockedAdd(perActorLodInstanceCount[i], 1, k);
    instanceOutputs.Store2((i * 4 + k) * 8, asuint((e.meshBoundsMin.xy + e.meshBoundsMax.xy) * 0.5));
    InterlockedAdd(stats[statsSlot], 1);
})";
            constexpr char kFinalizeCs[] = R"(
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
StructuredBuffer<uint> perActorLodInstanceCount : register(t1);
StructuredBuffer<uint> commandRemap : register(t2);
struct IndirectDrawIndexed { uint indexCountPerInstance; uint instanceCount; uint startIndexLocation;
                             int baseVertexLocation; uint startInstanceLocation; };
struct IndirectObjectDrawIndexed { uint2 objectDataAddress; IndirectDrawIndexed args; uint __padCommand; };
RWStructuredBuffer<IndirectObjectDrawIndexed> outputCommands : register(u0);
[numthreads(8, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint c = id.x;
    outputCommands[c].args.instanceCount = perActorLodInstanceCount[commandRemap[c]] * 2 +
                                           (visibilityEntries[0].lodOut > 1e30 ? 1 : 0);
})";
            const auto cullCs = dxil::compile_hlsl(kCullCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
            const auto finCs = dxil::compile_hlsl(kFinalizeCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
            const std::string cullIr = dxil::disassemble(cullCs.data(), cullCs.size());
            const mv::cull::CullShape shape = mv::cull::cull_shape(cullIr);
            const mv::cull::FinalizeShape fshape =
                mv::cull::finalize_shape(dxil::disassemble(finCs.data(), finCs.size()));
            const mv::cull::CullShape noShape = mv::cull::cull_shape(dxil::disassemble(finCs.data(), finCs.size()));
            const bool shapes = shape.found && !shape.hiZ && shape.cbBytes == 216 && shape.viewProj == 0 &&
                                shape.mainViewProj == 112 && shape.dual == 196 && shape.instances.reg == 0 &&
                                shape.counts.reg == 1 && shape.stats.reg == 2 && fshape.found && fshape.stride == 32 &&
                                fshape.instanceCount == 12 && fshape.counts.reg == 1 && !noShape.found;
            std::printf(
                "d3d12 multiview gate FC1 shapes: cull found=%d cb=%u B frustums +%d/+%d dual +%d u%u/u%u/u%u; "
                "finalize "
                "found=%d stride=%u instanceCount +%d; the finalize as a culling found=%d -> %s\n",
                shape.found, shape.cbBytes, shape.viewProj, shape.mainViewProj, shape.dual, shape.instances.reg,
                shape.counts.reg, shape.stats.reg, fshape.found, fshape.stride, fshape.instanceCount, noShape.found,
                shapes ? "PASS" : "CHECK (the reflection's names or offsets)");
            check(shapes, "focus cull: the culling and finalize shaders found by their reflection, offsets from it");
            // The remap's maths: a box at (0.25, -0.25) half 0.5: its corners map to clip -+w (margin 1).
            {
                uint32_t m[16] = {};
                const float one = 1.0f;
                for (int k = 0; k < 4; ++k) std::memcpy(&m[5 * k], &one, 4);  // identity
                const float rmp[4] = {2.0f, 2.0f, -0.5f, 0.5f};
                mv::cull::remap_matrix(m, rmp, 1.0f);
                float v[16];
                std::memcpy(v, m, sizeof(v));
                // clip(x=0.75, y=0.25, w=1) = (2*0.75 - 0.5, 2*0.25 + 0.5) = (1, 1): the box's corner
                const float cx = v[0] * 0.75f + v[4] * 0.25f + v[12], cy = v[1] * 0.75f + v[5] * 0.25f + v[13];
                const bool maths = close_to(cx, 1.0, 1e-6) && close_to(cy, 1.0, 1e-6);
                std::printf("d3d12 multiview gate FC1 remap: corner -> %.3f,%.3f -> %s\n", cx, cy,
                            maths ? "PASS" : "CHECK (the box's corner isn't at the clip edge)");
                check(maths, "focus cull: a frustum remapped to a box puts its corner on the clip edge");
            }
            {  // The guard's reference and the argument fit (pure): 8 commands of 32 B, instanceCount at +4.
                uint8_t cmds[256] = {};
                for (uint32_t c = 0; c < 8; ++c) {
                    const uint32_t n = c + 1;
                    std::memcpy(cmds + c * 32 + 4, &n, 4);
                }
                uint8_t poisoned[256];
                std::memcpy(poisoned, cmds, sizeof(poisoned));
                const uint32_t garbage = 3000000000u;
                std::memcpy(poisoned + 3 * 32 + 4, &garbage, 4);
                const uint64_t bound = mv::cull::instance_bound(1024);
                const uint32_t keptTrips = mv::cull::guard_commands(cmds, sizeof(cmds), 32, 4, bound);
                const uint32_t badTrips = mv::cull::guard_commands(poisoned, sizeof(poisoned), 32, 4, bound);
                bool allZero = true;
                for (uint32_t c = 0; c < 8; ++c) {
                    uint32_t n = 0;
                    std::memcpy(&n, poisoned + c * 32 + 4, 4);
                    allZero = allZero && !n;
                }
                const bool fits = mv::cull::args_fit(0, 8, 32, 20, 256) && mv::cull::args_fit(224, 1, 32, 20, 256) &&
                                  !mv::cull::args_fit(240, 1, 32, 20, 256) && !mv::cull::args_fit(0, 9, 32, 20, 256) &&
                                  !mv::cull::args_fit(0, 2, 16, 20, 4096) && mv::cull::args_fit(4096, 0, 32, 20, 256);
                const bool pure = bound == 256 && keptTrips == 0 && badTrips == 1 && allZero && fits;
                std::printf(
                    "d3d12 multiview gate FC9 guard logic: bound=%llu, counts 1-8 kept=%d, one at %u zeroed all=%d, "
                    "argument fit=%d -> %s\n",
                    static_cast<unsigned long long>(bound), keptTrips == 0 ? 1 : 0, garbage, allZero ? 1 : 0,
                    fits ? 1 : 0, pure ? "PASS" : "CHECK");
                check(pure, "focus cull: the guard's reference zeroes all past the bound, none under; arguments fit");
            }

            // The game's objects: root signatures, pipelines (made with focus culling on: their reflection read),
            // a shader-visible heap big enough for our tail.
            mv::set_focus_cull(1, 1, {-1, false, 0, 0, true});
            auto table = [](D3D12_DESCRIPTOR_RANGE& range, D3D12_DESCRIPTOR_RANGE_TYPE t, UINT reg) {
                range = {t, 1, reg, 0, 0};
                D3D12_ROOT_PARAMETER p{};
                p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                p.DescriptorTable = {1, &range};
                return p;
            };
            D3D12_DESCRIPTOR_RANGE cr[4], fr[4];
            D3D12_ROOT_PARAMETER cp[5] = {};
            cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            cp[0].Constants = {0, 0, 54};
            cp[1] = table(cr[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0);
            cp[2] = table(cr[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0);
            cp[3] = table(cr[2], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1);
            cp[4] = table(cr[3], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2);
            D3D12_ROOT_PARAMETER fp[4] = {
                table(fr[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0), table(fr[1], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1),
                table(fr[2], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2), table(fr[3], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0)};
            const std::vector<uint8_t> cullBlob = serialize({5, cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE}),
                                       finBlob = serialize({4, fp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
            ComPtr<ID3D12RootSignature> cullRoot, finRoot;
            r.device->CreateRootSignature(0, cullBlob.data(), cullBlob.size(), IID_PPV_ARGS(&cullRoot));
            r.device->CreateRootSignature(0, finBlob.data(), finBlob.size(), IID_PPV_ARGS(&finRoot));
            const mv::FocusCullCounts c0 = mv::focus_cull_counts();
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = cullRoot.Get();
            cd.CS = {cullCs.data(), cullCs.size()};
            ComPtr<ID3D12PipelineState> cullPso, finPso;
            r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cullPso));
            cd.pRootSignature = finRoot.Get();
            cd.CS = {finCs.data(), finCs.size()};
            r.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&finPso));
            const auto cullBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while ((mv::focus_cull_counts().cullPipes == c0.cullPipes ||
                    mv::focus_cull_counts().finalizePipes == c0.finalizePipes) &&
                   std::chrono::steady_clock::now() < cullBy)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            mv::set_stages(mv::kStagePost, true);  // (the heap's tail of ours: made with the post stage on)
            ComPtr<ID3D12DescriptorHeap> heap;
            D3D12_DESCRIPTOR_HEAP_DESC vhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
            r.device->CreateDescriptorHeap(&vhd, IID_PPV_ARGS(&heap));
            mv::set_stages(0, true);
            const UINT step = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            auto cpuAt = [&](UINT i) {
                return D3D12_CPU_DESCRIPTOR_HANDLE{heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * step};
            };
            auto gpuAt = [&](UINT i) {
                return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * step};
            };
            // The game's buffers: entries and the templates (upload), instances, counts, commands, stats (default).
            struct Entry {
                float lo[3], lod0, hi[3], lod1;
            };
            const Entry entries[8] = {
                {{-0.1f, -0.1f, 0.4f}, 0, {0.1f, 0.1f, 0.6f}, 0},    // A: inside both focus boxes
                {{-0.7f, -0.1f, 0.4f}, 0, {-0.4f, 0.1f, 0.6f}, 0},   // B: across the left box's edge
                {{-0.95f, 0.8f, 0.4f}, 0, {-0.85f, 0.9f, 0.6f}, 0},  // C: in the eye, outside both boxes
                {{1.5f, 1.5f, 0.4f}, 0, {1.6f, 1.6f, 0.6f}, 0},      // D: out of the eye (car proximity keeps it)
                {{-0.9f, -0.9f, 0.4f}, 0, {0.9f, 0.9f, 0.6f}, 0},    // 4-7: the single-frustum dispatch's
                {{0.2f, 0.2f, 0.4f}, 0, {0.3f, 0.3f, 0.6f}, 0},     {{-0.3f, 0.6f, 0.4f}, 0, {-0.2f, 0.7f, 0.6f}, 0},
                {{0.6f, -0.3f, 0.4f}, 0, {0.7f, -0.2f, 0.6f}, 0}};
            auto buffer = [&](const D3D12_HEAP_PROPERTIES& hp, UINT64 bytes, D3D12_RESOURCE_STATES st, bool uav) {
                D3D12_RESOURCE_DESC d = bd;
                d.Width = bytes;
                d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
                ComPtr<ID3D12Resource> out;
                r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&out));
                return out;
            };
            ComPtr<ID3D12Resource> entryBuf = buffer(up, sizeof(entries), D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   remapBuf = buffer(up, 32, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   templates = buffer(up, 512, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   instances = buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true),
                                   countsBuf = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true),
                                   commands = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true),
                                   statsBuf = buffer(def, 64, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
            {
                void* q = nullptr;
                entryBuf->Map(0, nullptr, &q);
                std::memcpy(q, entries, sizeof(entries));
                entryBuf->Unmap(0, nullptr);
                remapBuf->Map(0, nullptr, &q);
                for (uint32_t i = 0; i < 8; ++i) static_cast<uint32_t*>(q)[i] = i;
                remapBuf->Unmap(0, nullptr);
            }
            uint32_t templateSerial = 0;
            uint64_t objectDataVa = 0;     // (the split's object data: set below; 0 before)
            auto fill_templates = [&]() {  // counts 0 (bytes 0-31), commands at 256 (a serial in their pad)
                void* q = nullptr;
                templates->Map(0, nullptr, &q);
                auto* t = static_cast<uint8_t*>(q);
                std::memset(t, 0, 512);
                ++templateSerial;
                for (uint32_t c = 0; c < 8; ++c) {
                    const uint64_t va = objectDataVa ? objectDataVa : instances->GetGPUVirtualAddress() + c * 32;
                    const uint32_t args[5] = {6, 0, 0, 0, c * 4};  // (startInstanceLocation: entry c's first)
                    std::memcpy(t + 256 + c * 32, &va, 8);
                    std::memcpy(t + 256 + c * 32 + 8, args, 20);
                    std::memcpy(t + 256 + c * 32 + 28, &templateSerial, 4);
                }
                templates->Unmap(0, nullptr);
            };
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Buffer = {0, 8, 32, D3D12_BUFFER_SRV_FLAG_NONE};
                r.device->CreateShaderResourceView(entryBuf.Get(), &sv, cpuAt(0));
                sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                r.device->CreateShaderResourceView(countsBuf.Get(), &sv, cpuAt(4));
                r.device->CreateShaderResourceView(remapBuf.Get(), &sv, cpuAt(5));
                D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Format = DXGI_FORMAT_R32_TYPELESS;
                uv.Buffer.NumElements = 1024 / 4;
                uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                r.device->CreateUnorderedAccessView(instances.Get(), nullptr, &uv, cpuAt(1));
                uv.Format = DXGI_FORMAT_UNKNOWN;
                uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(countsBuf.Get(), nullptr, &uv, cpuAt(2));
                uv.Buffer = {0, 16, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(statsBuf.Get(), nullptr, &uv, cpuAt(3));
                uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(commands.Get(), nullptr, &uv, cpuAt(6));
            }
            // ACE's visibility list, one frame of it.
            // (advance: the frame ends after it; submit false: left closed for the caller to submit)
            auto visibility = [&](bool advance = true, bool submit = true) {
                fill_templates();
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                    r.list->ResourceBarrier(1, &b);
                };
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                r.list->CopyBufferRegion(countsBuf.Get(), 0, templates.Get(), 0, 32);
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                move(commands.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                r.list->CopyBufferRegion(commands.Get(), 0, templates.Get(), 256, 256);
                move(commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                move(instances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                r.list->SetDescriptorHeaps(1, heaps);
                r.list->SetComputeRootSignature(cullRoot.Get());
                r.list->SetPipelineState(cullPso.Get());
                for (UINT t = 0; t < 4; ++t) r.list->SetComputeRootDescriptorTable(t + 1, gpuAt(t));
                uint32_t k[54] = {};
                const float one = 1.0f;
                for (int i = 0; i < 4; ++i) {
                    std::memcpy(&k[5 * i], &one, 4);       // viewProjectionTransform: identity (the left eye)
                    std::memcpy(&k[28 + 5 * i], &one, 4);  // mainViewProjectionTransform (the right eye)
                }
                k[22] = 0;  // tupleBase
                k[23] = 1;  // statsSlot
                k[49] = 1;  // dualFrustumCull
                k[52] = 1;  // carProximityCount
                r.list->SetComputeRoot32BitConstants(0, 54, k, 0);
                r.list->Dispatch(1, 1, 1);
                k[22] = 4, k[23] = 2, k[49] = 0, k[52] = 0;  // the single-frustum view: entries 4-7
                r.list->SetComputeRoot32BitConstants(0, 54, k, 0);
                r.list->Dispatch(1, 1, 1);
                D3D12_RESOURCE_BARRIER ub{};
                ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                ub.UAV.pResource = countsBuf.Get();
                r.list->ResourceBarrier(1, &ub);
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                r.list->SetComputeRootSignature(finRoot.Get());
                r.list->SetPipelineState(finPso.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(0));
                r.list->SetComputeRootDescriptorTable(1, gpuAt(4));
                r.list->SetComputeRootDescriptorTable(2, gpuAt(5));
                r.list->SetComputeRootDescriptorTable(3, gpuAt(6));
                r.list->Dispatch(1, 1, 1);
                move(commands.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                move(instances.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                move(countsBuf.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                r.list->Close();
                if (!submit) return;
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                if (advance) mv::frame_from(g, 1.0, 0);
            };
            struct Seen {
                mv::FocusCullCounts c;
                int errors;
            };
            auto run = [&](uint32_t proof, const mv::FocusCullTest& t, int frames, const char* what) {
                mv::set_focus_cull(1, proof, t);
                for (int f = 0; f < frames; ++f) visibility();
                return Seen{mv::focus_cull_counts(true), errors(what)};
            };
            errors("before focus cull");
            const mv::FocusCullTest plain{-1, false, 0, 0, true};
            // Two frames to learn the buffers (ours made at the game's barriers), then the identity proof.
            const Seen learn = run(1, plain, 2, "focus cull: learning its buffers");
            const uint64_t pass0 = learn.c.proofPass, check0 = learn.c.proofCheck;
            const Seen ident = run(1, plain, 3, "focus cull: proof 1");
            const bool identOk = ident.c.proofPass > pass0 && ident.c.proofCheck == check0 && ident.c.commands == 8 &&
                                 ident.c.equal == 8 && ident.c.dual > learn.c.dual && ident.c.finalizes > 0 &&
                                 ident.c.barriers > 0 && ident.c.copies > 0 && ident.errors == 0 && !ident.c.off;
            std::printf(
                "d3d12 multiview gate FC1 identity: commands=%u equal=%u proofs pass=%llu check=%llu dual=%llu "
                "finalizes=%llu barriers=%llu copies=%llu skipped=%llu errors=%d -> %s\n",
                ident.c.commands, ident.c.equal, static_cast<unsigned long long>(ident.c.proofPass - pass0),
                static_cast<unsigned long long>(ident.c.proofCheck - check0),
                static_cast<unsigned long long>(ident.c.dual), static_cast<unsigned long long>(ident.c.finalizes),
                static_cast<unsigned long long>(ident.c.barriers), static_cast<unsigned long long>(ident.c.copies),
                static_cast<unsigned long long>(ident.c.skipped), ident.errors,
                identOk ? "PASS" : "CHECK (with the game's frustums our commands differ, or the debug layer)");
            check(identOk, "focus cull: with the game's frustums our culled commands equal the game's byte for byte");
            // The focus boxes (margin 1.15): A and B as the game's, C 0, D (car proximity) as the game's, 4-7 too.
            const Seen focusRun = run(2, plain, 2, "focus cull: proof 2");
            auto counts_text = [](const mv::FocusCullCounts& c) {
                std::string t;
                for (size_t i = 0; i < c.ourCounts.size(); ++i)
                    t += (i ? " " : "") + std::to_string(c.ourCounts[i]) + "/" + std::to_string(c.gameCounts[i]);
                return t;
            };
            auto at = [](const std::vector<uint32_t>& v, size_t i) { return i < v.size() ? v[i] : 0xFFFFFFFFu; };
            const bool focusOk =
                focusRun.c.commands == 8 && focusRun.c.greater == 0 && at(focusRun.c.gameCounts, 2) == 2 &&
                at(focusRun.c.ourCounts, 2) == 0 && at(focusRun.c.ourCounts, 0) == 2 &&
                at(focusRun.c.ourCounts, 1) == at(focusRun.c.gameCounts, 1) && at(focusRun.c.gameCounts, 1) == 2 &&
                at(focusRun.c.ourCounts, 3) == 2 && at(focusRun.c.ourCounts, 4) == 2 && focusRun.errors == 0;
            std::printf(
                "d3d12 multiview gate FC1 focus: instanceCount ours/game %s; outside the box %u -> 0, straddling %u "
                "(game %u), greater=%u errors=%d -> %s\n",
                counts_text(focusRun.c).c_str(), at(focusRun.c.gameCounts, 2), at(focusRun.c.ourCounts, 1),
                at(focusRun.c.gameCounts, 1), focusRun.c.greater, focusRun.errors,
                focusOk ? "PASS" : "CHECK (an object outside the box kept, or the straddler lost)");
            check(focusOk,
                  "focus cull: an object outside the focus boxes culled, a straddler kept at the game's count");
            // Stage 2, the split: ACE's draws of the culled objects. A stereo pipeline whose per-instance element (the
            // visible instances' centres, a vertex buffer at the culling's output) steps every 2 instances (the eyes),
            // a root SRV of object data; one ExecuteIndirect a command (32-byte stride: the root SRV's address, then
            // DRAW_INDEXED, then 4 bytes of pad), and one direct indexed draw of entry 5's instance.
            constexpr char kObjVs[] = R"(
ByteAddressBuffer objectData : register(t0);
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, float2 centre : CENTRE, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p * asfloat(objectData.Load(0)) + centre, 0.5, 1.0);
    o.inst = id >> 1;
    o.vp = id & 1;
    return o;
})";
            const auto ovs = dxil::compile_hlsl(kObjVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
            D3D12_ROOT_PARAMETER op{};
            op.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            op.Descriptor = {0, 0};
            const std::vector<uint8_t> objBlob =
                serialize({1, &op, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
            ComPtr<ID3D12RootSignature> objRoot;
            r.device->CreateRootSignature(0, objBlob.data(), objBlob.size(), IID_PPV_ARGS(&objRoot));
            const D3D12_INPUT_ELEMENT_DESC oil[2] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"CENTRE", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 2}};
            D3D12_GRAPHICS_PIPELINE_STATE_DESC opd = pd;
            opd.pRootSignature = objRoot.Get();
            opd.VS = {ovs.data(), ovs.size()};
            opd.InputLayout = {oil, 2};
            opd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            mv::set_focus_cull(2, 0, plain);  // (its focus-flag twin made with its twin: focus culling on)
            const uint64_t twinsBefore = mv::count(mv::kTwinsMade), flagBefore = mv::focus_cull_counts().flagTwins;
            ComPtr<ID3D12PipelineState> objPso;
            r.device->CreateGraphicsPipelineState(&opd, IID_PPV_ARGS(&objPso));
            const auto twinBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (mv::count(mv::kTwinsMade) == twinsBefore && std::chrono::steady_clock::now() < twinBy)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const bool flagMade = mv::focus_cull_counts().flagTwins > flagBefore;
            D3D12_INDIRECT_ARGUMENT_DESC oad[2] = {};
            oad[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
            oad[0].ShaderResourceView.RootParameterIndex = 0;
            oad[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
            const D3D12_COMMAND_SIGNATURE_DESC osd{32, 2, oad, 0};
            ComPtr<ID3D12CommandSignature> osig;
            r.device->CreateCommandSignature(&osd, objRoot.Get(), IID_PPV_ARGS(&osig));
            const float quad[8] = {-0.05f, -0.05f, -0.05f, 0.05f, 0.05f, -0.05f, 0.05f, 0.05f};
            const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
            const float scale[4] = {3.0f, 0, 0, 0};  // (the squares: the culling's bounds, 0.3 wide)
            ComPtr<ID3D12Resource> quadVb = buffer(up, sizeof(quad), D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   quadIb = buffer(up, sizeof(idx), D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                   objData = buffer(up, 256, D3D12_RESOURCE_STATE_GENERIC_READ, false);
            {
                void* q = nullptr;
                quadVb->Map(0, nullptr, &q);
                std::memcpy(q, quad, sizeof(quad));
                quadVb->Unmap(0, nullptr);
                quadIb->Map(0, nullptr, &q);
                std::memcpy(q, idx, sizeof(idx));
                quadIb->Unmap(0, nullptr);
                objData->Map(0, nullptr, &q);
                std::memcpy(q, scale, sizeof(scale));
                objData->Unmap(0, nullptr);
            }
            // The template's objectDataAddress (the object data) and startInstanceLocation (entry c's first instance).
            objectDataVa = objData->GetGPUVirtualAddress();
            // (lst: the list it records into; submit false: left closed for the caller to submit; rectClear: the colour
            // cleared over the left eye only, no draws)
            bool rectClear = false;
            // (ghostFrame: the spray ghost's frame: colour and depth cleared over the left eye only, one draw of no
            // instances: a widened flags pass that writes nothing where its quarter pair didn't reach)
            bool ghostFrame = false;
            auto drawsInto = [&](ID3D12CommandAllocator* alloc, ID3D12GraphicsCommandList* lst, bool submit) {
                alloc->Reset();
                lst->Reset(alloc, objPso.Get());
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {instances.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
                lst->ResourceBarrier(1, &b);
                const float clear[4] = {-1, -1, -1, -1};
                lst->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                const D3D12_RECT pair{0, 0, LONG(kEye), LONG(kEye)};
                const bool rects = rectClear || ghostFrame;
                lst->ClearRenderTargetView(rtv, clear, rects ? 1 : 0, rects ? &pair : nullptr);
                lst->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, ghostFrame ? 1 : 0,
                                           ghostFrame ? &pair : nullptr);
                lst->SetGraphicsRootSignature(objRoot.Get());
                lst->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                lst->RSSetScissorRects(2, sc);
                lst->RSSetViewports(2, v);
                lst->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{quadVb->GetGPUVirtualAddress(), sizeof(quad), 8},
                                                          {instances->GetGPUVirtualAddress(), 1024, 8}};
                lst->IASetVertexBuffers(0, 2, vbvs);
                const D3D12_INDEX_BUFFER_VIEW ibv{quadIb->GetGPUVirtualAddress(), sizeof(idx), DXGI_FORMAT_R16_UINT};
                lst->IASetIndexBuffer(&ibv);
                for (UINT c = 0; c < 4 && !rects; ++c)
                    lst->ExecuteIndirect(osig.Get(), 1, commands.Get(), c * 32, nullptr, 0);
                // (root arguments an ExecuteIndirect set are undefined after it: set again, as a game must)
                lst->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                if (!rects) lst->DrawIndexedInstanced(6, 2, 0, 0, 20);  // (entry 5's instance, a direct stereo draw)
                if (ghostFrame) lst->DrawIndexedInstanced(6, 0, 0, 0, 20);  // (the pass's first draw, drawing nothing)
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                lst->ResourceBarrier(1, &b);
                lst->Close();
                if (!submit) return;
                ID3D12CommandList* lists[] = {lst};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            auto draws = [&]() { drawsInto(r.allocator.Get(), r.list.Get(), true); };
            struct Picture {
                std::vector<float> s0, s1;
                int errors;
            };
            double picDensity = 1.0;  // (the focus textures' case: 3, past what the eye holds)
            auto picture = [&](uint32_t mode, uint32_t proof, const mv::FocusCullTest& t, const char* what) {
                mv::set_focus_cull(mode, proof, t);
                for (int frame = 0; frame < 2; ++frame) {  // (a second frame: the first may still learn)
                    visibility(false);                     // (one frame: its culling, then its draws)
                    draws();
                    mv::frame_from(g, picDensity, 0);
                }
                return Picture{read_slice(r, colour.Get(), 0), read_slice(r, colour.Get(), 1), errors(what)};
            };
            auto differ = [](const std::vector<float>& a, const std::vector<float>& b) {
                int n = 0;
                for (size_t i = 0; i < a.size() && i < b.size(); ++i) n += a[i] != b[i] ? 1 : 0;
                return n + static_cast<int>(a.size() != b.size());
            };
            auto drawn = [](const std::vector<float>& a) {
                int n = 0;
                for (size_t i = 0; i < a.size(); i += 4) n += a[i] != -1.0f ? 1 : 0;
                return n;
            };
            picture(0, 0, plain, "split: warm-up");  // (doubling on, its twins bound once)
            const Picture doubledRoute = picture(0, 0, plain, "split: the doubled route");
            const mv::FocusCullCounts sc0 = mv::focus_cull_counts();
            const Picture split = picture(2, 0, plain, "split: every stereo draw split");
            const mv::FocusCullCounts sc1 = mv::focus_cull_counts();
            const int sd0 = differ(doubledRoute.s0, split.s0), sd1 = differ(doubledRoute.s1, split.s1);
            const bool splitOk = flagMade && sd0 == 0 && sd1 == 0 && drawn(split.s1) > 0 && drawn(split.s0) > 0 &&
                                 sc1.splitIndirect - sc0.splitIndirect == 8 && sc1.splitDraws - sc0.splitDraws == 2 &&
                                 sc1.splitBlocked == sc0.splitBlocked && doubledRoute.errors == 0 && split.errors == 0;
            std::printf(
                "d3d12 multiview gate FC2 split: flag twin=%d; slice 0 differs %d, slice 1 differs %d from the doubled "
                "route (drawn %d/%d px); split ExecuteIndirects=%llu draws=%llu left=%llu; errors=%d/%d -> %s\n",
                flagMade, sd0, sd1, drawn(split.s0), drawn(split.s1),
                static_cast<unsigned long long>(sc1.splitIndirect - sc0.splitIndirect),
                static_cast<unsigned long long>(sc1.splitDraws - sc0.splitDraws),
                static_cast<unsigned long long>(sc1.splitBlocked - sc0.splitBlocked), doubledRoute.errors, split.errors,
                splitOk ? "PASS" : "CHECK (the split's picture differs from the doubled route's)");
            check(splitOk,
                  "focus cull stage 2: every stereo draw split (eyes by the game's pipeline, focus views by its flag "
                  "twin) draws both slices as the doubled route");
            mv::FocusCullTest noFocus = plain;
            noFocus.noFocusDraw = true;
            const Picture holes = picture(2, 0, noFocus, "split control: no focus call");
            const int dh = differ(doubledRoute.s1, holes.s1);
            std::printf("d3d12 multiview gate FC2 split control: the focus call left out, slice 1 differs %d -> %s\n",
                        dh, dh > 0 ? "FAIL as it must" : "CHECK (slice 1 matched without its focus draws)");
            check(dh > 0, "focus cull stage 2 control: without the flag twin's call the focus views stay empty");
            // ACE's flags pass (here every stereo pass taken as one: this atlas is too small for a quarter pair, the
            // widening itself has its own gate). With ace_multiview_flags_eyes_game=1 (no focus culling) its draws are
            // split: the eyes by the game's pipeline, the focus views by the flag twin; both slices as the doubled
            // route. Control: 0, the doubled twin draws them (nothing split). Then the game's clear over the left eye
            // only, no draws: the target cleared whole; control: the rect clear as the game made it keeps last frame's
            // right eye (a widened flags target's right half: older frames' car shapes).
            {
                mv::set_flags_test_all(true);
                mv::set_flags_eyes_game(true);
                const uint64_t f0 = mv::flags_counts().splitDraws;
                const Picture flagsSplit = picture(0, 0, plain, "flags: split");
                const uint64_t f1 = mv::flags_counts().splitDraws;
                mv::set_flags_eyes_game(false);
                const Picture flagsTwin = picture(0, 0, plain, "flags: doubled (control)");
                const uint64_t f2 = mv::flags_counts().splitDraws;
                mv::set_flags_eyes_game(true);
                const int fs0 = differ(doubledRoute.s0, flagsSplit.s0), fs1 = differ(doubledRoute.s1, flagsSplit.s1);
                const bool flagsOk = flagMade && f1 - f0 == 10 && fs0 == 0 && fs1 == 0 && drawn(flagsSplit.s0) > 0 &&
                                     flagsSplit.errors == 0;
                std::printf(
                    "d3d12 multiview gate flags eyes: split draws=%llu of 10; slice 0 differs %d, slice 1 differs %d "
                    "from the doubled route (drawn %d px) errors=%d -> %s\n",
                    static_cast<unsigned long long>(f1 - f0), fs0, fs1, drawn(flagsSplit.s0), flagsSplit.errors,
                    flagsOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags eyes control: ace_multiview_flags_eyes_game=0, split draws=%llu (the "
                    "doubled twin drew them; slice 0 differs %d from the doubled route on WARP) -> %s\n",
                    static_cast<unsigned long long>(f2 - f1), differ(doubledRoute.s0, flagsTwin.s0),
                    f2 == f1 ? "FAIL as it must" : "CHECK (split anyway)");
                check(flagsOk, "flags: a widened flags pass's eyes by the game's pipeline, focus by the flag twin");
                check(f2 == f1, "flags control: off, the doubled twin draws the flags pass");
                auto staleRight = [&](bool wholeClear) {
                    mv::set_flags_rect_clear(wholeClear);
                    picture(0, 0, plain, "flags: drawn");
                    rectClear = true;
                    draws();
                    rectClear = false;
                    mv::frame_from(g, 1.0, 0);
                    const std::vector<float> s0 = read_slice(r, colour.Get(), 0);
                    int right = 0;  // (pixels of the right half not the clear colour)
                    for (size_t i = 0; i < s0.size(); i += 4)
                        right += (i / 4) % kAtlasW >= kEye && s0[i] != -1.0f ? 1 : 0;
                    mv::set_flags_rect_clear(true);
                    return right;
                };
                const uint64_t rc0 = mv::flags_counts().rectClears;
                const int stale = staleRight(true);
                const uint64_t rc1 = mv::flags_counts().rectClears;
                const int staleCtl = staleRight(false);
                std::printf(
                    "d3d12 multiview gate flags rect clear: the left eye's rect cleared, right half left drawn %d px, "
                    "clears widened %llu -> %s\n",
                    stale, static_cast<unsigned long long>(rc1 - rc0), stale == 0 && rc1 > rc0 ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags rect clear control: the rect as the game made it, right half "
                    "left drawn %d px -> %s\n",
                    staleCtl, staleCtl > 0 ? "FAIL as it must" : "CHECK (nothing left: the gate can't tell)");
                check(stale == 0 && rc1 > rc0, "flags: a rect clear of a widened flags target clears the halves too");
                check(staleCtl > 0, "flags control: the game's rect clear alone leaves last frame's right half");
                // The spray ghost's whole clear (ace_multiview_flags_whole_clear): the RTV rect fix off, so only it
                // can clear the halves. A frame clears colour and depth over the left eye only (RTV and DSV rect
                // clears) and draws nothing: with it the flags room and its depth are cleared whole at the pass's
                // first draw (the game's clear values) and the DSV rect clear made whole; control, off: last frame's
                // right half stays (today's code).
                auto ghostRight = [&](bool whole) {
                    mv::set_flags_rect_clear(false);
                    mv::set_flags_fixes(whole, false);
                    picture(0, 0, plain, "flags ghost: drawn");
                    ghostFrame = true;
                    draws();
                    ghostFrame = false;
                    mv::frame_from(g, 1.0, 0);
                    const std::vector<float> s0 = read_slice(r, colour.Get(), 0), s1 = read_slice(r, colour.Get(), 1);
                    int right = 0, slice1 = 0;  // (texels not the clear colour: the right half of slice 0; slice 1)
                    for (size_t i = 0; i < s0.size(); i += 4)
                        right += (i / 4) % kAtlasW >= kEye && s0[i] != -1.0f ? 1 : 0;
                    for (size_t i = 0; i < s1.size(); i += 4) slice1 += s1[i] != -1.0f ? 1 : 0;
                    mv::set_flags_fixes(false, false);
                    mv::set_flags_rect_clear(true);
                    return std::pair<int, int>{right, slice1};
                };
                const mv::GhostCounts gc0 = mv::ghost_counts();
                const std::pair<int, int> ghostFixed = ghostRight(true);
                const mv::GhostCounts gc1 = mv::ghost_counts();
                const std::pair<int, int> ghostCtl = ghostRight(false);
                const mv::GhostCounts gc2 = mv::ghost_counts();
                const int ghostErrors = errors("flags ghost: whole clear");
                const bool ghostOk = ghostFixed.first == 0 && ghostFixed.second == 0 &&
                                     gc1.wholeClears > gc0.wholeClears && gc1.dsvWhole > gc0.dsvWhole &&
                                     ghostErrors == 0;
                std::printf(
                    "d3d12 multiview gate flags whole clear: quarter-area clears and no draw: the right half left "
                    "drawn %d px, slice 1 %d px; whole clears %llu, DSV rect clears made whole %llu, errors=%d -> %s\n",
                    ghostFixed.first, ghostFixed.second,
                    static_cast<unsigned long long>(gc1.wholeClears - gc0.wholeClears),
                    static_cast<unsigned long long>(gc1.dsvWhole - gc0.dsvWhole), ghostErrors,
                    ghostOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags whole clear control: off (today's code), the right half left drawn %d "
                    "px, whole clears %llu -> %s\n",
                    ghostCtl.first, static_cast<unsigned long long>(gc2.wholeClears - gc1.wholeClears),
                    ghostCtl.first > 0 && gc2.wholeClears == gc1.wholeClears
                        ? "FAIL as it must"
                        : "CHECK (nothing left: the gate can't tell)");
                check(ghostOk,
                      "flags whole clear: a widened flags room with a quarter-area clear keeps no older frame");
                check(ghostCtl.first > 0 && gc2.wholeClears == gc1.wholeClears,
                      "flags whole clear control: off, the quarter-area clear leaves last frame's right half");
                // ace_multiview_flags_two_viewports: the flags pass keeps the game's two viewports, the four bound
                // only around its focus draws: both slices as the doubled route. Control: the four not bound around
                // them, the focus views drawn with two viewports: slice 1 differs.
                mv::set_flags_fixes(false, true);
                const mv::GhostCounts tv0 = mv::ghost_counts();
                const Picture twoVp = picture(0, 0, plain, "flags: two viewports");
                const mv::GhostCounts tv1 = mv::ghost_counts();
                mv::set_four_around_test(true);
                const Picture twoVpCtl = picture(0, 0, plain, "flags: two viewports, no four (control)");
                mv::set_four_around_test(false);
                mv::set_flags_fixes(false, false);
                const int tv0d = differ(doubledRoute.s0, twoVp.s0), tv1d = differ(doubledRoute.s1, twoVp.s1);
                const int tvCtl = differ(doubledRoute.s1, twoVpCtl.s1);
                const bool tvOk = tv0d == 0 && tv1d == 0 && drawn(twoVp.s1) > 0 && tv1.twoVpPasses > tv0.twoVpPasses &&
                                  twoVp.errors == 0;
                std::printf(
                    "d3d12 multiview gate flags two viewports: passes %llu; slice 0 differs %d, slice 1 differs %d "
                    "from the doubled route (drawn %d px) errors=%d -> %s\n",
                    static_cast<unsigned long long>(tv1.twoVpPasses - tv0.twoVpPasses), tv0d, tv1d, drawn(twoVp.s1),
                    twoVp.errors, tvOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate flags two viewports control: the four not bound around the focus draws, "
                    "slice 1 differs %d -> %s\n",
                    tvCtl, tvCtl > 0 ? "FAIL as it must" : "CHECK (slice 1 matched without the four)");
                check(tvOk,
                      "flags two viewports: a widened flags pass with the game's two draws both slices as before");
                check(tvCtl > 0, "flags two viewports control: the focus draws need the four bound around them");
                // The ghost probe on (its windows' copies, the scene depth by our copy or compute, its audit): frames
                // of widened flags passes on WARP write nothing of ours into slice 0 of a room, raise no debug error,
                // and the probe takes its copies. Control: a write of ours into slice 0 (as a slice copy would make
                // it) is counted, one into slice 1 isn't.
                {
                    mv::set_ghost_probe(true);
                    const mv::GhostCounts a0 = mv::ghost_counts();
                    int probeErrors = 0;
                    for (int i = 0; i < 12; ++i)
                        probeErrors += picture(0, 0, plain, "flags: the ghost probe on").errors;
                    const mv::GhostCounts a1 = mv::ghost_counts();
                    mv::ghost_audit_test(colour.Get(), 1);  // (slice 1: one mip, two slices)
                    const mv::GhostCounts a2 = mv::ghost_counts();
                    mv::ghost_audit_test(colour.Get(), 0);
                    const mv::GhostCounts a3 = mv::ghost_counts();
                    mv::set_ghost_probe(false);
                    Sleep(300);  // (a window's comparison on its own thread, if one was running)
                    const bool auditOk = a1.slice0Ours == a0.slice0Ours && a1.shots > a0.shots && probeErrors == 0 &&
                                         a2.slice0Ours == a1.slice0Ours;
                    std::printf(
                        "d3d12 multiview gate ghost slice 0 audit WARP: 12 frames with the probe on, our writes to "
                        "slice 0 %llu, the probe's copies %llu, a slice-1 write counted %llu, errors=%d -> %s\n",
                        static_cast<unsigned long long>(a1.slice0Ours - a0.slice0Ours),
                        static_cast<unsigned long long>(a1.shots - a0.shots),
                        static_cast<unsigned long long>(a2.slice0Ours - a1.slice0Ours), probeErrors,
                        auditOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate ghost slice 0 audit WARP control: a write of ours into slice 0, counted "
                        "%llu (the \"none\" verdict) -> %s\n",
                        static_cast<unsigned long long>(a3.slice0Ours - a2.slice0Ours),
                        a3.slice0Ours > a2.slice0Ours ? "FAIL as it must" : "CHECK (not counted: the audit is blind)");
                    check(auditOk, "ghost probe: on WARP, no write of ours into slice 0, its copies taken, no error");
                    check(a3.slice0Ours > a2.slice0Ours, "ghost probe control: a slice-0 write of ours is counted");
                }
                mv::set_flags_test_all(false);
            }
            // A quarter-width stereo pair into a target that isn't a room (4 x 64 px wide: not the atlas's size), set
            // before the target is bound (ACE's order): widened through the hooks to the target's halves, so a draw
            // into viewport 0 covers x 0-127. Control: the switch off (the code before this: a non-room target never
            // widened) leaves viewport 0 at x 0-63.
            {
                constexpr UINT kPlainW = 4 * kEye;
                mv::set_quarter_widen_test(true);
                const uint64_t rooms0 = mv::count(mv::kRoomTextures);
                D3D12_RESOURCE_DESC pdsc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                         0,
                                         kPlainW,
                                         kEye,
                                         1,
                                         1,
                                         DXGI_FORMAT_R32G32B32A32_FLOAT,
                                         {1, 0},
                                         D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
                ComPtr<ID3D12Resource> plainTex;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pdsc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&plainTex));
                const bool notRoom = plainTex && mv::count(mv::kRoomTextures) == rooms0;
                ComPtr<ID3D12DescriptorHeap> prh;
                const D3D12_DESCRIPTOR_HEAP_DESC phd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                r.device->CreateDescriptorHeap(&phd, IID_PPV_ARGS(&prh));
                const D3D12_CPU_DESCRIPTOR_HANDLE prtv = prh->GetCPUDescriptorHandleForHeapStart();
                r.device->CreateRenderTargetView(plainTex.Get(), nullptr, prtv);
                std::string perr;
                const auto pvs =
                    dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &perr);
                const auto pps =
                    dxil::compile_hlsl(kPixel, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &perr);
                D3D12_INPUT_ELEMENT_DESC pl[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
                D3D12_GRAPHICS_PIPELINE_STATE_DESC ppd{};
                ppd.pRootSignature = root.Get();
                ppd.VS = {pvs.data(), pvs.size()};
                ppd.PS = {pps.data(), pps.size()};
                ppd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                ppd.SampleMask = UINT_MAX;
                ppd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                ppd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                ppd.RasterizerState.DepthClipEnable = TRUE;
                ppd.InputLayout = {pl, 1};
                ppd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                ppd.NumRenderTargets = 1;
                ppd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
                ppd.SampleDesc.Count = 1;
                ComPtr<ID3D12PipelineState> ppso;
                r.device->CreateGraphicsPipelineState(&ppd, IID_PPV_ARGS(&ppso));
                const float full[8] = {-1, -1, -1, 1, 1, -1, 1, 1};
                ComPtr<ID3D12Resource> fullVb = buffer(up, sizeof(full), D3D12_RESOURCE_STATE_GENERIC_READ, false);
                {
                    void* q = nullptr;
                    fullVb->Map(0, nullptr, &q);
                    std::memcpy(q, full, sizeof(full));
                    fullVb->Unmap(0, nullptr);
                }
                const UINT ppitch = kPlainW * 16;  // (4096: 256-aligned)
                const D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
                const D3D12_RESOURCE_DESC bdsc{D3D12_RESOURCE_DIMENSION_BUFFER,
                                               0,
                                               UINT64(ppitch) * kEye,
                                               1,
                                               1,
                                               1,
                                               DXGI_FORMAT_UNKNOWN,
                                               {1, 0},
                                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                               D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> pback;
                r.device->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &bdsc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&pback));
                // The pair drawn (viewport 0 only: this pipeline writes no viewport index), then the columns of row 32
                // drawn: [0, 64), [64, 128), [128, 256).
                struct Cols {
                    int a = 0, b = 0, c = 0;
                };
                auto plainDraw = [&]() {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), ppso.Get());
                    const D3D12_VIEWPORT qv[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                                  {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                    const D3D12_RECT qs[2] = {{0, 0, LONG(kEye), LONG(kEye)},
                                              {LONG(kEye), 0, LONG(2 * kEye), LONG(kEye)}};
                    r.list->RSSetViewports(2, qv);  // (before the target: ACE's order)
                    r.list->RSSetScissorRects(2, qs);
                    const float clear[4] = {-1, -1, -1, -1};
                    r.list->OMSetRenderTargets(1, &prtv, FALSE, nullptr);
                    r.list->ClearRenderTargetView(prtv, clear, 0, nullptr);
                    r.list->SetGraphicsRootSignature(root.Get());
                    const float zero[4] = {};
                    r.list->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
                    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                    const D3D12_VERTEX_BUFFER_VIEW fv{fullVb->GetGPUVirtualAddress(), sizeof(full), 8};
                    r.list->IASetVertexBuffers(0, 1, &fv);
                    r.list->DrawInstanced(4, 1, 0, 0);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {plainTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(1, &b);
                    D3D12_TEXTURE_COPY_LOCATION dst{pback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, kPlainW, kEye, 1, ppitch};
                    D3D12_TEXTURE_COPY_LOCATION src{plainTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    r.list->ResourceBarrier(1, &b);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    Cols c;
                    void* p = nullptr;
                    pback->Map(0, nullptr, &p);
                    const float* row = reinterpret_cast<const float*>(static_cast<uint8_t*>(p) + 32 * ppitch);
                    for (UINT x = 0; x < kPlainW; ++x) {
                        const bool on = row[x * 4] != -1.0f;
                        (x < kEye ? c.a : x < 2 * kEye ? c.b : c.c) += on ? 1 : 0;
                    }
                    pback->Unmap(0, nullptr);
                    return c;
                };
                const uint64_t w0 = mv::flags_counts().plainWidened;
                const Cols wide = plainDraw();
                const uint64_t w1 = mv::flags_counts().plainWidened;
                const int wideErrors = errors("flags width plain: widened");
                mv::set_rain_switches(false, true);
                const Cols narrow = plainDraw();
                mv::set_rain_switches(true, true);
                const int narrowErrors = errors("flags width plain: control");
                mv::set_quarter_widen_test(false);
                const bool wideOk = notRoom && wide.a == int(kEye) && wide.b == int(kEye) && wide.c == 0 &&
                                    w1 - w0 == 1 && wideErrors == 0;
                std::printf(
                    "d3d12 multiview gate flags width plain WARP: not a room=%d; viewport 0 drew x 0-63: %d px, "
                    "64-127: %d px, 128-255: %d px; widened pairs %llu; errors=%d -> %s\n",
                    notRoom, wide.a, wide.b, wide.c, static_cast<unsigned long long>(w1 - w0), wideErrors,
                    wideOk ? "PASS" : "CHECK (the pair into a non-room target not widened to its halves)");
                const bool narrowMiss = narrow.a == int(kEye) && narrow.b == 0 && narrowErrors == 0;
                std::printf(
                    "d3d12 multiview gate flags width plain WARP control: widening off, x 0-63: %d px, 64-127: %d px "
                    "-> %s\n",
                    narrow.a, narrow.b, narrowMiss ? "FAIL as it must" : "CHECK (the control drew past the quarter)");
                check(wideOk, "flags width: a quarter pair into a target that isn't a room widened through the hooks");
                check(narrowMiss, "flags width control: off, the pair stays a quarter of the target");
            }
            // Texture detail per view in a split list: the eyes drawn by the focus-flag twin with its flag-0 constants
            // (every stereo draw alike) must give the game's eyes exactly (positions, targets), and the focus views
            // as before; the eye calls counted. (This pipeline's twins carry no bias: the picture is the game's.)
            {
                mv::set_periphery_mip_twins(true);
                mv::set_periphery_mip(1.0f);
                const mv::PeripheryMipCounts m0 = mv::periphery_mip_counts();
                const Picture eyesByTwin = picture(2, 0, plain, "split: the eyes by the flag twin");
                const mv::PeripheryMipCounts m1 = mv::periphery_mip_counts();
                mv::set_periphery_mip_twins(false);
                mv::set_periphery_mip(0.0f);
                const int ed0 = differ(doubledRoute.s0, eyesByTwin.s0), ed1 = differ(doubledRoute.s1, eyesByTwin.s1);
                const uint64_t eyeCalls = m1.eyeDraws - m0.eyeDraws;
                const bool eyesOk =
                    ed0 == 0 && ed1 == 0 && drawn(eyesByTwin.s0) > 0 && eyeCalls == 10 && eyesByTwin.errors == 0;
                std::printf(
                    "d3d12 multiview gate periphery-mip split: eyes by the flag twin calls=%llu; slice 0 differs %d, "
                    "slice 1 differs %d from the doubled route (drawn %d px); errors=%d -> %s\n",
                    static_cast<unsigned long long>(eyeCalls), ed0, ed1, drawn(eyesByTwin.s0), eyesByTwin.errors,
                    eyesOk ? "PASS" : "CHECK (the flag twin's eyes differ from the game's)");
                check(eyesOk, "periphery mip: a split list's eyes drawn by the focus-flag twin match the game's eyes");
                const mv::PeripheryMipCounts m2 = mv::periphery_mip_counts();
                const Picture gameEyes = picture(2, 0, plain, "split: the eyes by the game's pipeline (opt-in off)");
                const uint64_t offCalls = mv::periphery_mip_counts().eyeDraws - m2.eyeDraws;
                std::printf(
                    "d3d12 multiview gate periphery-mip split control: opt-in off, eyes by the flag twin calls=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(offCalls),
                    offCalls == 0 && gameEyes.errors == 0 ? "FAIL as it must" : "CHECK (the twin drew eyes while off)");
                check(offCalls == 0, "periphery mip control: without the opt-in the game's pipeline draws the eyes");
                // The opt-in with the player's detail at 0 (the game's): the eyes by the game's pipeline, as before
                // the opt-in (the flag twin's mask reads and position remap never run in the eyes for nothing).
                // Control: the bias at 1, the eyes by the flag twin.
                mv::set_periphery_mip_twins(true);
                mv::set_periphery_mip(0.0f);
                const mv::PeripheryMipCounts z0 = mv::periphery_mip_counts();
                const Picture zeroBias = picture(2, 0, plain, "split: the opt-in, the bias 0");
                const uint64_t zeroCalls = mv::periphery_mip_counts().eyeDraws - z0.eyeDraws;
                mv::set_periphery_mip(1.0f);
                const mv::PeripheryMipCounts z1 = mv::periphery_mip_counts();
                const Picture oneBias = picture(2, 0, plain, "split: the opt-in, the bias 1");
                const uint64_t oneCalls = mv::periphery_mip_counts().eyeDraws - z1.eyeDraws;
                mv::set_periphery_mip_twins(false);
                mv::set_periphery_mip(0.0f);
                const int zd0 = differ(doubledRoute.s0, zeroBias.s0), zd1 = differ(doubledRoute.s1, zeroBias.s1);
                const bool zeroOk = zeroCalls == 0 && zd0 == 0 && zd1 == 0 && zeroBias.errors == 0;
                std::printf(
                    "d3d12 multiview gate periphery-mip bias 0: the opt-in on, eyes by the flag twin calls=%llu; slice "
                    "0 differs %d, slice 1 differs %d -> %s\n",
                    static_cast<unsigned long long>(zeroCalls), zd0, zd1,
                    zeroOk ? "PASS" : "CHECK (the flag twin drew the eyes with no bias)");
                std::printf(
                    "d3d12 multiview gate periphery-mip bias 0 control: the bias 1, eyes by the flag twin calls=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(oneCalls),
                    oneCalls > 0 && oneBias.errors == 0 ? "FAIL as it must" : "CHECK (no eye drawn by the twin)");
                check(zeroOk && oneCalls > 0,
                      "periphery mip: the eyes of a split list by the game's pipeline unless the bias isn't 0");
            }
            // Stage 3: the split's focus ExecuteIndirects from our culled commands, the visible instances' vertex buffer
            // moved to ours. C (outside both focus boxes) is culled for them and never shows there: both slices as the
            // doubled route's. Control: a margin of 0.5 loses the straddling B from the focus views.
            const mv::FocusCullCounts cc0 = mv::focus_cull_counts();
            const Picture culled = picture(1, 2, plain, "stage 3: the focus views from our culled commands");
            const mv::FocusCullCounts cc1 = mv::focus_cull_counts(true);
            const int cd0 = differ(doubledRoute.s0, culled.s0), cd1 = differ(doubledRoute.s1, culled.s1);
            auto at3 = [](const std::vector<uint32_t>& v, size_t i) { return i < v.size() ? v[i] : 0xFFFFFFFFu; };
            const bool culledOk = cd0 == 0 && cd1 == 0 && drawn(culled.s1) > 0 &&
                                  cc1.splitCulled - cc0.splitCulled == 8 && at3(cc1.ourCounts, 2) == 0 &&
                                  at3(cc1.gameCounts, 2) == 2 && cc1.greater == 0 && culled.errors == 0;
            std::printf(
                "d3d12 multiview gate FC3 culled: slice 0 differs %d, slice 1 differs %d from the doubled route (drawn "
                "%d px in slice 1); focus ExecuteIndirects from our commands=%llu; outside the box ours/game %u/%u; "
                "errors=%d -> %s\n",
                cd0, cd1, drawn(culled.s1), static_cast<unsigned long long>(cc1.splitCulled - cc0.splitCulled),
                at3(cc1.ourCounts, 2), at3(cc1.gameCounts, 2), culled.errors,
                culledOk ? "PASS" : "CHECK (the culled focus views differ, or the culling didn't feed them)");
            check(culledOk,
                  "focus cull stage 3: the focus ExecuteIndirects drawn from our culled commands give both slices as "
                  "the doubled route, the object outside the boxes culled for them");
            mv::FocusCullTest narrowTest = plain;
            narrowTest.margin = 0.5f;
            const Picture lost = picture(1, 2, narrowTest, "stage 3 control: margin 0.5");
            const int ld1 = differ(doubledRoute.s1, lost.s1), ld0 = differ(doubledRoute.s0, lost.s0);
            std::printf("d3d12 multiview gate FC3 culled control margin 0.5: slice 1 differs %d (slice 0 %d) -> %s\n",
                        ld1, ld0,
                        ld1 > 0 && ld0 == 0 ? "FAIL as it must" : "CHECK (the straddler survived half a box)");
            check(ld1 > 0 && ld0 == 0,
                  "focus cull stage 3 control: half a box loses the straddler from the focus views");
            {  // Focus textures (a size past the eye) with focus culling: split lists (mode 2) and the focus
                // ExecuteIndirects from our culled commands (mode 1) into the textures, against the same frame drawn
                // with culling off (every stereo draw split by the textures' own route) at that size.
                mv::set_focus_textures(true);
                mv::focus_textures_settle_ms(0);
                picDensity = 3.0;
                auto tex = [&]() {
                    std::vector<float> f;
                    if (ComPtr<ID3D12Resource> t = mv::focus_texture_of(colour.Get())) {
                        UINT w = 0, h = 0;
                        const std::vector<uint8_t> b = read_sub0(r, t.Get(), D3D12_RESOURCE_STATE_COMMON, 16, w, h);
                        f.resize(b.size() / 4);
                        std::memcpy(f.data(), b.data(), b.size());
                    }
                    return f;
                };
                picture(0, 0, plain, "focus textures, cull: warm-up");
                const Picture refPic = picture(0, 0, plain, "focus textures, cull: off");
                const std::vector<float> ref = tex();
                const mv::FocusCullCounts f0 = mv::focus_cull_counts();
                const Picture splitPic = picture(2, 0, plain, "focus textures, cull: split");
                const std::vector<float> splitTex = tex();
                const mv::FocusCullCounts f1 = mv::focus_cull_counts();
                const Picture culledPic = picture(1, 2, plain, "focus textures, cull: culled");
                const std::vector<float> culledTex = tex();
                const mv::FocusCullCounts f2 = mv::focus_cull_counts(true);
                const Picture lostPic = picture(1, 2, narrowTest, "focus textures, cull: margin 0.5 (control)");
                const std::vector<float> lostTex = tex();
                uint32_t fw = 0, fh = 0;
                mv::focus_textures_size(fw, fh);
                const int sDiff = differ(ref, splitTex), cDiff = differ(ref, culledTex), lDiff = differ(ref, lostTex);
                const int e0 = differ(doubledRoute.s0, refPic.s0) + differ(doubledRoute.s0, splitPic.s0) +
                               differ(doubledRoute.s0, culledPic.s0);
                const int errs = refPic.errors + splitPic.errors + culledPic.errors + lostPic.errors;
                const uint64_t splitN = f1.splitIndirect - f0.splitIndirect, culledN = f2.splitCulled - f1.splitCulled;
                const bool ftOk = fw == 96 && !ref.empty() && drawn(ref) > 0 && sDiff == 0 && cDiff == 0 && e0 == 0 &&
                                  splitN == 8 && culledN == 8 && errs == 0;
                std::printf(
                    "d3d12 multiview gate focus-textures cull: size=%ux%u drawn=%d px; split differs %d, culled "
                    "differs %d from culling off; eyes differ %d; split ExecuteIndirects=%llu culled=%llu errors=%d -> %s\n",
                    fw, fh, drawn(ref), sDiff, cDiff, e0, static_cast<unsigned long long>(splitN),
                    static_cast<unsigned long long>(culledN), errs, ftOk ? "PASS" : "CHECK (see the numbers)");
                std::printf(
                    "d3d12 multiview gate focus-textures cull control: margin 0.5, the texture differs %d -> %s\n",
                    lDiff, lDiff > 0 ? "FAIL as it must" : "CHECK (the straddler survived half a box)");
                check(ftOk && lDiff > 0,
                      "focus textures with focus culling: split lists and culled ExecuteIndirects draw the focus "
                      "textures as culling off does, the eyes as the doubled route");
                picDensity = 1.0;
                mv::set_focus_textures(false);
                mv::focus_textures_settle_ms(500);
                picture(1, 2, plain, "focus textures, cull: off again");
            }
            for (const char* needle : {"focus-flag twin", "the first focus ExecuteIndirect drawn from our culled",
                                       "focus cull split on: last second"})
                std::printf("     log: %s\n", log_last(needle).c_str());
            // The memory guard over the OS's budget sheds focus culling's buffers: culling off, the focus views drawn
            // from the game's commands (both slices as the doubled route), none of ours left; restored, culled again.
            // Buffers made with the guard off (never counted) let go by a later shed leave the count at 0, not
            // wrapped (the log's 17592186044218 MB). Control: a shed with nothing of ours lets go 0 bytes.
            {
                constexpr uint64_t kMB = 1ull << 20;
                mv::set_focus_cull(1, 2, plain);
                auto runFor = [&](double seconds) {
                    const auto until =
                        std::chrono::steady_clock::now() + std::chrono::milliseconds(int(seconds * 1000));
                    while (std::chrono::steady_clock::now() < until) {
                        visibility(false);
                        draws();
                        mv::frame_from(g, 1.0, 0);
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                };
                mv::vram_guard_reset();
                mv::vram_restore_ms(300);
                mv::set_vram_guard(95);
                const uint64_t before = mv::focus_cull_counts().oursBytes;
                mv::vram_test(10100 * kMB, 10000 * kMB);
                runFor(0.8);
                const mv::FocusCullCounts s1 = mv::focus_cull_counts();
                const Picture shedPic = picture(1, 2, plain, "vram shed: culling off");
                const int vd0 = differ(doubledRoute.s0, shedPic.s0), vd1 = differ(doubledRoute.s1, shedPic.s1);
                mv::set_vram_guard(0);  // (restored with the guard off: its buffers made uncounted)
                mv::vram_test(9000 * kMB, 10000 * kMB);
                runFor(0.6);
                const mv::FocusCullCounts r0 = mv::focus_cull_counts();
                const Picture back = picture(1, 2, plain, "vram restored: culled again");
                const mv::FocusCullCounts r1 = mv::focus_cull_counts(true);
                mv::set_vram_guard(95);  // a second shed lets go what was never counted
                mv::vram_test(10100 * kMB, 10000 * kMB);
                runFor(0.8);
                const mv::FocusCullCounts s2 = mv::focus_cull_counts();
                const uint64_t emptyShed = s2.oursBytes;  // (the control: nothing of ours made while shedding)
                mv::vram_test(9000 * kMB, 10000 * kMB);
                runFor(0.6);
                mv::vram_test(0, 0);
                mv::set_vram_guard(85);
                mv::vram_restore_ms(0);
                mv::vram_guard_reset();
                const bool shedOk = before > 0 && s1.shed && s1.oursBytes == 0 && vd0 == 0 && vd1 == 0 &&
                                    shedPic.errors == 0 && !r1.shed && r1.splitCulled > r0.splitCulled &&
                                    back.errors == 0 && s2.shed && s2.vramCull == 0;
                std::printf(
                    "d3d12 multiview gate vram shed culling: ours %llu MB -> %llu MB shed=%d; slice 0 differs %d, "
                    "slice 1 differs %d from the doubled route; restored: culled again %llu; a second shed of "
                    "buffers made uncounted: the guard's count %llu MB -> %s\n",
                    static_cast<unsigned long long>(before >> 20), static_cast<unsigned long long>(s1.oursBytes >> 20),
                    s1.shed ? 1 : 0, vd0, vd1, static_cast<unsigned long long>(r1.splitCulled - r0.splitCulled),
                    static_cast<unsigned long long>(s2.vramCull >> 20), shedOk ? "PASS" : "CHECK (see the counts)");
                std::printf("     log: %s\n", log_last("focus cull: setup").c_str());
                std::printf(
                    "d3d12 multiview gate vram shed culling control: shedding, nothing of ours to let go: %llu B -> "
                    "%s\n",
                    static_cast<unsigned long long>(emptyShed), emptyShed == 0 ? "FAIL as it must" : "CHECK");
                check(shedOk && emptyShed == 0,
                      "vram guard: over the budget focus culling's buffers are let go (the focus views from the game's "
                      "commands, both slices right), made again once restored; the count never wraps");
                run(2, plain, 2, "vram shed: the setups learnt again");  // (the gates below begin from learnt ones)
            }

            // Controls, each must fail its check.
            const Seen narrow = run(2, {-1, false, 0, 0.5f, true}, 2, "focus cull control: margin 0.5");
            const bool narrowFails = at(narrow.c.ourCounts, 1) == 0 && at(narrow.c.gameCounts, 1) == 2;
            std::printf("d3d12 multiview gate FC1 control margin 0.5: straddling %u (game %u) -> %s\n",
                        at(narrow.c.ourCounts, 1), at(narrow.c.gameCounts, 1),
                        narrowFails ? "FAIL as it must" : "CHECK (the straddler survived half a box)");
            check(narrowFails, "focus cull control: a margin of 0.5 loses the straddling object");
            run(1, plain, 1, "focus cull: back to proof 1");
            const Seen noCopy = run(1, {-1, true, 0, 0, true}, 2, "focus cull control: template copy skipped");
            const bool noCopyFails = noCopy.c.equal < noCopy.c.commands && noCopy.errors == 0;
            std::printf("d3d12 multiview gate FC1 control template copy skipped: equal=%u of %u -> %s\n",
                        noCopy.c.equal, noCopy.c.commands,
                        noCopyFails ? "FAIL as it must" : "CHECK (the commands matched without their template)");
            check(noCopyFails, "focus cull control: without the template copy our commands differ");
            const Seen few = run(1, {-1, false, 52, 0, true}, 2, "focus cull control: 52 of 54 constants");
            const bool fewFails = few.c.equal < few.c.commands && at(few.c.ourCounts, 3) == 0;
            std::printf("d3d12 multiview gate FC1 control 52 of 54 constants: equal=%u of %u, car proximity %u -> %s\n",
                        few.c.equal, few.c.commands, at(few.c.ourCounts, 3),
                        fewFails ? "FAIL as it must" : "CHECK (the last two constants made no difference)");
            check(fewFails, "focus cull control: only 52 of the 54 constants changes the commands");
            run(1, plain, 1, "focus cull: back to proof 1");
            errors("focus cull: before the barrier control");
            const Seen gap = run(1, {1, false, 0, 0, true}, 1, "focus cull control: a mirrored barrier left out");
            std::printf("d3d12 multiview gate FC1 control a mirrored barrier left out: debug errors=%d -> %s\n",
                        gap.errors, gap.errors > 0 ? "FAIL as it must" : "CHECK (the debug layer saw nothing)");
            check(gap.errors > 0, "focus cull control: one mirrored barrier left out is a debug layer error");
            // A followed buffer let go by the game and replaced by a bigger one (a track load): ours holds the old one
            // (its address can't come back as another buffer while we compare against it), a copy into the new one
            // before its culling isn't made into ours, and the next frames follow the new one, the proof whole again.
            {
                run(1, plain, 1, "focus cull: before the replacement");
                ID3D12Resource* oldRaw = countsBuf.Get();
                oldRaw->AddRef();
                const ULONG refs = oldRaw->Release();  // (the test's and ours)
                countsBuf = buffer(def, 4096, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                r.device->CreateUnorderedAccessView(countsBuf.Get(), nullptr, &uv, cpuAt(2));
                D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                r.device->CreateShaderResourceView(countsBuf.Get(), &sv, cpuAt(4));
                const uint64_t copies0 = mv::focus_cull_counts().copies;
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {countsBuf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
                r.list->ResourceBarrier(1, &b);
                r.list->CopyBufferRegion(countsBuf.Get(), 1024, templates.Get(), 0, 256);  // (past the old 256 B)
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                const uint64_t copiesBig = mv::focus_cull_counts().copies - copies0;
                const int bigErrors = errors("focus cull: a copy into the replacement");
                const mv::FocusCullCounts before = mv::focus_cull_counts();
                const Seen again = run(1, plain, 3, "focus cull: the replacement followed");
                const bool replaced = refs >= 2 && copiesBig == 0 && bigErrors == 0 && again.errors == 0 &&
                                      again.c.refollows > before.refollows && again.c.proofPass > before.proofPass &&
                                      again.c.equal == again.c.commands && again.c.commands == 8 && !again.c.off;
                std::printf(
                    "d3d12 multiview gate FC4 replaced buffer: held refs=%lu, copy into the new one made into "
                    "ours=%llu "
                    "errors=%d; followed again (refollows %llu), identity equal=%u of %u, errors=%d -> %s\n",
                    refs, static_cast<unsigned long long>(copiesBig), bigErrors,
                    static_cast<unsigned long long>(again.c.refollows), again.c.equal, again.c.commands, again.errors,
                    replaced ? "PASS" : "CHECK (the old buffer not held, a copy made, or the new one not followed)");
                check(
                    replaced,
                    "focus cull: a followed buffer the game replaces is held until followed again; nothing of the new "
                    "one is copied into ours before");
            }
            // A culling shader with a UAV beyond its three: refused (our dispatch would write the game's buffer).
            {
                std::string extra = kCullCs;
                extra.replace(
                    extra.find("RWStructuredBuffer<uint> stats : register(u2);"),
                    std::strlen("RWStructuredBuffer<uint> stats : register(u2);"),
                    "RWStructuredBuffer<uint> stats : register(u2);\nRWByteAddressBuffer debugOut : register(u3);");
                extra.replace(extra.find("    InterlockedAdd(stats[statsSlot], 1);"),
                              std::strlen("    InterlockedAdd(stats[statsSlot], 1);"),
                              "    InterlockedAdd(stats[statsSlot], 1);\n    debugOut.Store(i * 4, 1);");
                const auto ecs = dxil::compile_hlsl(extra, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const mv::cull::CullShape es = mv::cull::cull_shape(dxil::disassemble(ecs.data(), ecs.size()));
                const bool refused = !ecs.empty() && !es.found && es.why.find("debugOut") != std::string::npos;
                std::printf("d3d12 multiview gate FC4 extra UAV: found=%d why=\"%s\" -> %s\n", es.found, es.why.c_str(),
                            refused ? "PASS" : "CHECK (a culling with another UAV taken)");
                check(refused, "focus cull: a culling shader with a UAV beyond its three is refused");
            }
            // An enhanced barrier on a followed buffer: focus culling off (ours can't follow it). Control: the legacy
            // barriers of a frame leave it on.
            {
                D3D12_FEATURE_DATA_D3D12_OPTIONS12 o12{};
                ComPtr<ID3D12GraphicsCommandList7> l7;
                const bool enhanced =
                    SUCCEEDED(r.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &o12, sizeof(o12))) &&
                    o12.EnhancedBarriersSupported && SUCCEEDED(r.list.As(&l7));
                const Seen legacy = run(1, plain, 1, "focus cull: legacy barriers");
                if (!enhanced) {
                    std::printf("d3d12 multiview gate FC4 enhanced barrier: not supported on this device -> SKIP\n");
                } else {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    D3D12_BUFFER_BARRIER bb{D3D12_BARRIER_SYNC_NONE,
                                            D3D12_BARRIER_SYNC_NONE,
                                            D3D12_BARRIER_ACCESS_NO_ACCESS,
                                            D3D12_BARRIER_ACCESS_NO_ACCESS,
                                            countsBuf.Get(),
                                            0,
                                            UINT64_MAX};
                    D3D12_BARRIER_GROUP group{};
                    group.Type = D3D12_BARRIER_TYPE_BUFFER;
                    group.NumBarriers = 1;
                    group.pBufferBarriers = &bb;
                    l7->Barrier(1, &group);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    errors("focus cull: an enhanced barrier");
                    const bool off = mv::focus_cull_counts().off;
                    std::printf("d3d12 multiview gate FC4 enhanced barrier: off=%d -> %s\n", off,
                                off ? "PASS" : "CHECK (ours left to follow a barrier it can't)");
                    check(off, "focus cull: an enhanced barrier on a followed buffer turns it off");
                }
                std::printf("d3d12 multiview gate FC4 enhanced barrier control: legacy barriers only, off=%d -> %s\n",
                            legacy.c.off, !legacy.c.off ? "FAIL as it must" : "CHECK (off without one)");
                check(!legacy.c.off, "focus cull control: legacy barriers leave it on");
            }
            // The guard on our culled commands: our first command's instanceCount written past the visible
            // instances' capacity (1024 B: 256 instances) after our finalize, as a stale or foreign buffer would hold
            // it. Every instanceCount of ours zeroed on the GPU, counted, the setup refused (its focus draws from the
            // game's commands). Control: the guard with no bound, ours keep the value. Then the setup let go (idle),
            // so the gates after start from a fresh one.
            {
                constexpr uint32_t kPoison = 0x40000000u;
                mv::FocusCullTest poisoned = plain;
                poisoned.guardPoison = kPoison;
                mv::FocusCullTest unbounded = poisoned;
                unbounded.noGuard = true;
                const Seen ctl = run(2, unbounded, 2, "focus cull: the guard's control");
                const bool ctlKept = !ctl.c.ourCounts.empty() && ctl.c.ourCounts[0] == kPoison;
                const Seen guarded = run(2, poisoned, 2, "focus cull: the guard");
                const bool zeroed =
                    !guarded.c.ourCounts.empty() &&
                    std::all_of(guarded.c.ourCounts.begin(), guarded.c.ourCounts.end(), [](uint32_t n) { return !n; });
                const bool guardOk = guarded.c.guardRuns > ctl.c.guardRuns && guarded.c.guardTrips > ctl.c.guardTrips &&
                                     guarded.c.guardRefused > ctl.c.guardRefused && zeroed && guarded.errors == 0 &&
                                     ctl.errors == 0 && !guarded.c.off;
                std::printf(
                    "d3d12 multiview gate FC9 guard: instanceCount 0x%x past 256 instances: runs=%llu trips=%llu "
                    "refused=%llu ours zeroed=%d (sum %llu, game %llu) errors=%d -> %s\n",
                    kPoison, static_cast<unsigned long long>(guarded.c.guardRuns - ctl.c.guardRuns),
                    static_cast<unsigned long long>(guarded.c.guardTrips - ctl.c.guardTrips),
                    static_cast<unsigned long long>(guarded.c.guardRefused - ctl.c.guardRefused), zeroed ? 1 : 0,
                    static_cast<unsigned long long>(guarded.c.ourInstances),
                    static_cast<unsigned long long>(guarded.c.gameInstances), guarded.errors,
                    guardOk ? "PASS" : "CHECK (not zeroed, not counted or the setup not refused)");
                std::printf("d3d12 multiview gate FC9 guard control: no bound, ours[0]=0x%x (sum %llu) -> %s\n",
                            ctl.c.ourCounts.empty() ? 0u : ctl.c.ourCounts[0],
                            static_cast<unsigned long long>(ctl.c.ourInstances),
                            ctlKept ? "FAIL as it must" : "CHECK (the value didn't reach ours: the gate can't tell)");
                check(guardOk,
                      "focus cull: an instanceCount of ours past the visible instances' capacity zeroes our commands "
                      "and refuses the setup");
                check(ctlKept, "focus cull control: with no bound the guard leaves the value in our commands");
                mv::FocusCullTest idle = plain;
                idle.idleFrames = 2;
                mv::set_focus_cull(1, 1, idle);
                for (int f = 0; f < 6; ++f) mv::frame_from(g, 1.0, 0);
                const mv::FocusCullCounts after = mv::focus_cull_counts(true);
                std::printf("d3d12 multiview gate FC9 guard: the refused setup let go after idle frames, setups=%llu\n",
                            static_cast<unsigned long long>(after.setups));
                check(after.setups == 0, "focus cull: the guard's refused setup let go for the gates after");
            }
            // Two culling setups in one frame, interleaved (ACE: two buffer sets, frames in flight, and more views): a
            // second set of visible instances, counts and commands, its culling and finalize between the first's. Each
            // is followed as its own setup with its own buffers of ours, neither replaces the other, both proofs pass.
            // Then the second unused for a few frames is let go; made again past the bytes cap it isn't culled (said),
            // the first still is, and focus culling stays on.
            {
                ComPtr<ID3D12Resource> instancesB =
                                           buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true),
                                       countsB = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true),
                                       commandsB = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.NumElements = 1024 / 4;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    r.device->CreateUnorderedAccessView(instancesB.Get(), nullptr, &uv, cpuAt(9));
                    uv.Format = DXGI_FORMAT_UNKNOWN;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(countsB.Get(), nullptr, &uv, cpuAt(10));
                    uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(commandsB.Get(), nullptr, &uv, cpuAt(14));
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(countsB.Get(), &sv, cpuAt(12));
                }
                struct Set {
                    ID3D12Resource *instances, *counts, *commands;
                    UINT inst, cnt, cntSrv, cmd;
                };
                const Set sets[2] = {{instances.Get(), countsBuf.Get(), commands.Get(), 1, 2, 4, 6},
                                     {instancesB.Get(), countsB.Get(), commandsB.Get(), 9, 10, 12, 14}};
                auto both = [&](bool withB) {
                    fill_templates();
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                        r.list->ResourceBarrier(1, &b);
                    };
                    const UINT n = withB ? 2 : 1;
                    for (UINT k = 0; k < n; ++k) {
                        const Set& st = sets[k];
                        move(st.counts, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(st.counts, 0, templates.Get(), 0, 32);
                        move(st.counts, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        move(st.commands, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(st.commands, 0, templates.Get(), 256, 256);
                        move(st.commands, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        move(st.instances, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    r.list->SetDescriptorHeaps(1, heaps);
                    r.list->SetComputeRootSignature(cullRoot.Get());
                    r.list->SetPipelineState(cullPso.Get());
                    uint32_t k54[54] = {};
                    const float one = 1.0f;
                    for (int i = 0; i < 4; ++i) {
                        std::memcpy(&k54[5 * i], &one, 4);
                        std::memcpy(&k54[28 + 5 * i], &one, 4);
                    }
                    k54[23] = 1, k54[49] = 1, k54[52] = 1;
                    for (UINT k = 0; k < n; ++k) {  // (the cullings one after the other: A's, then B's)
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(0));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(sets[k].inst));
                        r.list->SetComputeRootDescriptorTable(3, gpuAt(sets[k].cnt));
                        r.list->SetComputeRootDescriptorTable(4, gpuAt(3));
                        r.list->SetComputeRoot32BitConstants(0, 54, k54, 0);
                        r.list->Dispatch(1, 1, 1);
                    }
                    for (UINT k = 0; k < n; ++k) {
                        D3D12_RESOURCE_BARRIER ub{};
                        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        ub.UAV.pResource = sets[k].counts;
                        r.list->ResourceBarrier(1, &ub);
                        move(sets[k].counts, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }
                    r.list->SetComputeRootSignature(finRoot.Get());
                    r.list->SetPipelineState(finPso.Get());
                    for (UINT k = 0; k < n; ++k) {  // (the finalizes, B's first: interleaved)
                        const Set& st = sets[n - 1 - k];
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(0));
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(st.cntSrv));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(5));
                        r.list->SetComputeRootDescriptorTable(3, gpuAt(st.cmd));
                        r.list->Dispatch(1, 1, 1);
                    }
                    for (UINT k = 0; k < n; ++k) {
                        const Set& st = sets[k];
                        move(st.commands, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                        move(st.instances, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                        move(st.counts, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                };
                auto frames_of = [&](bool withB, int nFrames, const mv::FocusCullTest& t, const char* what) {
                    mv::set_focus_cull(1, 1, t);
                    for (int i = 0; i < nFrames; ++i) both(withB);
                    return Seen{mv::focus_cull_counts(true), errors(what)};
                };
                const mv::FocusCullCounts s0 = mv::focus_cull_counts(true);
                const Seen two = frames_of(true, 4, plain, "focus cull: two setups in one frame");
                const bool twoOk = two.c.setups == 2 && two.c.proofPass >= s0.proofPass + 4 &&
                                   two.c.proofCheck == s0.proofCheck && two.c.refollows == s0.refollows &&
                                   two.errors == 0 && !two.c.off && two.c.setupsRefused == s0.setupsRefused;
                std::printf(
                    "d3d12 multiview gate FC5 two setups: followed=%llu not_culled=%llu proofs pass=%llu check=%llu "
                    "refollows=%llu errors=%d off=%d -> %s\n",
                    static_cast<unsigned long long>(two.c.setups),
                    static_cast<unsigned long long>(two.c.setupsRefused - s0.setupsRefused),
                    static_cast<unsigned long long>(two.c.proofPass - s0.proofPass),
                    static_cast<unsigned long long>(two.c.proofCheck - s0.proofCheck),
                    static_cast<unsigned long long>(two.c.refollows - s0.refollows), two.errors, two.c.off,
                    twoOk ? "PASS" : "CHECK (a setup replaced the other, a proof failed, or it went off)");
                check(twoOk,
                      "focus cull: two culling setups in one frame are each followed with buffers of their own, both "
                      "proofs equal, nothing replaced");
                mv::FocusCullTest idle = plain;
                idle.idleFrames = 3;
                const Seen alone = frames_of(false, 6, idle, "focus cull: the second setup unused");
                const bool letGo = alone.c.setups == 1 && alone.c.setupsLetGo > two.c.setupsLetGo && alone.errors == 0;
                std::printf("d3d12 multiview gate FC5 idle: setups=%llu let go=%llu errors=%d -> %s\n",
                            static_cast<unsigned long long>(alone.c.setups),
                            static_cast<unsigned long long>(alone.c.setupsLetGo - two.c.setupsLetGo), alone.errors,
                            letGo ? "PASS" : "CHECK (an unused setup kept)");
                check(letGo, "focus cull: a setup unused for its frames is let go");
                mv::FocusCullTest capped = plain;
                capped.mostBytes = 2048;  // (the first's buffers of ours fit; a second set's visible instances don't)
                const Seen cap = frames_of(true, 3, capped, "focus cull: the second setup past the cap");
                const bool capOk = cap.c.setups == 2 && cap.c.setupsRefused == alone.c.setupsRefused + 1 &&
                                   cap.c.proofPass > alone.c.proofPass && cap.c.proofCheck == alone.c.proofCheck &&
                                   !cap.c.off && cap.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC5 cap: setups=%llu not culled=%llu first's proofs pass=%llu check=%llu "
                    "off=%d errors=%d -> %s\n",
                    static_cast<unsigned long long>(cap.c.setups),
                    static_cast<unsigned long long>(cap.c.setupsRefused - alone.c.setupsRefused),
                    static_cast<unsigned long long>(cap.c.proofPass - alone.c.proofPass),
                    static_cast<unsigned long long>(cap.c.proofCheck - alone.c.proofCheck), cap.c.off, cap.errors,
                    capOk ? "PASS" : "CHECK (past the cap: off, or the first not culled)");
                check(capOk, "focus cull: a setup past the bytes cap isn't culled; the others are, and it stays on");
                std::printf(
                    "d3d12 multiview gate FC5 cap control: the same frames under no cap, not culled=%llu -> %s\n",
                    static_cast<unsigned long long>(two.c.setupsRefused - s0.setupsRefused),
                    two.c.setupsRefused == s0.setupsRefused ? "FAIL as it must" : "CHECK (refused without a cap)");
                check(two.c.setupsRefused == s0.setupsRefused, "focus cull control: without the cap both are culled");
                for (const char* needle : {"focus cull: setup 2:", "NOT culled (our", "let go ("})
                    std::printf("     log: %s\n", log_last(needle).c_str());
            }
            // ACE's order: a frame's draw list recorded before its culling list (another thread), both submitted in
            // one call, the culling's first. At the draws' recording our last finalize is the last frame's; on the GPU
            // the culling runs first, ours right after the game's: the focus draws read this frame's culling from ours,
            // as the game's draws read the game's. Every focus ExecuteIndirect of the culling's commands from ours, no
            // violation, both slices as the doubled route. Control: the culling not made again in that frame (our
            // finalize not whole): the submission finds the draws' read a violation, the setup not culled from there.
            {
                ComPtr<ID3D12CommandAllocator> alloc2;
                ComPtr<ID3D12GraphicsCommandList> list2;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc2));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc2.Get(), nullptr,
                                            IID_PPV_ARGS(&list2));
                list2->Close();
                auto ace_frame = [&]() {
                    drawsInto(alloc2.Get(), list2.Get(), false);  // (recorded first)
                    visibility(false, false);
                    ID3D12CommandList* both[] = {r.list.Get(), list2.Get()};  // (the culling's list first)
                    r.queue->ExecuteCommandLists(2, both);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                };
                mv::set_focus_cull(1, 2, plain);
                visibility(false);  // (a whole finalize of ours to start from, as the frame before)
                draws();
                mv::frame_from(g, 1.0, 0);
                const mv::FocusCullCounts o0 = mv::focus_cull_counts(true);
                for (int i = 0; i < 3; ++i) ace_frame();
                const mv::FocusCullCounts o1 = mv::focus_cull_counts(true);
                const std::vector<float> a0 = read_slice(r, colour.Get(), 0), a1 = read_slice(r, colour.Get(), 1);
                const int orderErrors = errors("focus cull: ACE's recording order");
                const uint64_t fromOurs = o1.splitCulled - o0.splitCulled;
                uint64_t leftN = 0;
                for (int i = 0; i < mv::kLefts; ++i) leftN += o1.left[i] - o0.left[i];
                const bool orderOk = fromOurs == 12 && leftN == 0 && o1.orderViolations == o0.orderViolations &&
                                     differ(doubledRoute.s0, a0) == 0 && differ(doubledRoute.s1, a1) == 0 &&
                                     orderErrors == 0 && !o1.off;
                std::printf(
                    "d3d12 multiview gate FC6 ACE order: draws recorded before the culling, submitted after it in one "
                    "call: focus ExecuteIndirects from ours=%llu, from the game's=%llu, violations=%llu, slices differ "
                    "%d/%d, errors=%d -> %s\n",
                    static_cast<unsigned long long>(fromOurs), static_cast<unsigned long long>(leftN),
                    static_cast<unsigned long long>(o1.orderViolations - o0.orderViolations),
                    differ(doubledRoute.s0, a0), differ(doubledRoute.s1, a1), orderErrors,
                    orderOk ? "PASS" : "CHECK (draws recorded before their culling not fed from ours, or wrong)");
                check(orderOk,
                      "focus cull: draws recorded before their frame's culling (submitted after it) read our culled "
                      "commands, exactly as the game's read its own");
                mv::FocusCullTest noCull = plain;
                noCull.skipCulling = true;
                mv::set_focus_cull(1, 2, noCull);
                ace_frame();
                const mv::FocusCullCounts o2 = mv::focus_cull_counts(true);
                const bool caught = o2.orderViolations > o1.orderViolations && o2.suspendedNow > o1.suspendedNow;
                std::printf(
                    "d3d12 multiview gate FC6 ACE order control: the culling not made again that frame, "
                    "violations=%llu "
                    "suspended=%llu -> %s\n",
                    static_cast<unsigned long long>(o2.orderViolations - o1.orderViolations),
                    static_cast<unsigned long long>(o2.suspendedNow - o1.suspendedNow),
                    caught ? "FAIL as it must" : "CHECK (a draw read an unwhole culling unseen)");
                check(caught, "focus cull control: draws submitted after an unwhole culling are caught at submission");
                errors("focus cull: ACE order control");
            }
            // A setup's startup in ACE's order: new culling buffers (a new setup: its first culling before ours exist,
            // its finalize not whole), then pipelined frames (the culling's list recorded, the draws recorded and
            // submitted before it in frame 2, then in order). The draws never read ours before a whole finalize of
            // ours was submitted: the setup ends culled, no violation, both slices as the doubled route. Control: ours
            // read once a whole finalize is recorded (the rule before): frame 2's draws are a violation.
            {
                auto fresh_buffers = [&]() {
                    instances = buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
                    countsBuf = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                    commands = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.NumElements = 1024 / 4;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    r.device->CreateUnorderedAccessView(instances.Get(), nullptr, &uv, cpuAt(1));
                    uv.Format = DXGI_FORMAT_UNKNOWN;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(countsBuf.Get(), nullptr, &uv, cpuAt(2));
                    uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(commands.Get(), nullptr, &uv, cpuAt(6));
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(countsBuf.Get(), &sv, cpuAt(4));
                };
                ComPtr<ID3D12CommandAllocator> alloc3;
                ComPtr<ID3D12GraphicsCommandList> list3;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc3));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc3.Get(), nullptr,
                                            IID_PPV_ARGS(&list3));
                list3->Close();
                auto submit = [&](bool drawsFirst) {
                    ID3D12CommandList* order[] = {
                        drawsFirst ? static_cast<ID3D12CommandList*>(list3.Get()) : r.list.Get(),
                        drawsFirst ? static_cast<ID3D12CommandList*>(r.list.Get()) : list3.Get()};
                    r.queue->ExecuteCommandLists(2, order);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                };
                auto startup = [&](const mv::FocusCullTest& t) {
                    mv::set_focus_cull(1, 2, t);
                    fresh_buffers();
                    visibility(true);          // frame 1: the new setup's first culling, before ours exist
                    visibility(false, false);  // frame 2: the culling recorded, the draws recorded and submitted first
                    drawsInto(alloc3.Get(), list3.Get(), false);
                    submit(true);
                    for (int i = 0; i < 4; ++i) {  // frames 3-6: the culling's list recorded and submitted first
                        visibility(false, false);
                        drawsInto(alloc3.Get(), list3.Get(), false);
                        submit(false);
                    }
                    return mv::focus_cull_counts(true);
                };
                const mv::FocusCullCounts b0 = mv::focus_cull_counts(true);
                const mv::FocusCullCounts b1 = startup(plain);
                const std::vector<float> u0 = read_slice(r, colour.Get(), 0), u1 = read_slice(r, colour.Get(), 1);
                const int startErrors = errors("focus cull: a setup's startup in ACE's order");
                const uint64_t fromOursNow = b1.splitCulled - b0.splitCulled;
                const bool startOk = b1.orderViolations == b0.orderViolations && b1.suspendedNow == b0.suspendedNow &&
                                     fromOursNow >= 12 && differ(doubledRoute.s0, u0) == 0 &&
                                     differ(doubledRoute.s1, u1) == 0 && startErrors == 0 && !b1.off;
                std::printf(
                    "d3d12 multiview gate FC7 startup: violations=%llu suspended=%llu focus ExecuteIndirects from "
                    "ours=%llu (no whole finalize submitted yet: %llu), slices differ %d/%d, errors=%d -> %s\n",
                    static_cast<unsigned long long>(b1.orderViolations - b0.orderViolations),
                    static_cast<unsigned long long>(b1.suspendedNow - b0.suspendedNow),
                    static_cast<unsigned long long>(fromOursNow),
                    static_cast<unsigned long long>(b1.left[mv::kLeftNotSubmitted] - b0.left[mv::kLeftNotSubmitted]),
                    differ(doubledRoute.s0, u0), differ(doubledRoute.s1, u1), startErrors,
                    startOk ? "PASS" : "CHECK (a startup violation, or the setup not culled after it)");
                check(startOk,
                      "focus cull: a setup's startup in ACE's order ends culled with no violation (ours read only "
                      "after a whole finalize of ours was submitted)");
                mv::FocusCullTest old = plain;
                old.recordedOnly = true;
                const mv::FocusCullCounts b2 = startup(old);
                errors("focus cull: startup control");
                const bool oldFails = b2.orderViolations > b1.orderViolations && b2.suspendedNow > b1.suspendedNow;
                std::printf(
                    "d3d12 multiview gate FC7 startup control: ours read once a whole finalize is recorded, "
                    "violations=%llu suspended=%llu -> %s\n",
                    static_cast<unsigned long long>(b2.orderViolations - b1.orderViolations),
                    static_cast<unsigned long long>(b2.suspendedNow - b1.suspendedNow),
                    oldFails ? "FAIL as it must" : "CHECK (the startup didn't violate the old rule)");
                check(oldFails, "focus cull control: the old rule violates in the same startup");
                // The suspension ends: whole finalizes submitted in a row, then that setup is culled again.
                mv::set_focus_cull(1, 2, plain);
                for (int i = 0; i < 10; ++i) {
                    visibility(false, false);
                    drawsInto(alloc3.Get(), list3.Get(), false);
                    submit(false);
                }
                const mv::FocusCullCounts b3 = mv::focus_cull_counts(true);
                const bool resumed = b3.suspendedNow < b2.suspendedNow && b3.splitCulled > b2.splitCulled &&
                                     b3.orderViolations == b2.orderViolations;
                std::printf(
                    "d3d12 multiview gate FC7 resume: suspended %llu -> %llu after 10 whole frames, ExecuteIndirects "
                    "from ours=%llu -> %s\n",
                    static_cast<unsigned long long>(b2.suspendedNow), static_cast<unsigned long long>(b3.suspendedNow),
                    static_cast<unsigned long long>(b3.splitCulled - b2.splitCulled),
                    resumed ? "PASS" : "CHECK (the suspended setup never came back)");
                check(resumed, "focus cull: a suspended setup is culled again after whole finalizes in a row");
                for (const char* needle : {"suspended: list", "culled again ("})
                    std::printf("     log: %s\n", log_last(needle).c_str());
            }
            // ACE's whole culling chain, frame by frame (the order an independent read of ACE's frames mapped): two
            // setups used in turn by frame; each frame an upload template copied into the counts (part of them) and
            // both commands buffers, ten culling dispatches in one list (3 with two frustums, 5 with one, 2 of a second
            // culling pipeline with two more SRVs) into the same counts from different entries, a UAV barrier with no
            // resource, the counts to SRV, a finalize through a non-identity commandRemap (instanceCount x 2) and a
            // 20-byte finalize into a second commands buffer, then the commands to INDIRECT_ARGUMENT. The scene list is
            // recorded first, on another thread (4 ExecuteIndirects of 32-byte commands, 2 of 20-byte ones); a post
            // list dispatches a bindless pass whose unbounded texture UAV table spans the followed buffers' views; all
            // three in one submission, the culling's first. Every focus ExecuteIndirect must come from ours, every one
            // accounted for, no violation, the identity proof whole, our views in fixed slots.
            {
                constexpr char kCull2Cs[] = R"(
cbuffer visibilityGlobals : register(b0) {
    column_major float4x4 viewProjectionTransform;
    float3 cameraPosition; float lodDistanceScale;
    uint2 outputInstancesBufferAddress; uint tupleBase; uint statsSlot;
    uint ignoreNearPlaneCulling; float additionalFrustumExtent; uint2 hiZBufferSize;
    column_major float4x4 mainViewProjectionTransform;
    float3 negatedCameraLocation; uint receiverBoundsEnable;
    float currentTimeSec; uint dualFrustumCull; float receiverBoundsMargin; uint receiverBoundsSlot;
    uint carProximityCount; float hiZScreenMarginPixels;
};
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
StructuredBuffer<uint> receiverA : register(t1);
StructuredBuffer<uint> receiverB : register(t2);
#ifdef HIZ
Texture2D<float> hiZTexture : register(t3);
#endif
RWByteAddressBuffer instanceOutputs : register(u0);
RWStructuredBuffer<uint> perActorLodInstanceCount : register(u1);
RWStructuredBuffer<uint> stats : register(u2);
[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint i = tupleBase + id.x;
    InstanceVisibilityEntry e = visibilityEntries[i];
    bool keep = e.meshBoundsMax.x > -0.5 && receiverA[0] + receiverB[1] < 100;
#ifdef HIZ
    keep = keep && hiZTexture.Load(int3(0, 0, 0)) < 2.0;
#endif
    if (dualFrustumCull != 0 && hiZScreenMarginPixels > 1e30) keep = false;
    if (!keep) return;
    uint k;
    InterlockedAdd(perActorLodInstanceCount[i], 1, k);
    instanceOutputs.Store2((i * 4 + (k & 3)) * 8, asuint((e.meshBoundsMin.xy + e.meshBoundsMax.xy) * 0.5));
    InterlockedAdd(stats[statsSlot], 1);
})";
                constexpr char kFin20Cs[] = R"(
struct InstanceVisibilityEntry { float3 meshBoundsMin; float ditheredLodOut; float3 meshBoundsMax; float lodOut; };
StructuredBuffer<InstanceVisibilityEntry> visibilityEntries : register(t0);
StructuredBuffer<uint> perActorLodInstanceCount : register(t1);
StructuredBuffer<uint> commandRemap : register(t2);
struct IndirectDrawIndexed { uint indexCountPerInstance; uint instanceCount; uint startIndexLocation;
                             int baseVertexLocation; uint startInstanceLocation; };
RWStructuredBuffer<IndirectDrawIndexed> outputCommands : register(u0);
[numthreads(8, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint c = id.x;
    outputCommands[c].instanceCount = perActorLodInstanceCount[commandRemap[c]] * 2 +
                                      (visibilityEntries[0].lodOut > 1e30 ? 1 : 0);
})";
                // (a bindless post pass: an unbounded array of texture UAVs; `variant` only changes its bytes)
                auto bindless_cs = [&](int variant) {
                    std::string src = R"(
RWTexture2D<float4> images[] : register(u0, space1);
cbuffer post : register(b0) { uint image; };
[numthreads(1, 1, 1)] void main() { images[NonUniformResourceIndex(image)][uint2(0, 0)] = float4(1, 0, 0, VARIANT); })";
                    src.replace(src.find("VARIANT"), 7, std::to_string(variant));
                    return dxil::compile_hlsl(src, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                };
                constexpr char kActorCs[] = R"(
RWStructuredBuffer<uint> perActorLodInstanceCount : register(u0);
RWStructuredBuffer<uint> dispatchArgs : register(u1);
[numthreads(1, 1, 1)] void main() { InterlockedAdd(perActorLodInstanceCount[0], 0); dispatchArgs[0] = 1; })";
                const auto cull2Cs = dxil::compile_hlsl(kCull2Cs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const auto hizCs =
                    dxil::compile_hlsl(kCull2Cs, {L"-T", L"cs_6_0", L"-E", L"main", L"-D", L"HIZ"}, &err);
                const auto fin20Cs = dxil::compile_hlsl(kFin20Cs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const auto actorCs = dxil::compile_hlsl(kActorCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
                const auto bindCs = bindless_cs(1);
                // The reflection rule's parse, offline: the bindless pass's UAVs are textures (unbounded), the
                // culling's buffers; the actor culling is named as the chain's.
                const std::vector<mv::cull::UavBinding> bu =
                    mv::cull::uav_bindings(dxil::disassemble(bindCs.data(), bindCs.size()));
                const std::vector<mv::cull::UavBinding> cu =
                    mv::cull::uav_bindings(dxil::disassemble(cullCs.data(), cullCs.size()));
                const std::string chain = mv::cull::chain_uavs(dxil::disassemble(actorCs.data(), actorCs.size()));
                const bool parsed = bu.size() == 1 && !bu[0].buffer && bu[0].count == UINT32_MAX && bu[0].space == 1 &&
                                    !mv::cull::buffer_uav_at(bu, 1, 5) && cu.size() == 3 &&
                                    mv::cull::buffer_uav_at(cu, 0, 0) && mv::cull::buffer_uav_at(cu, 0, 2) &&
                                    !mv::cull::buffer_uav_at(cu, 0, 3) &&
                                    chain == "perActorLodInstanceCount dispatchArgs";
                std::printf(
                    "d3d12 multiview gate FC8 reflection: bindless uavs=%zu buffer=%d unbounded=%d space=%u; culling "
                    "uavs=%zu u0..u2 buffers=%d; actor chain=\"%s\" -> %s\n",
                    bu.size(), bu.empty() ? -1 : int(bu[0].buffer), bu.empty() ? -1 : int(bu[0].count == UINT32_MAX),
                    bu.empty() ? 0u : bu[0].space, cu.size(),
                    int(mv::cull::buffer_uav_at(cu, 0, 0) && mv::cull::buffer_uav_at(cu, 0, 2)), chain.c_str(),
                    parsed ? "PASS" : "CHECK (the Resource Bindings rows read wrong)");
                check(parsed,
                      "focus cull: a shader's UAV bindings read from its reflection (buffers, textures, bindless)");

                // Root signatures: the second culling's (two more SRV tables, t1 t2; the Hi-Z one a third, t3), the
                // bindless pass's (an unbounded texture UAV table in space 1, a constant), the actor culling's.
                D3D12_DESCRIPTOR_RANGE c2r[7];
                D3D12_ROOT_PARAMETER c2p[8] = {};
                c2p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                c2p[0].Constants = {0, 0, 54};
                c2p[1] = table(c2r[0], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0);
                c2p[2] = table(c2r[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0);
                c2p[3] = table(c2r[2], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1);
                c2p[4] = table(c2r[3], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2);
                c2p[5] = table(c2r[4], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1);
                c2p[6] = table(c2r[5], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2);
                c2p[7] = table(c2r[6], D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3);
                const std::vector<uint8_t> c2Blob = serialize({7, c2p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE}),
                                           hzBlob = serialize({8, c2p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                D3D12_DESCRIPTOR_RANGE br{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT_MAX, 0, 1, 0};
                D3D12_ROOT_PARAMETER bp[2] = {};
                bp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                bp[0].DescriptorTable = {1, &br};
                bp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                bp[1].Constants = {0, 0, 1};
                const std::vector<uint8_t> bBlob = serialize({2, bp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                D3D12_DESCRIPTOR_RANGE ar[2];
                D3D12_ROOT_PARAMETER ap[2] = {table(ar[0], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0),
                                              table(ar[1], D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1)};
                const std::vector<uint8_t> aBlob = serialize({2, ap, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                ComPtr<ID3D12RootSignature> cull2Root, hizRoot, bindRoot, actorRoot;
                r.device->CreateRootSignature(0, c2Blob.data(), c2Blob.size(), IID_PPV_ARGS(&cull2Root));
                r.device->CreateRootSignature(0, hzBlob.data(), hzBlob.size(), IID_PPV_ARGS(&hizRoot));
                r.device->CreateRootSignature(0, bBlob.data(), bBlob.size(), IID_PPV_ARGS(&bindRoot));
                r.device->CreateRootSignature(0, aBlob.data(), aBlob.size(), IID_PPV_ARGS(&actorRoot));
                mv::FocusCullTest chainTest = plain;
                chainTest.idleFrames = 8;  // (the earlier gates' setups let go: under the count cap)
                mv::set_focus_cull(1, 1, chainTest);
                const mv::FocusCullCounts p0 = mv::focus_cull_counts();
                auto pipe = [&](ID3D12RootSignature* root, const std::vector<uint8_t>& bytes) {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
                    d.pRootSignature = root;
                    d.CS = {bytes.data(), bytes.size()};
                    ComPtr<ID3D12PipelineState> out;
                    r.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&out));
                    return out;
                };
                ComPtr<ID3D12PipelineState> cull2Pso = pipe(cull2Root.Get(), cull2Cs),
                                            hizPso = pipe(hizRoot.Get(), hizCs),
                                            fin20Pso = pipe(finRoot.Get(), fin20Cs),
                                            bindPso = pipe(bindRoot.Get(), bindCs),
                                            actorPso = pipe(actorRoot.Get(), actorCs);
                const auto reflectBy = std::chrono::steady_clock::now() + std::chrono::seconds(30);
                while (mv::focus_cull_counts().uavsKnown < p0.uavsKnown + 5 &&
                       std::chrono::steady_clock::now() < reflectBy)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                // (two bindless passes made with their reflection left pending: read at their first dispatch, or
                // not at all in the control)
                mv::FocusCullTest deferTest = chainTest;
                deferTest.deferReflection = true;
                mv::set_focus_cull(1, 1, deferTest);
                const auto bind2Cs = bindless_cs(2), bind3Cs = bindless_cs(3);
                ComPtr<ID3D12PipelineState> bind2Pso = pipe(bindRoot.Get(), bind2Cs),
                                            bind3Pso = pipe(bindRoot.Get(), bind3Cs);
                mv::set_focus_cull(1, 1, chainTest);

                // The image the bindless pass writes (heap 60), the Hi-Z texture (heap 61).
                D3D12_RESOURCE_DESC texDesc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                            0,
                                            4,
                                            4,
                                            1,
                                            1,
                                            DXGI_FORMAT_R32G32B32A32_FLOAT,
                                            {1, 0},
                                            D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                ComPtr<ID3D12Resource> postImage, hiZ;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  IID_PPV_ARGS(&postImage));
                texDesc.Format = DXGI_FORMAT_R32_FLOAT;
                texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &texDesc,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&hiZ));
                r.device->CreateUnorderedAccessView(postImage.Get(), nullptr, nullptr, cpuAt(60));
                r.device->CreateShaderResourceView(hiZ.Get(), nullptr, cpuAt(61));
                // A non-identity commandRemap (reversed) at heap 19; the frame's upload template; a dispatch's
                // arguments; the actor culling's other buffer (heap 18).
                ComPtr<ID3D12Resource> remap2 = buffer(up, 32, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                       templ2 = buffer(up, 1024, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                       dispatchArgs = buffer(up, 16, D3D12_RESOURCE_STATE_GENERIC_READ, false),
                                       scratch = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                {
                    void* q = nullptr;
                    remap2->Map(0, nullptr, &q);
                    for (uint32_t i = 0; i < 8; ++i) static_cast<uint32_t*>(q)[i] = 7 - i;
                    remap2->Unmap(0, nullptr);
                    templ2->Map(0, nullptr, &q);
                    auto* tp = static_cast<uint8_t*>(q);
                    std::memset(tp, 0, 1024);
                    for (uint32_t c = 0; c < 8; ++c) {
                        const uint64_t va = objData->GetGPUVirtualAddress();
                        const uint32_t cmd[5] = {6, 0, 0, 0, c * 4};
                        std::memcpy(tp + 256 + c * 32, &va, 8);
                        std::memcpy(tp + 256 + c * 32 + 8, cmd, 20);
                        std::memcpy(tp + 512 + c * 20, cmd, 20);
                    }
                    templ2->Unmap(0, nullptr);
                    dispatchArgs->Map(0, nullptr, &q);
                    const uint32_t one[4] = {1, 1, 1, 0};
                    std::memcpy(q, one, 16);
                    dispatchArgs->Unmap(0, nullptr);
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(remap2.Get(), &sv, cpuAt(19));
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(scratch.Get(), nullptr, &uv, cpuAt(18));
                }
                // A setup's buffers and their views from heap slot `base` (instances, counts UAV, counts SRV,
                // commands, 20-byte commands); a CPU heap for a clear's view.
                struct ChainSet {
                    ComPtr<ID3D12Resource> instances, counts, commands, commands20;
                    UINT base = 0;
                };
                ComPtr<ID3D12DescriptorHeap> cpuHeap;
                D3D12_DESCRIPTOR_HEAP_DESC chd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8,
                                               D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
                r.device->CreateDescriptorHeap(&chd, IID_PPV_ARGS(&cpuHeap));
                auto chain_set = [&](UINT base) {
                    ChainSet st;
                    st.base = base;
                    st.instances = buffer(def, 1024, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
                    st.counts = buffer(def, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
                    st.commands = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                    st.commands20 = buffer(def, 256, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, true);
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    uv.Format = DXGI_FORMAT_R32_TYPELESS;
                    uv.Buffer.NumElements = 1024 / 4;
                    uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    r.device->CreateUnorderedAccessView(st.instances.Get(), nullptr, &uv, cpuAt(base));
                    uv.Format = DXGI_FORMAT_UNKNOWN;
                    uv.Buffer = {0, 8, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(st.counts.Get(), nullptr, &uv, cpuAt(base + 1));
                    uv.Buffer = {0, 8, 32, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(st.commands.Get(), nullptr, &uv, cpuAt(base + 3));
                    uv.Buffer = {0, 8, 20, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                    r.device->CreateUnorderedAccessView(st.commands20.Get(), nullptr, &uv, cpuAt(base + 4));
                    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
                    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sv.Buffer = {0, 8, 4, D3D12_BUFFER_SRV_FLAG_NONE};
                    r.device->CreateShaderResourceView(st.counts.Get(), &sv, cpuAt(base + 2));
                    return st;
                };
                ChainSet sets2[2] = {chain_set(20), chain_set(26)};
                // How a frame of the chain is recorded (each a variation the gates below ask for).
                struct How {
                    bool clearCounts = false;             // a UAV clear of the counts instead of the template copy
                    bool hiZ = false;                     // the first pipeline's dispatches by the Hi-Z culling
                    bool indirect = false;                // the first culling dispatched by ExecuteIndirect
                    bool actor = false;                   // an actor-culling-shaped pipeline writes the counts first
                    bool immediate = false;               // a WriteBufferImmediate into the commands after the finalize
                    ID3D12PipelineState* post = nullptr;  // the bindless pass (null: bindPso)
                };
                D3D12_INDIRECT_ARGUMENT_DESC dad{};
                dad.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                const D3D12_COMMAND_SIGNATURE_DESC dsd{12, 1, &dad, 0};
                ComPtr<ID3D12CommandSignature> dispatchSig, sig20;
                r.device->CreateCommandSignature(&dsd, nullptr, IID_PPV_ARGS(&dispatchSig));
                D3D12_INDIRECT_ARGUMENT_DESC d20{};
                d20.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
                const D3D12_COMMAND_SIGNATURE_DESC s20{20, 1, &d20, 0};
                r.device->CreateCommandSignature(&s20, nullptr, IID_PPV_ARGS(&sig20));
                ComPtr<ID3D12CommandAllocator> sceneAlloc, postAlloc;
                ComPtr<ID3D12GraphicsCommandList> sceneList, postList;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sceneAlloc));
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&postAlloc));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sceneAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&sceneList));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, postAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&postList));
                sceneList->Close();
                postList->Close();
                auto chain_vis = [&](const ChainSet& st, const How& how) {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                        r.list->ResourceBarrier(1, &b);
                    };
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    r.list->SetDescriptorHeaps(1, heaps);
                    if (how.clearCounts) {
                        const D3D12_CPU_DESCRIPTOR_HANDLE c{cpuHeap->GetCPUDescriptorHandleForHeapStart().ptr};
                        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
                        uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                        uv.Format = DXGI_FORMAT_R32_UINT;
                        uv.Buffer = {0, 8, 0, 0, D3D12_BUFFER_UAV_FLAG_NONE};
                        r.device->CreateUnorderedAccessView(st.counts.Get(), nullptr, &uv, c);
                        r.device->CreateUnorderedAccessView(st.counts.Get(), nullptr, &uv, cpuAt(17));
                        const UINT zero[4] = {};
                        r.list->ClearUnorderedAccessViewUint(gpuAt(17), c, st.counts.Get(), zero, 0, nullptr);
                        D3D12_RESOURCE_BARRIER ub{};
                        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        ub.UAV.pResource = st.counts.Get();
                        r.list->ResourceBarrier(1, &ub);
                    } else {
                        move(st.counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(st.counts.Get(), 0, templ2.Get(), 0, 32);  // (part of them)
                        move(st.counts.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    for (ID3D12Resource* cmd : {st.commands.Get(), st.commands20.Get()})
                        move(cmd, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                    r.list->CopyBufferRegion(st.commands.Get(), 0, templ2.Get(), 256, 256);
                    r.list->CopyBufferRegion(st.commands20.Get(), 0, templ2.Get(), 512, 160);
                    for (ID3D12Resource* cmd : {st.commands.Get(), st.commands20.Get()})
                        move(cmd, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    move(st.instances.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    if (how.actor) {  // (ACE's GPU actor culling's shape: writes the counts we follow)
                        r.list->SetComputeRootSignature(actorRoot.Get());
                        r.list->SetPipelineState(actorPso.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(st.base + 1));
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(18));
                        r.list->Dispatch(1, 1, 1);
                        D3D12_RESOURCE_BARRIER ub{};
                        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        r.list->ResourceBarrier(1, &ub);
                    }
                    uint32_t k54[54] = {};
                    const float one = 1.0f;
                    for (int i = 0; i < 4; ++i) {
                        std::memcpy(&k54[5 * i], &one, 4);
                        std::memcpy(&k54[28 + 5 * i], &one, 4);
                    }
                    auto bind = [&](ID3D12RootSignature* root, ID3D12PipelineState* pso, UINT extra) {
                        r.list->SetComputeRootSignature(root);
                        r.list->SetPipelineState(pso);
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(0));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(st.base));
                        r.list->SetComputeRootDescriptorTable(3, gpuAt(st.base + 1));
                        r.list->SetComputeRootDescriptorTable(4, gpuAt(3));
                        if (extra >= 2) {
                            r.list->SetComputeRootDescriptorTable(5, gpuAt(5));
                            r.list->SetComputeRootDescriptorTable(6, gpuAt(5));
                        }
                        if (extra >= 3) r.list->SetComputeRootDescriptorTable(7, gpuAt(61));
                    };
                    // (tupleBase, dual) for the first pipeline's eight, then the second's two
                    const uint32_t runs[10][2] = {{0, 1}, {4, 0}, {4, 1}, {0, 0}, {4, 0},
                                                  {0, 1}, {2, 0}, {0, 0}, {0, 0}, {4, 0}};
                    for (int i = 0; i < 10; ++i) {
                        if (i == 0)
                            how.hiZ ? bind(hizRoot.Get(), hizPso.Get(), 3) : bind(cullRoot.Get(), cullPso.Get(), 0);
                        if (i == 8) bind(cull2Root.Get(), cull2Pso.Get(), 2);
                        k54[22] = runs[i][0], k54[23] = 1 + i, k54[49] = runs[i][1], k54[52] = runs[i][1];
                        r.list->SetComputeRoot32BitConstants(0, 54, k54, 0);
                        if (i == 0 && how.indirect)
                            r.list->ExecuteIndirect(dispatchSig.Get(), 1, dispatchArgs.Get(), 0, nullptr, 0);
                        else
                            r.list->Dispatch(1, 1, 1);
                    }
                    D3D12_RESOURCE_BARRIER ub{};
                    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // (no resource: every UAV write before it)
                    r.list->ResourceBarrier(1, &ub);
                    move(st.counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    r.list->SetComputeRootSignature(finRoot.Get());
                    r.list->SetPipelineState(finPso.Get());
                    r.list->SetComputeRootDescriptorTable(0, gpuAt(0));
                    r.list->SetComputeRootDescriptorTable(1, gpuAt(st.base + 2));
                    r.list->SetComputeRootDescriptorTable(2, gpuAt(19));
                    r.list->SetComputeRootDescriptorTable(3, gpuAt(st.base + 3));
                    r.list->Dispatch(1, 1, 1);
                    r.list->SetPipelineState(fin20Pso.Get());
                    r.list->SetComputeRootDescriptorTable(3, gpuAt(st.base + 4));
                    r.list->Dispatch(1, 1, 1);
                    ComPtr<ID3D12GraphicsCommandList2> l2;
                    if (how.immediate && SUCCEEDED(r.list.As(&l2))) {
                        move(st.commands.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
                        const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER wp{st.commands->GetGPUVirtualAddress() + 12, 2};
                        l2->WriteBufferImmediate(1, &wp, nullptr);
                        move(st.commands.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    for (ID3D12Resource* cmd : {st.commands.Get(), st.commands20.Get()})
                        move(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    move(st.instances.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    move(st.counts.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    r.list->Close();
                };
                auto chain_scene = [&](const ChainSet& st) {
                    sceneAlloc->Reset();
                    sceneList->Reset(sceneAlloc.Get(), objPso.Get());
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {st.instances.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
                    sceneList->ResourceBarrier(1, &b);
                    const float clear[4] = {-1, -1, -1, -1};
                    sceneList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                    sceneList->ClearRenderTargetView(rtv, clear, 0, nullptr);
                    sceneList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                    sceneList->SetGraphicsRootSignature(objRoot.Get());
                    sceneList->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                    D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                           {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                    D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                    sceneList->RSSetScissorRects(2, sc);
                    sceneList->RSSetViewports(2, v);
                    sceneList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{quadVb->GetGPUVirtualAddress(), sizeof(quad), 8},
                                                              {st.instances->GetGPUVirtualAddress(), 1024, 8}};
                    sceneList->IASetVertexBuffers(0, 2, vbvs);
                    const D3D12_INDEX_BUFFER_VIEW ibv{quadIb->GetGPUVirtualAddress(), sizeof(idx),
                                                      DXGI_FORMAT_R16_UINT};
                    sceneList->IASetIndexBuffer(&ibv);
                    for (UINT c = 0; c < 4; ++c)
                        sceneList->ExecuteIndirect(osig.Get(), 1, st.commands.Get(), c * 32, nullptr, 0);
                    sceneList->SetGraphicsRootShaderResourceView(0, objData->GetGPUVirtualAddress());
                    for (UINT c = 4; c < 6; ++c)
                        sceneList->ExecuteIndirect(sig20.Get(), 1, st.commands20.Get(), c * 20, nullptr, 0);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    sceneList->ResourceBarrier(1, &b);
                    sceneList->Close();
                };
                auto chain_post = [&](ID3D12PipelineState* pso) {
                    postAlloc->Reset();
                    postList->Reset(postAlloc.Get(), nullptr);
                    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
                    postList->SetDescriptorHeaps(1, heaps);
                    postList->SetComputeRootSignature(bindRoot.Get());
                    postList->SetPipelineState(pso);
                    postList->SetComputeRootDescriptorTable(0, gpuAt(20));  // (spans both setups' views)
                    postList->SetComputeRoot32BitConstant(1, 40, 0);        // (heap 60: the image)
                    postList->Dispatch(1, 1, 1);
                    postList->Close();
                };
                uint64_t chainFrame = 0;
                auto chain_frame = [&](const ChainSet& st, const How& how) {
                    std::thread scene([&] { chain_scene(st); });  // (recorded first, on another thread)
                    scene.join();
                    chain_vis(st, how);
                    chain_post(how.post ? how.post : bindPso.Get());
                    ID3D12CommandList* lists[] = {r.list.Get(), sceneList.Get(), postList.Get()};
                    r.queue->ExecuteCommandLists(3, lists);
                    r.wait();
                    mv::frame_from(g, 1.0, 0);
                    ++chainFrame;
                };
                struct Chain {
                    mv::FocusCullCounts c;
                    uint64_t fromOurs = 0, split = 0, left = 0, unaccounted = 0, violations = 0, pass = 0, check = 0,
                             fixed = 0, ring = 0, inlineRead = 0, eyes = 0, mismatch = 0;
                    int errors = 0;
                    std::string why;
                };
                // `n` frames (the two setups in turn), counted after `warm` frames.
                auto chain_run = [&](const mv::FocusCullTest& t, int warm, int n, const How& how, const char* what) {
                    mv::set_focus_cull(1, 1, t);
                    for (int i = 0; i < warm; ++i) chain_frame(sets2[chainFrame % 2], how);
                    const mv::FocusCullCounts a = mv::focus_cull_counts(true);
                    for (int i = 0; i < n; ++i) chain_frame(sets2[chainFrame % 2], how);
                    Chain out;
                    out.c = mv::focus_cull_counts(true);
                    out.errors = errors(what);
                    const mv::FocusCullCounts& b = out.c;
                    out.fromOurs = b.splitCulled - a.splitCulled;
                    out.split = b.splitIndirect - a.splitIndirect;
                    for (int i = 0; i < mv::kLefts; ++i)
                        if (b.left[i] > a.left[i]) {
                            out.left += b.left[i] - a.left[i];
                            out.why += " " + std::to_string(i) + ":" + std::to_string(b.left[i] - a.left[i]);
                        }
                    out.unaccounted = out.split - std::min(out.split, out.fromOurs + out.left);
                    out.violations = b.orderViolations - a.orderViolations;
                    out.pass = b.proofPass - a.proofPass;
                    out.check = b.proofCheck - a.proofCheck;
                    out.fixed = b.fixedViews - a.fixedViews;
                    out.ring = b.ringViews - a.ringViews;
                    out.inlineRead = b.reflectedInline - a.reflectedInline;
                    out.eyes = b.eyesFrustums - a.eyesFrustums;
                    out.mismatch = b.geometryMismatches - a.geometryMismatches;
                    if (out.why.empty()) out.why = " none";
                    return out;
                };
                auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
                mv::FocusCullTest traced = chainTest;
                traced.traceIn = 6;  // (a frame of the measured ones)
                const Chain whole = chain_run(traced, 4, 6, How{}, "focus cull: ACE's chain");
                const bool wholeOk = whole.split == 36 && whole.fromOurs == 36 && whole.left == 0 &&
                                     whole.unaccounted == 0 && whole.violations == 0 && whole.pass > 0 &&
                                     whole.check == 0 && whole.fixed > 0 && whole.ring == 0 && whole.mismatch == 0 &&
                                     whole.errors == 0 && !whole.c.off && whole.c.suspendedNow == 0;
                std::printf(
                    "d3d12 multiview gate FC8 ACE chain: split ExecuteIndirects=%llu from ours=%llu from the "
                    "game's=%llu (by why:%s) unaccounted=%llu violations=%llu identity proofs pass=%llu check=%llu "
                    "views fixed=%llu ring=%llu geometry_mismatch=%llu errors=%d -> %s\n",
                    u(whole.split), u(whole.fromOurs), u(whole.left), whole.why.c_str(), u(whole.unaccounted),
                    u(whole.violations), u(whole.pass), u(whole.check), u(whole.fixed), u(whole.ring),
                    u(whole.mismatch), whole.errors,
                    wholeOk ? "PASS" : "CHECK (a focus draw of ACE's chain not from ours, unaccounted, or wrong)");
                check(wholeOk,
                      "focus cull: ACE's whole chain (two setups in turn, ten cullings, a bindless post pass) feeds "
                      "every focus ExecuteIndirect from ours, none unaccounted, no violation, the proof whole");
                const std::string traceLine = log_last("focus cull: trace: list");
                bool traceOk = !traceLine.empty();
                for (const char* needle : {"barrier: setup", "copy: into setup", "culling dispatch: setup",
                                           "finalize: setup", "first focus ExecuteIndirect on setup"})
                    traceOk = traceOk && !log_last(needle).empty();
                std::printf("d3d12 multiview gate FC8 trace: one frame's lists in submission order %s -> %s\n",
                            traceOk ? "logged" : "missing", traceOk ? "PASS" : "CHECK (the trace's lines missing)");
                check(traceOk, "focus cull: the trace logs a frame's events on the followed buffers at submission");
                for (const char* needle :
                     {"focus cull trace: frame", "submitted 1 of 3 in submission", "culling dispatch: setup",
                      "finalize: setup", "first focus ExecuteIndirect on setup",
                      "its first whole finalize of ours submitted", "its first focus draw from ours submitted",
                      "fixed slots for our views"})
                    std::printf("     log: %s\n", log_last(needle).c_str());
                // Controls, each with the rule it checks taken away (the setups recover with whole frames after).
                mv::FocusCullTest allUavs = chainTest;
                allUavs.allUavs = true;
                const Chain noRule = chain_run(allUavs, 0, 6, How{}, "focus cull control: no reflection rule");
                std::printf(
                    "d3d12 multiview gate FC8 ACE chain control: every UAV of the bindless pass taken as a buffer "
                    "write, from ours=%llu of %llu (by why:%s) -> %s\n",
                    u(noRule.fromOurs), u(noRule.split), noRule.why.c_str(),
                    noRule.fromOurs < noRule.split ? "FAIL as it must" : "CHECK (no write seen)");
                check(noRule.fromOurs < noRule.split,
                      "focus cull control: without the reflection rule a bindless post pass stales ours");
                std::printf("     log: %s\n", log_last("writes setup").c_str());
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // A post pass whose reflection the worker hasn't read: read at its dispatch. Control: not read.
                How pending;
                pending.post = bind2Pso.Get();
                const Chain inl = chain_run(chainTest, 0, 6, pending, "focus cull: a pending reflection");
                const bool inlOk = inl.inlineRead == 1 && inl.fromOurs == inl.split && inl.split == 36 &&
                                   inl.violations == 0 && inl.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 pending reflection: read at the dispatch=%llu, from ours=%llu of %llu, "
                    "violations=%llu errors=%d -> %s\n",
                    u(inl.inlineRead), u(inl.fromOurs), u(inl.split), u(inl.violations), inl.errors,
                    inlOk ? "PASS" : "CHECK (a pending reflection staled ours, or wasn't read)");
                check(inlOk, "focus cull: a pass dispatched before the worker read it is judged by its reflection");
                std::printf("     log: %s\n", log_last("dispatched before the worker read its reflection").c_str());
                mv::FocusCullTest noInline = chainTest;
                noInline.noInlineReflection = true;
                How pending3;
                pending3.post = bind3Pso.Get();
                const Chain notRead = chain_run(noInline, 0, 6, pending3, "focus cull control: pending, not read");
                std::printf(
                    "d3d12 multiview gate FC8 pending reflection control: not read at the dispatch, from ours=%llu "
                    "of %llu -> %s\n",
                    u(notRead.fromOurs), u(notRead.split),
                    notRead.fromOurs < notRead.split ? "FAIL as it must" : "CHECK (an unknown pass left ours whole)");
                check(notRead.fromOurs < notRead.split,
                      "focus cull control: an unread pass is taken as writing anywhere");
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // No focus geometry yet: the dual cullings with the eyes' frustums, whole. Control: skipped.
                mv::FocusCullTest noGeo = chainTest;
                noGeo.noGeometry = true;
                const Chain eyes = chain_run(noGeo, 2, 6, How{}, "focus cull: no focus geometry");
                const bool eyesOk = eyes.eyes > 0 && eyes.fromOurs == eyes.split && eyes.split == 36 &&
                                    eyes.check == 0 && eyes.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 no geometry: dual cullings with the eyes' frustums=%llu, from ours=%llu "
                    "of %llu, proofs check=%llu errors=%d -> %s\n",
                    u(eyes.eyes), u(eyes.fromOurs), u(eyes.split), u(eyes.check), eyes.errors,
                    eyesOk ? "PASS" : "CHECK (no geometry left the culling not whole)");
                check(eyesOk, "focus cull: with no focus geometry the culling runs with the eyes' frustums, whole");
                std::printf("     log: %s\n", log_last("before any focus geometry").c_str());
                noGeo.noGeometryFallback = true;
                const Chain skipped = chain_run(noGeo, 0, 6, How{}, "focus cull control: no geometry, skipped");
                std::printf(
                    "d3d12 multiview gate FC8 no geometry control: skipped as before, from ours=%llu of %llu -> %s\n",
                    u(skipped.fromOurs), u(skipped.split),
                    skipped.fromOurs < skipped.split ? "FAIL as it must" : "CHECK (skipped cullings left it whole)");
                check(skipped.fromOurs < skipped.split, "focus cull control: skipping the culling isn't whole");
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // Fixed slots: control, a ring slot each dispatch.
                mv::FocusCullTest ringT = chainTest;
                ringT.ringSlots = true;
                const Chain ringRun = chain_run(ringT, 0, 2, How{}, "focus cull control: ring slots");
                const bool ringFails = ringRun.ring > 0 && ringRun.fixed == 0;
                std::printf(
                    "d3d12 multiview gate FC8 fixed slots control: ring slots each dispatch, ring=%llu fixed=%llu "
                    "-> %s\n",
                    u(ringRun.ring), u(ringRun.fixed), ringFails ? "FAIL as it must" : "CHECK (fixed slots used)");
                check(ringFails, "focus cull control: the ring path takes ring slots");
                // A UAV clear of the counts instead of their copy: not whole (ours can't follow it).
                How clearHow;
                clearHow.clearCounts = true;
                // (the scene recorded before the clear reads ours on the last whole finalize: caught at submission, a
                // violation that suspends the setup; the frames after read the game's)
                const bool unsuspended = mv::focus_cull_counts().suspendedNow == 0;
                const Chain cleared = chain_run(chainTest, 0, 4, clearHow, "focus cull: a UAV clear of the counts");
                const bool clearOk = unsuspended && cleared.fromOurs < cleared.split &&
                                     cleared.fromOurs + cleared.left == cleared.split && cleared.violations > 0 &&
                                     cleared.c.suspendedNow > 0 && cleared.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 UAV clear: counts cleared, not copied (none suspended before=%d): from "
                    "ours=%llu of %llu (by why:%s), violations caught at submission=%llu errors=%d -> %s\n",
                    unsuspended, u(cleared.fromOurs), u(cleared.split), cleared.why.c_str(), u(cleared.violations),
                    cleared.errors, clearOk ? "PASS" : "CHECK (a cleared culling read from ours unseen)");
                check(clearOk, "focus cull: a UAV clear of a followed buffer leaves ours not whole");
                std::printf("     log: %s\n", log_last("a UAV clear (").c_str());
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // An immediate write into the commands after our finalize: the same, caught.
                How immHow;
                immHow.immediate = true;
                const bool unsuspended2 = mv::focus_cull_counts().suspendedNow == 0;
                const Chain imm = chain_run(chainTest, 0, 4, immHow, "focus cull: an immediate write");
                const bool immOk = unsuspended2 && imm.fromOurs < imm.split && imm.fromOurs + imm.left == imm.split &&
                                   imm.violations > 0 && imm.errors == 0;
                std::printf(
                    "d3d12 multiview gate FC8 immediate write: into the commands after the finalize: from ours=%llu "
                    "of %llu (by why:%s), violations caught at submission=%llu errors=%d -> %s\n",
                    u(imm.fromOurs), u(imm.split), imm.why.c_str(), u(imm.violations), imm.errors,
                    immOk ? "PASS" : "CHECK (an immediate write into ours unseen)");
                check(immOk, "focus cull: an immediate write into a followed buffer leaves ours not whole");
                std::printf("     log: %s\n", log_last("an immediate write (").c_str());
                chain_run(chainTest, 20, 0, How{}, "focus cull: recovery");
                // Guards that refuse a setup (each on fresh buffers: its own setup): an actor-culling-shaped
                // pipeline writing the counts, the culling dispatched indirectly, a Hi-Z culling with two frustums.
                UINT nextBase = 64;  // (past the image's view at 60 and the Hi-Z's at 61)
                auto refused_by = [&](const How& how, const char* what, const char* needle) {
                    const ChainSet fresh = chain_set(nextBase);
                    nextBase += 6;
                    mv::set_focus_cull(1, 1, chainTest);
                    chain_frame(fresh, How{});  // (its setup made by a plain frame)
                    const mv::FocusCullCounts a = mv::focus_cull_counts(true);
                    chain_frame(fresh, how);
                    const mv::FocusCullCounts b = mv::focus_cull_counts(true);
                    const int e = errors(what);
                    const uint64_t refusedN = b.setupsRefused - a.setupsRefused;
                    const bool ok = refusedN == 1 && e == 0 && !b.off;
                    std::printf("d3d12 multiview gate FC8 %s: setups not culled +%llu, errors=%d -> %s\n", what,
                                u(refusedN), e, ok ? "PASS" : "CHECK (the setup still culled)");
                    std::printf("     log: %s\n", log_last(needle).c_str());
                    return ok;
                };
                How actorHow;
                actorHow.actor = true;
                check(refused_by(actorHow, "actor culling", "culling chain's UAVs"),
                      "focus cull: an actor-culling-shaped pipeline writing a followed buffer refuses its setup");
                How indirectHow;
                indirectHow.indirect = true;
                check(refused_by(indirectHow, "indirect culling", "an indirect dispatch of the culling"),
                      "focus cull: an indirect dispatch of the culling refuses its setup");
                How hizHow;
                hizHow.hiZ = true;
                check(refused_by(hizHow, "Hi-Z dual culling", "a Hi-Z culling with two frustums"),
                      "focus cull: a Hi-Z culling with two frustums refuses its setup");
                {  // (control: plain frames of a fresh setup leave it culled)
                    const ChainSet fresh = chain_set(nextBase);
                    const mv::FocusCullCounts a = mv::focus_cull_counts(true);
                    chain_frame(fresh, How{});
                    chain_frame(fresh, How{});
                    const mv::FocusCullCounts b = mv::focus_cull_counts(true);
                    errors("focus cull: the guards' control");
                    std::printf(
                        "d3d12 multiview gate FC8 guards control: plain frames of a fresh setup, not culled +%llu -> "
                        "%s\n",
                        u(b.setupsRefused - a.setupsRefused),
                        b.setupsRefused == a.setupsRefused ? "FAIL as it must" : "CHECK (refused with no trigger)");
                    check(b.setupsRefused == a.setupsRefused, "focus cull control: no trigger, no refusal");
                }
                // The trace not armed: no new trace line (the last one as it was).
                chain_run(chainTest, 0, 2, How{}, "focus cull: trace off");
                const bool traceOff = log_last("focus cull: trace: list") == traceLine;
                std::printf("d3d12 multiview gate FC8 trace control: not armed, a new trace line=%d -> %s\n",
                            traceOff ? 0 : 1, traceOff ? "FAIL as it must" : "CHECK (traced unarmed)");
                check(traceOff, "focus cull control: the trace only when armed");
                std::printf("     log: %s\n", log_last("focus cull split on: last second").c_str());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1100));  // (the per-second line)
            mv::frame_from(g, 1.0, 0);
            const bool secondLine = !log_last("d3d12 multiview: focus cull on: last second").empty();
            check(secondLine, "focus cull: its per-second line is written");
            for (const char* needle : {"is an instance culling", "is the culling's finalize", "buffer made (",
                                       "the first dual-frustum", "focus cull proof identity", "focus cull proof focus",
                                       "not made again (", "d3d12 multiview: focus cull on"})
                std::printf("     log: %s\n", log_last(needle).c_str());
            mv::set_focus_cull(0, 0);
            mv::frame_from(g, 1.0, 0);
        }

        // The arguments written by another list (this one never moves them: COMMON, read by promotion), and a compute
        // root signature set twice with its root UAV bound between: the bindings D3D12 keeps are put back after our
        // copy pass, so the game's next Dispatch (no binding of its own) writes its marker where it bound it.
        constexpr char kMarkCs[] = R"(
RWByteAddressBuffer a : register(u0);
RWByteAddressBuffer b : register(u1);
[numthreads(1, 1, 1)] void main() { b.Store(0, 0x5157u); })";
        const auto mcs = dxil::compile_hlsl(kMarkCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        cpd.CS = {mcs.data(), mcs.size()};
        ComPtr<ID3D12PipelineState> markPso;
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&markPso));
        ComPtr<ID3D12Resource> scratch, marked, markBack;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&scratch));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&marked));
        D3D12_RESOURCE_DESC rbd = bd;
        rbd.Width = 256;
        const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
        r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&markBack));
        ComPtr<ID3D12Resource> args2, cnt2;  // (made in COMMON: the writer moves them, the drawing list never does)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&args2));
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ab, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          IID_PPV_ARGS(&cnt2));
        // The writer, its own list and submission: COMMON -> UAV, written, UAV -> COMMON.
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), csPso.Get());
        {
            D3D12_RESOURCE_BARRIER b[2] = {};
            b[0].Transition = {args2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            b[1].Transition = {cnt2.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(2, b);
            r.list->SetComputeRootSignature(csRoot.Get());
            r.list->SetComputeRootUnorderedAccessView(0, args2->GetGPUVirtualAddress());
            r.list->SetComputeRootUnorderedAccessView(1, cnt2->GetGPUVirtualAddress());
            r.list->Dispatch(1, 1, 1);
            for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(2, b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        const uint64_t i1 = mv::count(mv::kDoubledIndirect);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), ipso.Get());
        {
            r.list->SetComputeRootSignature(csRoot.Get());
            r.list->SetComputeRootUnorderedAccessView(0, scratch->GetGPUVirtualAddress());
            r.list->SetComputeRootUnorderedAccessView(1, marked->GetGPUVirtualAddress());
            r.list->SetComputeRootSignature(csRoot.Get());  // (the same again: the bindings stay)
            const float clear[4] = {-1, -1, -1, -1}, zero[4] = {};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            r.list->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
            D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                   {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
            D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
            r.list->RSSetScissorRects(2, sc);
            r.list->RSSetViewports(2, v);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{vb->GetGPUVirtualAddress(), sizeof(verts), 8},
                                                      {ivb->GetGPUVirtualAddress(), sizeof(inst), 8}};
            r.list->IASetVertexBuffers(0, 2, vbvs);
            r.list->ExecuteIndirect(sig.Get(), 2, args2.Get(), 0, cnt2.Get(), 0);
            r.list->SetPipelineState(markPso.Get());
            r.list->Dispatch(1, 1, 1);  // (no binding of its own: the root UAVs set before the ExecuteIndirect)
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {marked.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            r.list->CopyBufferRegion(markBack.Get(), 0, marked.Get(), 0, 4);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        const Seen other = look();
        uint32_t mark = 0;
        {
            void* q = nullptr;
            markBack->Map(0, nullptr, &q);
            std::memcpy(&mark, q, 4);
            markBack->Unmap(0, nullptr);
        }
        const int otherErrors = errors("arguments from another list, compute root signature set twice");
        const bool otherOk = other.eyes == 0 && other.focus == 0 && other.depth0 == 0 && other.depth1 == 0 &&
                             mv::count(mv::kDoubledIndirect) == i1 + 1 && mark == 0x5157u && otherErrors == 0;
        std::printf(
            "d3d12 multiview gate F1 doubling other list: eyes=%d focus=%d depth=%d/%d doubled=%llu marker=0x%x "
            "errors=%d (arguments and count in COMMON, read by promotion; compute root signature set twice, its "
            "binding put back) -> %s\n",
            other.eyes, other.focus, other.depth0, other.depth1,
            static_cast<unsigned long long>(mv::count(mv::kDoubledIndirect) - i1), mark, otherErrors,
            otherOk ? "PASS" : "CHECK (see the FAIL lines)");
        check(otherOk,
              "doubling: arguments written by another list (COMMON) doubled with no barrier of ours on them; "
              "a compute binding kept across a repeated root signature is put back after our copy pass");

        // Batched argument copies (ace_multiview_ei_batch): 24 ExecuteIndirects in one list from one argument and
        // count buffer (2 commands at most each, counts 1 or 2, each command its own shift), the second half's
        // arguments copied over between the 12th and the 13th (a copy the hooks don't see, its barriers they do), an
        // unrelated barrier after the 6th. Batched and one copy each must draw the same images, bit for bit.
        {
            constexpr UINT kEis = 24, kEiBytes = 96, kHalf = kEis / 2;
            constexpr UINT kArgBytes = kEis * kEiBytes, kCountAt = kArgBytes;
            std::vector<uint8_t> first(kArgBytes + kEis * 4), second(kHalf * kEiBytes);
            auto put = [](uint8_t* at, float dx, float dy) {
                const float shift[4] = {dx, dy, 0, 0};
                const uint32_t drawArgs[4] = {4, 2, 0, 1};
                std::memcpy(at, shift, 16);
                std::memcpy(at + 16, drawArgs, 16);
            };
            for (UINT i = 0; i < kEis; ++i)
                for (UINT c = 0; c < 2; ++c) {
                    const float dx = (float((i * 7 + c * 3) % 5) - 2) * 0.2f, dy = (float((i * 3 + c) % 5) - 2) * 0.2f;
                    put(&first[i * kEiBytes + c * 48], dx, dy);
                    if (i >= kHalf) put(&second[(i - kHalf) * kEiBytes + c * 48], -dy + 0.1f, dx - 0.1f);
                }
            for (UINT i = 0; i < kEis; ++i) {
                const uint32_t n = i % 3 == 0 ? 1 : 2;
                std::memcpy(&first[kCountAt + i * 4], &n, 4);
            }
            ComPtr<ID3D12Resource> upFirst, upSecond, margs, mcnt;
            auto upload = [&](const std::vector<uint8_t>& bytes, ComPtr<ID3D12Resource>& out) {
                D3D12_RESOURCE_DESC d = bd;
                d.Width = bytes.size();
                r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&out));
                void* q = nullptr;
                out->Map(0, nullptr, &q);
                std::memcpy(q, bytes.data(), bytes.size());
                out->Unmap(0, nullptr);
            };
            upload(first, upFirst);
            upload(second, upSecond);
            D3D12_RESOURCE_DESC md = bd;
            md.Width = 4096;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&margs));
            md.Width = 256;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&mcnt));
            auto many = [&]() {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), ipso.Get());
                auto move = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
                    r.list->ResourceBarrier(1, &b);
                };
                move(margs.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                move(mcnt.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                r.list->CopyBufferRegion(margs.Get(), 0, upFirst.Get(), 0, kArgBytes);
                r.list->CopyBufferRegion(mcnt.Get(), 0, upFirst.Get(), kCountAt, kEis * 4);
                move(margs.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                move(mcnt.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                const float clear[4] = {-1, -1, -1, -1}, zero[4] = {};
                r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
                r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
                r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                r.list->SetGraphicsRootSignature(root.Get());
                r.list->SetGraphicsRoot32BitConstants(0, 4, zero, 0);
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                r.list->RSSetScissorRects(2, sc);
                r.list->RSSetViewports(2, v);
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbvs[2] = {{vb->GetGPUVirtualAddress(), sizeof(verts), 8},
                                                          {ivb->GetGPUVirtualAddress(), sizeof(inst), 8}};
                r.list->IASetVertexBuffers(0, 2, vbvs);
                for (UINT i = 0; i < kEis; ++i) {
                    if (i == 6) {  // (a barrier of another buffer, nothing made readable as arguments: the run goes on)
                        move(scratch.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        move(scratch.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                    if (i == kHalf) {  // the game writes the next ExecuteIndirects' arguments mid-list
                        move(margs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
                        r.list->CopyBufferRegion(margs.Get(), kHalf * kEiBytes, upSecond.Get(), 0, kHalf * kEiBytes);
                        move(margs.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
                    }
                    r.list->ExecuteIndirect(sig.Get(), 2, margs.Get(), i * kEiBytes, mcnt.Get(), i * 4);
                }
                move(margs.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
                move(mcnt.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            struct Shot {
                std::vector<float> s0, s1;
                mv::EiCounts used;
                int errors = 0;
                int drawn = 0;
            };
            auto shoot = [&](bool batch, bool cuts, const char* when) {
                mv::set_ei_batch(batch, cuts);
                const mv::EiCounts c0 = mv::ei_counts();
                many();
                const mv::EiCounts c1 = mv::ei_counts();
                Shot out;
                out.used = {c1.doubled - c0.doubled, c1.batches - c0.batches, c1.dispatches - c0.dispatches,
                            c1.barriers - c0.barriers};
                out.s0 = read_slice(r, colour.Get(), 0);
                out.s1 = read_slice(r, colour.Get(), 1);
                for (size_t i = 0; i < out.s0.size(); i += 4)
                    out.drawn += (out.s0[i] != -1.0f ? 1 : 0) + (out.s1[i] != -1.0f ? 1 : 0);
                out.errors = errors(when);
                return out;
            };
            const Shot single = shoot(false, true, "ei batch off");
            const Shot batched = shoot(true, true, "ei batch on");
            const Shot uncut = shoot(true, false, "ei batch without cuts");
            mv::set_ei_batch(true, true);
            auto same = [](const Shot& a, const Shot& b) {
                return a.s0.size() == b.s0.size() && a.s1.size() == b.s1.size() &&
                       std::memcmp(a.s0.data(), b.s0.data(), a.s0.size() * 4) == 0 &&
                       std::memcmp(a.s1.data(), b.s1.data(), a.s1.size() * 4) == 0;
            };
            auto differ = [](const Shot& a, const Shot& b) {
                int n = 0;
                for (size_t i = 0; i < a.s0.size() && i < b.s0.size(); ++i) n += a.s0[i] != b.s0[i] ? 1 : 0;
                for (size_t i = 0; i < a.s1.size() && i < b.s1.size(); ++i) n += a.s1[i] != b.s1[i] ? 1 : 0;
                return n;
            };
            const bool identical = same(batched, single);
            const bool okImages = identical && single.drawn > 0 && batched.used.doubled == kEis &&
                                  single.used.doubled == kEis && batched.errors == 0 && single.errors == 0 &&
                                  batched.used.batches == 2;
            std::printf(
                "d3d12 multiview gate F1 ei batch images: %u ExecuteIndirects, a write mid-list: batched vs one copy "
                "each identical=%d (%d values differ), pixels drawn=%d, doubled=%llu/%llu, batches=%llu, "
                "errors=%d/%d -> %s\n",
                kEis, identical ? 1 : 0, differ(batched, single), single.drawn,
                static_cast<unsigned long long>(batched.used.doubled),
                static_cast<unsigned long long>(single.used.doubled),
                static_cast<unsigned long long>(batched.used.batches), batched.errors, single.errors,
                okImages ? "PASS" : "CHECK (see the FAIL lines)");
            check(okImages,
                  "ei batch: 24 ExecuteIndirects with their arguments rewritten mid-list draw the same images batched "
                  "(2 runs: cut at the write) as copied one at a time, no debug layer error");
            const int uncutDiffer = differ(uncut, single);
            std::printf(
                "d3d12 multiview gate F1 ei batch images control: a run not cut at the write, %d values differ "
                "(batches=%llu) -> %s\n",
                uncutDiffer, static_cast<unsigned long long>(uncut.used.batches),
                uncutDiffer > 0 ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
            check(uncutDiffer > 0, "ei batch control: a run carried past the write draws the stale arguments");
            // Our GPU work per ExecuteIndirect: batched, one dispatch and its barriers a run; one copy each: a dispatch
            // and its barrier pairs each.
            auto per = [](uint64_t n, uint64_t eis) { return eis ? double(n) / double(eis) : 0.0; };
            const double onDispatch = per(batched.used.dispatches, batched.used.doubled),
                         onBarriers = per(batched.used.barriers, batched.used.doubled),
                         offDispatch = per(single.used.dispatches, single.used.doubled),
                         offBarriers = per(single.used.barriers, single.used.doubled);
            const bool cheap = batched.used.doubled == kEis && onDispatch <= 0.1 && onBarriers <= 0.5;
            std::printf(
                "d3d12 multiview gate F1 ei batch cost: per ExecuteIndirect %.3f dispatches, %.3f barriers of ours "
                "(%llu and %llu for %llu) -> %s\n",
                onDispatch, onBarriers, static_cast<unsigned long long>(batched.used.dispatches),
                static_cast<unsigned long long>(batched.used.barriers),
                static_cast<unsigned long long>(batched.used.doubled), cheap ? "PASS" : "CHECK (see the FAIL lines)");
            check(cheap, "ei batch: at most 0.1 dispatches and 0.5 barriers of ours per doubled ExecuteIndirect");
            const bool oldDear = single.used.doubled == kEis && !(offDispatch <= 0.1 && offBarriers <= 0.5);
            std::printf(
                "d3d12 multiview gate F1 ei batch cost control: one copy each, per ExecuteIndirect %.3f dispatches, "
                "%.3f barriers -> %s\n",
                offDispatch, offBarriers,
                oldDear ? "FAIL as it must" : "CHECK (the control passed: the check can't tell)");
            check(oldDear,
                  "ei batch cost control: the old path's dispatch and barriers per ExecuteIndirect fail the bar");
        }
        mv::frame_from(g, 1.0, 0);
    }

    // MSAA: a multisampled atlas's slice 1 resolved for the debug image (F1b run 6 A2: skipped, the focus froze).
    {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{DXGI_FORMAT_R32G32B32A32_FLOAT, 4};
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS qDepth{DXGI_FORMAT_D32_FLOAT, 4};
        const bool msaa =
            SUCCEEDED(r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) &&
            q.NumQualityLevels > 0 &&
            SUCCEEDED(
                r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &qDepth, sizeof(qDepth))) &&
            qDepth.NumQualityLevels > 0;
        if (!msaa) {
            std::puts("note 4x MSAA of RGBA32F / D32 not offered here: the MSAA debug resolve skipped");
        } else {
            D3D12_RESOURCE_DESC md = colour->GetDesc();
            md.SampleDesc = {4, 0};
            ComPtr<ID3D12Resource> msColour, msDepth;
            const uint64_t rooms0 = mv::count(mv::kRoomTextures);
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&msColour));
            md.Format = DXGI_FORMAT_D32_FLOAT;
            md.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                              IID_PPV_ARGS(&msDepth));
            ComPtr<ID3D12DescriptorHeap> msRtv, msDsv;
            D3D12_DESCRIPTOR_HEAP_DESC h1{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&h1, IID_PPV_ARGS(&msRtv));
            h1.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            r.device->CreateDescriptorHeap(&h1, IID_PPV_ARGS(&msDsv));
            D3D12_RENDER_TARGET_VIEW_DESC mrv{};
            mrv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
            mrv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
            const D3D12_CPU_DESCRIPTOR_HANDLE mr = msRtv->GetCPUDescriptorHandleForHeapStart(),
                                              mdv = msDsv->GetCPUDescriptorHandleForHeapStart();
            r.device->CreateRenderTargetView(msColour.Get(), &mrv, mr);
            D3D12_DEPTH_STENCIL_VIEW_DESC mdd{};
            mdd.Format = DXGI_FORMAT_D32_FLOAT;
            mdd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
            r.device->CreateDepthStencilView(msDepth.Get(), &mdd, mdv);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC mp = pd;
            mp.SampleDesc = {4, 0};
            ComPtr<ID3D12PipelineState> msPso;
            const uint64_t twins0 = mv::count(mv::kTwinsMade);
            r.device->CreateGraphicsPipelineState(&mp, IID_PPV_ARGS(&msPso));
            const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (mv::count(mv::kTwinsMade) == twins0 && std::chrono::steady_clock::now() < by)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            auto msRecord = [&]() {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), msPso.Get());
                const float clear[4] = {-1, -1, -1, -1};
                r.list->OMSetRenderTargets(1, &mr, FALSE, &mdv);
                r.list->ClearRenderTargetView(mr, clear, 0, nullptr);
                r.list->ClearDepthStencilView(mdv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
                r.list->SetGraphicsRootSignature(root.Get());
                const float shift[4] = {};
                r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
                D3D12_VIEWPORT v[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                       {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                D3D12_RECT sc[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                r.list->RSSetScissorRects(2, sc);
                r.list->RSSetViewports(2, v);
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
                r.list->IASetVertexBuffers(0, 1, &vbv);
                r.list->DrawInstanced(4, 2, 0, 0);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {msColour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                r.list->ResourceBarrier(1, &b);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            msRecord();  // (its passes tallied, twice: the most drawn target is the next frame's debug source)
            msRecord();
            mv::frame_from(g, 1.0, 0);  // the debug source moves to the multisampled colour
            msRecord();
            ID3D12Resource* msImage = nullptr;
            D3D12_RESOURCE_STATES msState{};
            const uint64_t serial0 = mv::debug_serial();
            const bool answered = mv::debug_image(msImage, msState) && msImage && mv::debug_serial() > serial0;
            int differ = -1, lit = 0;
            if (answered) {  // its pixels against the single-sample image's (the same draw): edges may differ
                const UINT w = 2 * used.focusW, h = used.focusH, pitch = 256;
                const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                const D3D12_RESOURCE_DESC rbd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                              0,
                                              pitch * h,
                                              1,
                                              1,
                                              1,
                                              DXGI_FORMAT_UNKNOWN,
                                              {1, 0},
                                              D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                              D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> back;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&back));
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {msImage, 0, msState, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, pitch};
                D3D12_TEXTURE_COPY_LOCATION src{msImage, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                uint8_t* qd8 = nullptr;
                back->Map(0, nullptr, reinterpret_cast<void**>(&qd8));
                differ = 0;
                for (UINT y = 0; y < h; ++y)
                    for (UINT x = 0; x < w; ++x) {
                        const float* c = &focus[(y * kAtlasW + x) * 4];
                        const uint8_t* px = qd8 + y * pitch + x * 4;
                        auto tone = [](float v) { return std::sqrt(std::max(v, 0.0f) / (1 + std::max(v, 0.0f))); };
                        lit += c[0] > 0 ? 1 : 0;
                        differ += close_to(px[0] / 255.0, tone(c[0]), 1.5 / 255) ? 0 : 1;
                    }
                back->Unmap(0, nullptr);
            }
            // (a resolve averages edge pixels: up to a perimeter's worth may differ, the inside must match)
            const bool resolved = answered && lit > 0 && differ >= 0 && differ <= lit / 4 &&
                                  mv::count(mv::kRoomTextures) >= rooms0 + 2 && errors("msaa debug resolve") == 0;
            std::snprintf(what, sizeof(what),
                          "msaa: slice 1 of a 4x atlas resolved into the debug image (%d of %d lit pixels differ, "
                          "edges)",
                          differ, lit);
            check(resolved, what);
            std::printf("d3d12 multiview gate F1b msaa: resolved=%d differ=%d lit=%d -> %s\n", answered ? 1 : 0, differ,
                        lit, resolved ? "PASS" : "CHECK (see the FAIL lines)");
            // F1b post: the game's own resolve of its multisampled scene into a room texture resolves slice 1 too
            // (the post made on slice 1 reads it). Control: the stage off leaves slice 1 as cleared.
            {
                ComPtr<ID3D12Resource> resolved1;
                D3D12_RESOURCE_DESC sd = colour->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&resolved1));
                ComPtr<ID3D12DescriptorHeap> rh;
                D3D12_DESCRIPTOR_HEAP_DESC rhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                r.device->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rh));
                r.device->CreateRenderTargetView(resolved1.Get(), &rv, rh->GetCPUDescriptorHandleForHeapStart());
                auto resolveRecord = [&]() {
                    msRecord();
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    const float clear[4] = {-1, -1, -1, -1};
                    const D3D12_CPU_DESCRIPTOR_HANDLE h = rh->GetCPUDescriptorHandleForHeapStart();
                    r.list->ClearRenderTargetView(h, clear, 0, nullptr);
                    D3D12_RESOURCE_BARRIER rb[2] = {};
                    rb[0].Transition = {msColour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE};
                    rb[1].Transition = {resolved1.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_DEST};
                    r.list->ResourceBarrier(2, rb);
                    r.list->ResolveSubresource(resolved1.Get(), 0, msColour.Get(), 0, DXGI_FORMAT_R32G32B32A32_FLOAT);
                    for (auto& x : rb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(2, rb);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                    const std::vector<float> got = read_slice(r, resolved1.Get(), 1);
                    int off = 0;  // the inside of the focus views must match the single-sample draw (edges may not)
                    for (UINT y = 0; y < used.focusH; ++y)
                        for (UINT x = 0; x < 2 * used.focusW; ++x) {
                            const size_t i = (y * kAtlasW + x) * 4;
                            off += close_to(got[i], focus[i], 1e-3) ? 0 : 1;
                        }
                    return off;
                };
                mv::set_stages(mv::kStagePost, true);
                const uint64_t resolves0 = mv::count(mv::kSliceResolves);
                const int offOn = resolveRecord();
                const bool resolvesOk =
                    offOn <= lit / 4 && mv::count(mv::kSliceResolves) == resolves0 + 1 && errors("room resolve") == 0;
                mv::set_stages(0, true);
                const int offOff = resolveRecord();
                std::snprintf(what, sizeof(what),
                              "post: a resolve between two room textures resolves slice 1 too (%d of %d lit pixels "
                              "differ, edges)",
                              offOn, lit);
                check(resolvesOk, what);
                std::printf("d3d12 multiview gate F1b resolve: differ=%d lit=%d -> %s\n", offOn, lit,
                            resolvesOk ? "PASS" : "CHECK (see the FAIL lines)");
                std::printf("d3d12 multiview gate F1b resolve control: stage off, differ=%d -> %s\n", offOff,
                            offOff > lit / 4 ? "FAIL as it must" : "CHECK (the control passed)");
            }
            mv::frame_from(g, 1.0, 0);
        }
    }

    // Region copies between two room textures: slice 1 copied too (the game's whole-target copies carry the focus).
    {
        ComPtr<ID3D12Resource> copyTo;
        D3D12_RESOURCE_DESC cd2 = colour->GetDesc();
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &cd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&copyTo));
        const uint64_t copies0 = mv::count(mv::kSliceCopies);
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER cb[2] = {};
        cb[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_SOURCE};
        cb[1].Transition = {copyTo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                            D3D12_RESOURCE_STATE_COPY_DEST};
        r.list->ResourceBarrier(2, cb);
        D3D12_TEXTURE_COPY_LOCATION to{copyTo.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);  // (subresource 0: slice 0, as a game asks)
        for (auto& x : cb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
        r.list->ResourceBarrier(2, cb);
        r.list->Close();
        ID3D12CommandList* lists[] = {r.list.Get()};
        r.queue->ExecuteCommandLists(1, lists);
        r.wait();
        const std::vector<float> a1 = read_slice(r, colour.Get(), 1), b1 = read_slice(r, copyTo.Get(), 1);
        check(a1 == b1 && mv::count(mv::kSliceCopies) == copies0 + 1 && errors("region copy") == 0,
              "region copy: a copy of a room texture's slice 0 into another's carries slice 1 too");
    }

    // ---- F1b stage 1 (post): a full-screen post draw and a compute pass made again on slice 1 ----
    // The game's post as ACE's: a full-screen draw reads the scene colour (a room texture), a half-size veil and a 1x1
    // exposure through a small table (the room and exposure views copied from a CPU heap, the veil's made in the
    // shader-visible heap) into a room target; a compute pass reads that and writes a room UAV texture over the atlas
    // (8x8 threads). Slice 1 must hold the same passes over the focus views: the scene's focus views, the veil at the
    // eye's place each focus pixel shows, the compute pass cut to the focus views' area. Control: the stage off.
    {
        constexpr char kPostVs[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
})";
        constexpr char kPostPs[] = R"(
Texture2D<float4> A : register(t0);
Texture2D<float4> V : register(t1);
Texture2D<float4> E : register(t2);
SamplerState lin : register(s0);
float4 main(float4 pos : SV_Position) : SV_Target {
    float4 a = A.Load(int3(pos.xy, 0));
    float4 v = V.SampleLevel(lin, pos.xy / float2(128, 64), 0);
    return float4(a.xy, v.x, v.y + E.Load(int3(0, 0, 0)).x);
})";
        constexpr char kPostCs[] = R"(
Texture2D<float4> B : register(t0);
RWTexture2D<float4> C : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { C[p] = B[p] * 0.001; })";
        constexpr char kFinalCs[] = R"(
Texture2D<float4> B : register(t0);
RWTexture2D<float4> D : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { D[p] = B[p]; })";
        constexpr char kHistCs[] = R"(
Texture2D<float4> B : register(t0);
RWTexture2D<float4> C : register(u0);
RWByteAddressBuffer H : register(u1);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) { C[p] = 7; H.Store(0, 1); })";
        mv::set_stages(mv::kStagePost, true);
        const auto pvs = dxil::compile_hlsl(kPostVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
        const auto pps = dxil::compile_hlsl(kPostPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        const auto pcs = dxil::compile_hlsl(kPostCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        const auto hcs = dxil::compile_hlsl(kHistCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        const auto fcs = dxil::compile_hlsl(kFinalCs, {L"-T", L"cs_6_0", L"-E", L"main"}, &err);
        uint32_t nt[3] = {};
        const bool psv = mv::psv_numthreads(pcs.data(), pcs.size(), nt) && nt[0] == 8 && nt[1] == 8 && nt[2] == 1;
        const bool psvNotCs = !mv::psv_numthreads(pps.data(), pps.size(), nt);
        check(psv && psvNotCs, "post: a compute shader's numthreads read from its PSV0 (a pixel shader's refused)");
        constexpr char kUavPs[] = R"(
RWByteAddressBuffer H : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target { H.Store(0, 1); return float4(pos.xy, 0.0, 1.0); })";
        const auto ups = dxil::compile_hlsl(kUavPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        check(mv::psv_declares_uav(ups.data(), ups.size()) == 1 && mv::psv_declares_uav(pps.data(), pps.size()) == 0 &&
                  mv::psv_declares_uav(hcs.data(), hcs.size()) == 1 && mv::psv_declares_uav(nullptr, 0) == -1,
              "per eye: a shader's UAVs read from its PSV0 (a pixel shader writing one, the post's reading only)");
        // Root signatures: the draw's table (3 SRVs) and a static sampler; the dispatches' (SRV, UAV[, UAV]).
        D3D12_DESCRIPTOR_RANGE gr{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0, 0};
        D3D12_ROOT_PARAMETER gp{};
        gp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        gp.DescriptorTable = {1, &gr};
        D3D12_STATIC_SAMPLER_DESC smp{};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        const auto gBlob = serialize({1, &gp, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        D3D12_DESCRIPTOR_RANGE cr[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
                                        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER cp{};
        cp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cp.DescriptorTable = {2, cr};
        const auto cBlob = serialize({1, &cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        cr[1].NumDescriptors = 2;
        const auto hBlob = serialize({1, &cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        ComPtr<ID3D12RootSignature> gRoot, cRoot, hRoot;
        r.device->CreateRootSignature(0, gBlob.data(), gBlob.size(), IID_PPV_ARGS(&gRoot));
        r.device->CreateRootSignature(0, cBlob.data(), cBlob.size(), IID_PPV_ARGS(&cRoot));
        r.device->CreateRootSignature(0, hBlob.data(), hBlob.size(), IID_PPV_ARGS(&hRoot));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC fp{};
        fp.pRootSignature = gRoot.Get();
        fp.VS = {pvs.data(), pvs.size()};
        fp.PS = {pps.data(), pps.size()};
        fp.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        fp.SampleMask = UINT_MAX;
        fp.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        fp.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        fp.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        fp.NumRenderTargets = 1;
        fp.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        fp.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> postPso, csPso2, histPso, finalPso;
        r.device->CreateGraphicsPipelineState(&fp, IID_PPV_ARGS(&postPso));
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = cRoot.Get();
        cpd.CS = {pcs.data(), pcs.size()};
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso2));
        cpd.CS = {fcs.data(), fcs.size()};
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&finalPso));
        cpd.CS = {hcs.data(), hcs.size()};
        cpd.pRootSignature = hRoot.Get();
        r.device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&histPso));
        // The textures: B (room, target), C (room, target + UAV), the veil (64x32), the exposure (1x1), a buffer.
        D3D12_RESOURCE_DESC rd2 = colour->GetDesc();
        ComPtr<ID3D12Resource> bTex, cTex, dTex, veilTex, expo, hist, up2;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&bTex));
        rd2.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&cTex));
        rd2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // (the game's final output: a display format)
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd2, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                          IID_PPV_ARGS(&dTex));
        D3D12_RESOURCE_DESC vd = colour->GetDesc();
        vd.Width = kAtlasW / 2;
        vd.Height = kEye / 2;
        vd.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&veilTex));
        vd.Width = vd.Height = 1;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&expo));
        D3D12_RESOURCE_DESC hb = bd;
        hb.Width = 256;
        hb.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &hb, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          nullptr, IID_PPV_ARGS(&hist));
        const UINT vw = kAtlasW / 2, vh = kEye / 2, vpitch = vw * 16;  // (1024: 256-aligned)
        hb = bd;
        hb.Width = vpitch * vh + 512;
        hb.Flags = D3D12_RESOURCE_FLAG_NONE;
        r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &hb, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                          IID_PPV_ARGS(&up2));
        {
            float* q = nullptr;
            up2->Map(0, nullptr, reinterpret_cast<void**>(&q));
            for (UINT y = 0; y < vh; ++y)
                for (UINT x = 0; x < vw; ++x) {
                    float* px = q + (y * vpitch) / 4 + x * 4;
                    px[0] = (x + 0.5f) / vw;  // the veil's own UV: a bilinear sample of it is its coordinate
                    px[1] = (y + 0.5f) / vh;
                    px[2] = px[3] = 0;
                }
            float* e = q + (vpitch * vh) / 4;
            e[0] = 0.25f;
            e[1] = e[2] = e[3] = 0;
            up2->Unmap(0, nullptr);
        }
        r.allocator->Reset();
        r.list->Reset(r.allocator.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION vdst{veilTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            vsrc{up2.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        vsrc.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, vw, vh, 1, vpitch};
        r.list->CopyTextureRegion(&vdst, 0, 0, 0, &vsrc, nullptr);
        D3D12_TEXTURE_COPY_LOCATION edst{expo.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
            esrc{up2.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        esrc.PlacedFootprint = {vpitch * vh, {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, 256}};
        r.list->CopyTextureRegion(&edst, 0, 0, 0, &esrc, nullptr);
        r.list->Close();
        {
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        }
        // The heaps: the game's main shader-visible one (65536 or more: made with our tail), a CPU staging one.
        ComPtr<ID3D12DescriptorHeap> big, stage, postRtv;
        D3D12_DESCRIPTOR_HEAP_DESC bigDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 70000,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        r.device->CreateDescriptorHeap(&bigDesc, IID_PPV_ARGS(&big));
        D3D12_DESCRIPTOR_HEAP_DESC stageDesc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16};
        r.device->CreateDescriptorHeap(&stageDesc, IID_PPV_ARGS(&stage));
        D3D12_DESCRIPTOR_HEAP_DESC rd3{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
        r.device->CreateDescriptorHeap(&rd3, IID_PPV_ARGS(&postRtv));
        // Grown with our tail, its GetDesc still the game's size.
        const bool tail = big && big->GetDesc().NumDescriptors == 70000 && mv::heap_tail(big.Get()) > 0;
        const UINT inc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto cpuAt = [&](ID3D12DescriptorHeap* h, UINT i) {
            D3D12_CPU_DESCRIPTOR_HANDLE c = h->GetCPUDescriptorHandleForHeapStart();
            c.ptr += static_cast<SIZE_T>(i) * inc;
            return c;
        };
        auto gpuAt = [&](UINT i) {
            D3D12_GPU_DESCRIPTOR_HANDLE g2 = big->GetGPUDescriptorHandleForHeapStart();
            g2.ptr += static_cast<UINT64>(i) * inc;
            return g2;
        };
        D3D12_SHADER_RESOURCE_VIEW_DESC sv2{};
        sv2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        sv2.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv2.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv2.Texture2D.MipLevels = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv2{};
        uv2.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        uv2.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        D3D12_UNORDERED_ACCESS_VIEW_DESC hv{};
        hv.Format = DXGI_FORMAT_R32_TYPELESS;
        hv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        hv.Buffer = {0, 64, 0, 0, D3D12_BUFFER_UAV_FLAG_RAW};
        r.device->CreateShaderResourceView(colour.Get(), &sv2, cpuAt(stage.Get(), 0));  // scene colour: copied
        r.device->CreateShaderResourceView(expo.Get(), &sv2, cpuAt(stage.Get(), 2));    // exposure: copied
        r.device->CreateShaderResourceView(bTex.Get(), &sv2, cpuAt(stage.Get(), 3));
        r.device->CreateUnorderedAccessView(cTex.Get(), nullptr, &uv2, cpuAt(stage.Get(), 4));
        r.device->CreateUnorderedAccessView(hist.Get(), nullptr, &hv, cpuAt(stage.Get(), 5));
        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 100), cpuAt(stage.Get(), 0),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 101));  // the veil: in the heap itself
        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CopyDescriptorsSimple(2, cpuAt(big.Get(), 200), cpuAt(stage.Get(), 3),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CopyDescriptorsSimple(3, cpuAt(big.Get(), 300), cpuAt(stage.Get(), 3),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CreateShaderResourceView(cTex.Get(), &sv2, cpuAt(stage.Get(), 7));
        D3D12_UNORDERED_ACCESS_VIEW_DESC dv2 = uv2;
        dv2.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        r.device->CreateUnorderedAccessView(dTex.Get(), nullptr, &dv2, cpuAt(stage.Get(), 8));
        r.device->CopyDescriptorsSimple(2, cpuAt(big.Get(), 500), cpuAt(stage.Get(), 7),
                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.device->CreateRenderTargetView(bTex.Get(), &rv, cpuAt(postRtv.Get(), 0));
        D3D12_CPU_DESCRIPTOR_HANDLE bRtv = postRtv->GetCPUDescriptorHandleForHeapStart(), cRtv = bRtv;
        cRtv.ptr += r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        r.device->CreateRenderTargetView(cTex.Get(), &rv, cRtv);
        std::printf("d3d12 multiview gate F1b heap: get_desc=%u tail=%u -> %s\n",
                    big ? big->GetDesc().NumDescriptors : 0, big ? mv::heap_tail(big.Get()) : 0,
                    tail ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf("d3d12 multiview gate F1b heap control: a CPU heap of 16 (below 65536) grown=%u -> %s\n",
                    mv::heap_tail(stage.Get()), mv::heap_tail(stage.Get()) ? "CHECK (grown)" : "FAIL as it must");
        check(tail && errors("post setup") == 0,
              "post: the game's main shader-visible heap made with our tail, its GetDesc the game's 70000; views "
              "recorded; no debug layer error");

        // The game's post list: B and C cleared, the full-screen draw over `vp`, the compute pass (or the histogram
        // one) over the atlas.
        auto postRecord = [&](const D3D12_VIEWPORT& vp, bool histogram, bool final = false) {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), postPso.Get());
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            D3D12_RESOURCE_BARRIER b3[3] = {};
            b3[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(3, b3);
            const float clearB[4] = {-2, -2, -2, -2}, clearC[4] = {-3, -3, -3, -3};
            r.list->ClearRenderTargetView(cRtv, clearC, 0, nullptr);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            const D3D12_RECT sc{static_cast<LONG>(vp.TopLeftX), 0, static_cast<LONG>(vp.TopLeftX + vp.Width),
                                LONG(kEye)};
            r.list->RSSetViewports(1, &vp);
            r.list->RSSetScissorRects(1, &sc);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(100));
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            D3D12_RESOURCE_BARRIER b2[2] = {};
            b2[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            b2[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(2, b2);
            r.list->SetPipelineState(histogram ? histPso.Get() : csPso2.Get());
            r.list->SetComputeRootSignature(histogram ? hRoot.Get() : cRoot.Get());
            r.list->SetComputeRootDescriptorTable(0, gpuAt(histogram ? 300 : 200));
            r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
            D3D12_RESOURCE_STATES cAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            if (final) {  // the game's last pass: C into its display-format output D
                D3D12_RESOURCE_BARRIER fb[2] = {};
                fb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                r.list->ResourceBarrier(2, fb);
                r.list->SetPipelineState(finalPso.Get());
                r.list->SetComputeRootSignature(cRoot.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(500));
                r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET};
                r.list->ResourceBarrier(1, &fb[1]);
                cAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            b2[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
            b2[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, cAfter,
                                D3D12_RESOURCE_STATE_RENDER_TARGET};
            r.list->ResourceBarrier(2, b2);
            for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(3, b3);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        // The expected slice 1: the veil as our resample leaves it (each texel the veil at the eye UV its centre shows)
        // then sampled bilinearly by the pass, emulated (a bilinear sample of a linear ramp is its clamped coordinate).
        auto ramp = [](double t, double n) { return (std::clamp(t, 0.0, n - 1) + 0.5) / n; };
        auto ours = [&](int i, int j, int c) {
            i = std::clamp(i, 0, int(vw) - 1);
            j = std::clamp(j, 0, int(vh) - 1);
            double eu = 0, ev = 0;
            mv::veil_eye_uv(used, (i + 0.5) / vw, (j + 0.5) / vh, eu, ev);
            return c == 0 ? ramp(eu * vw - 0.5, vw) : ramp(ev * vh - 0.5, vh);
        };
        auto sampled = [&](double u, double v, int c) {
            const double tx = u * vw - 0.5, ty = v * vh - 0.5;
            const int i0 = static_cast<int>(std::floor(tx)), j0 = static_cast<int>(std::floor(ty));
            const double fx = tx - i0, fy = ty - j0;
            return (ours(i0, j0, c) * (1 - fx) + ours(i0 + 1, j0, c) * fx) * (1 - fy) +
                   (ours(i0, j0 + 1, c) * (1 - fx) + ours(i0 + 1, j0 + 1, c) * fx) * fy;
        };
        record(true);  // the scene: slice 1 holds both focus views
        mv::frame_from(g, 1.0, 0);
        const std::vector<float> a0 = read_slice(r, colour.Get(), 0), a1 = read_slice(r, colour.Get(), 1);
        const uint64_t draws0 = mv::count(mv::kPostDraws), disp0 = mv::count(mv::kPostDispatches),
                       veils0 = mv::count(mv::kVeilsResampled);
        const D3D12_VIEWPORT whole{0, 0, float(kAtlasW), float(kEye), 0, 1};
        postRecord(whole, false);
        const std::vector<float> b0 = read_slice(r, bTex.Get(), 0), b1 = read_slice(r, bTex.Get(), 1),
                                 c1 = read_slice(r, cTex.Get(), 1);
        int eyeWrong = 0, drawWrong = 0, veilWrong = 0, outsideTouched = 0, dispatchWrong = 0, cutTouched = 0;
        const UINT areaW = 2 * used.focusW, areaH = used.focusH;
        for (UINT y = 0; y < kEye; ++y)
            for (UINT x = 0; x < kAtlasW; ++x) {
                const size_t i = (y * kAtlasW + x) * 4;
                const double u = (x + 0.5) / kAtlasW, v = (y + 0.5) / kEye;
                eyeWrong += close_to(b0[i], a0[i], 1e-4) && close_to(b0[i + 1], a0[i + 1], 1e-4) &&
                                    close_to(b0[i + 2], ramp(u * vw - 0.5, vw), 2e-3) &&
                                    close_to(b0[i + 3], ramp(v * vh - 0.5, vh) + 0.25, 2e-3)
                                ? 0
                                : 1;
                if (x < areaW && y < areaH) {
                    drawWrong += close_to(b1[i], a1[i], 1e-4) && close_to(b1[i + 1], a1[i + 1], 1e-4) ? 0 : 1;
                    veilWrong += close_to(b1[i + 2], sampled(u, v, 0), 2e-3) &&
                                         close_to(b1[i + 3], sampled(u, v, 1) + 0.25, 2e-3)
                                     ? 0
                                     : 1;
                    dispatchWrong +=
                        close_to(c1[i], b1[i] * 0.001, 1e-6) && close_to(c1[i + 3], b1[i + 3] * 0.001, 1e-6) ? 0 : 1;
                } else {
                    outsideTouched += b1[i] == -2.0f ? 0 : 1;
                    cutTouched += c1[i] == -3.0f ? 0 : 1;
                }
            }
        const bool counted = mv::count(mv::kPostDraws) == draws0 + 1 && mv::count(mv::kPostDispatches) == disp0 + 1 &&
                             mv::count(mv::kVeilsResampled) == veils0 + 1;
        std::snprintf(
            what, sizeof(what),
            "post: slice 0 as the game drew it (%d wrong); slice 1: the draw over the focus views (%d wrong), "
            "the veil resampled (%d wrong), the dispatch cut to them (%d wrong); outside untouched (%d, %d)",
            eyeWrong, drawWrong, veilWrong, dispatchWrong, outsideTouched, cutTouched);
        check(eyeWrong == 0 && drawWrong == 0 && veilWrong == 0 && dispatchWrong == 0 && outsideTouched == 0 &&
                  cutTouched == 0 && counted && errors("post draw and dispatch") == 0,
              what);
        // The slice probe on that first doubled dispatch (read once its list has run: the next frame): slice 0 left as
        // the game's dispatch wrote it, slice 1 its own.
        mv::frame_from(g, 1.0, 0);
        uint32_t probes = 0, changed = 0, differs = 0;
        mv::probe_last(probes, changed, differs);
        std::printf(
            "d3d12 multiview gate F1b probe: probes=%u slice0_changed=%u slice1_differs=%u post_on=%d -> %s\n", probes,
            changed, differs, mv::post_on() ? 1 : 0,
            probes >= 1 && changed == 0 && differs > 0 && mv::post_on() ? "PASS" : "CHECK (see the FAIL lines)");
        std::printf(
            "d3d12 multiview gate F1b probe control: slice 1 against slice 0 differs in %u words (a compare that "
            "saw none would pass any slice 1) -> %s\n",
            differs, differs > 0 ? "FAIL as it must" : "CHECK (the control saw no difference)");
        check(probes >= 1 && changed == 0 && differs > 0 && mv::post_on() && errors("slice probe") == 0,
              "post: the slice probe finds slice 0 unchanged by our doubled dispatch and slice 1 its own; stage 1 on");
        // One eye's full-screen draw: its own focus view only (the viewport moved over it).
        postRecord({float(kEye), 0, float(kEye), float(kEye), 0, 1}, false);
        const std::vector<float> r1 = read_slice(r, bTex.Get(), 1);
        int rightWrong = 0;
        for (UINT y = 0; y < areaH; ++y)
            for (UINT x = 0; x < areaW; ++x) {
                const size_t i = (y * kAtlasW + x) * 4;
                rightWrong += x >= used.focusW ? (close_to(r1[i], a1[i], 1e-4) ? 0 : 1) : (r1[i] == -2.0f ? 0 : 1);
            }
        std::snprintf(what, sizeof(what),
                      "post: the right eye's full-screen draw drawn over the right focus view only (%d wrong)",
                      rightWrong);
        check(rightWrong == 0 && errors("post one eye") == 0, what);
        // A dispatch that writes a buffer too (a histogram): never doubled.
        const uint64_t single0 = mv::count(mv::kPostSingle);
        postRecord(whole, true);
        const std::vector<float> h1 = read_slice(r, cTex.Get(), 1);
        int histTouched = 0;
        for (UINT y = 0; y < areaH; ++y)
            for (UINT x = 0; x < areaW; ++x) histTouched += h1[(y * kAtlasW + x) * 4] == -3.0f ? 0 : 1;
        check(histTouched == 0 && mv::count(mv::kPostSingle) > single0 && errors("post histogram") == 0,
              "post: a dispatch writing a buffer too (a histogram) is never made on slice 1");
        // The same post dispatch on a compute list (async compute): kept single.
        {
            ComPtr<ID3D12CommandQueue> cq;
            ComPtr<ID3D12CommandAllocator> ca;
            ComPtr<ID3D12GraphicsCommandList> cl;
            const D3D12_COMMAND_QUEUE_DESC cqd{D3D12_COMMAND_LIST_TYPE_COMPUTE};
            r.device->CreateCommandQueue(&cqd, IID_PPV_ARGS(&cq));
            r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&ca));
            r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, ca.Get(), nullptr, IID_PPV_ARGS(&cl));
            // Direct: C cleared (both slices), B to a shader read, C to a UAV; compute: the dispatch; direct: back.
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            const float clearC[4] = {-3, -3, -3, -3};
            r.list->ClearRenderTargetView(cRtv, clearC, 0, nullptr);
            D3D12_RESOURCE_BARRIER cb2[2] = {};
            cb2[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
            cb2[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(2, cb2);
            r.list->Close();
            ID3D12CommandList* one[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, one);
            r.wait();
            const uint64_t single1 = mv::count(mv::kPostSingle), disp1 = mv::count(mv::kPostDispatches);
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            cl->SetDescriptorHeaps(1, hs);
            cl->SetPipelineState(csPso2.Get());
            cl->SetComputeRootSignature(cRoot.Get());
            cl->SetComputeRootDescriptorTable(0, gpuAt(200));
            cl->Dispatch(kAtlasW / 8, kEye / 8, 1);
            cl->Close();
            ID3D12CommandList* two[] = {cl.Get()};
            cq->ExecuteCommandLists(1, two);
            ComPtr<ID3D12Fence> cf;
            r.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cf));
            cq->Signal(cf.Get(), 1);
            r.queue->Wait(cf.Get(), 1);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            for (auto& x : cb2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(2, cb2);
            r.list->Close();
            r.queue->ExecuteCommandLists(1, one);
            r.wait();
            const std::vector<float> k1 = read_slice(r, cTex.Get(), 1);
            int asyncTouched = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x) asyncTouched += k1[(y * kAtlasW + x) * 4] == -3.0f ? 0 : 1;
            const bool asyncSingle =
                asyncTouched == 0 && mv::count(mv::kPostSingle) > single1 && mv::count(mv::kPostDispatches) == disp1;
            std::printf("d3d12 multiview gate F1b async: touched=%d kept_single=%d -> %s\n", asyncTouched,
                        asyncSingle ? 1 : 0, asyncSingle ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf(
                "d3d12 multiview gate F1b async control: the same dispatch on the direct list doubled "
                "(dispatch_wrong=%d) -> %s\n",
                dispatchWrong, dispatchWrong == 0 ? "FAIL as it must" : "CHECK");
            check(asyncSingle && errors("post async compute") == 0,
                  "post: the same dispatch on a compute list (async compute) is kept single, slice 1 untouched");
        }
        // A full-screen one-eye draw stage 1 keeps single (a table slot never recorded) isn't stage 2's: with stage 2
        // on, it isn't made again into the focus view as a per-eye draw.
        {
            mv::set_stages(mv::kStagePost | mv::kStagePerEye, true);
            ComPtr<ID3D12PipelineState> postPso2;  // (made with stage 2 on: a per-eye twin job kept for it)
            r.device->CreateGraphicsPipelineState(&fp, IID_PPV_ARGS(&postPso2));
            const uint64_t perEyeR0 = mv::count(mv::kPerEyeDoubled), waiting0 = mv::count(mv::kPerEyeWaiting),
                           single2 = mv::count(mv::kPostSingle);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), postPso2.Get());
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            const D3D12_VIEWPORT right{float(kEye), 0, float(kEye), float(kEye), 0, 1};
            const D3D12_RECT rsc{LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)};
            r.list->RSSetViewports(1, &right);
            r.list->RSSetScissorRects(1, &rsc);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(600));  // (slots never written: not recorded)
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);  // (recorded, never run: its table names nothing)
            r.list->Close();
            const bool notPerEye = mv::count(mv::kPerEyeDoubled) == perEyeR0 &&
                                   mv::count(mv::kPerEyeWaiting) == waiting0 && mv::count(mv::kPostSingle) > single2;
            check(notPerEye, "post: a full-screen draw stage 1 keeps single isn't taken by stage 2");
            mv::set_stages(mv::kStagePost, true);
        }
        // The focus image: slice 1 of the last doubled pass's output in a display format (D, C copied into UNORM), as
        // it is. Control: a frame whose doubled outputs are all HDR intermediates holds it.
        mv::set_stages(mv::kStagePost, false);
        postRecord(whole, false);
        mv::frame_from(g, 1.0, 0);  // (only C, a float output: no display output, the image held)
        ID3D12Resource* heldImage = nullptr;
        D3D12_RESOURCE_STATES heldState{};
        const bool hdrHeld = !mv::debug_image(heldImage, heldState) && mv::count(mv::kPostHeld) > 0;
        {  // (the held line says apart what the luma check holds and what a stale read does)
            const int split = log_count("the luma check doesn't hold it"),
                      merged = log_count("the luma check holds it");
            std::printf("d3d12 multiview gate F1b held line: the check's verdict named apart, lines %d -> %s\n", split,
                        split > 0 && merged == 0 ? "PASS" : "CHECK");
            check(split > 0 && merged == 0,
                  "post: the held line names the luma check's verdict apart from stale reads");
        }
        postRecord(whole, false, true);
        mv::frame_from(g, 1.0, 0);  // (the final source: last frame's last doubled output in a display format)
        postRecord(whole, false, true);
        const std::vector<float> f1 = read_slice(r, cTex.Get(), 1);
        ID3D12Resource* fin = nullptr;
        D3D12_RESOURCE_STATES finState{};
        int imageWrong = -1;
        const uint64_t copies0 = mv::count(mv::kFinalCopies);
        if (mv::debug_image(fin, finState) && fin && fin->GetDesc().Width == areaW) {
            const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC rbd = bd;
            rbd.Width = 256 * areaH;
            ComPtr<ID3D12Resource> back;
            r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&back));
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {fin, 0, finState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, areaW, areaH, 1, 256};
            D3D12_TEXTURE_COPY_LOCATION src{fin, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            r.list->ResourceBarrier(1, &b);
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
            uint8_t* q = nullptr;
            back->Map(0, nullptr, reinterpret_cast<void**>(&q));
            imageWrong = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x)
                    for (int c = 0; c < 3; ++c)
                        imageWrong += close_to(q[y * 256 + x * 4 + c] / 255.0,
                                               std::clamp(f1[(y * kAtlasW + x) * 4 + c], 0.0f, 1.0f), 1.5 / 255)
                                          ? 0
                                          : 1;
            back->Unmap(0, nullptr);
        }
        std::snprintf(
            what, sizeof(what),
            "post: the focus image is slice 1 of the game's last post output, as it is (%d wrong; %llu copies)",
            imageWrong, static_cast<unsigned long long>(copies0));
        check(imageWrong == 0 && copies0 >= 1 && errors("post focus image") == 0, what);
        std::printf(
            "d3d12 multiview gate F1b post image control: last frame's doubled outputs all HDR, image %s -> %s\n",
            hdrHeld ? "held" : "shown", hdrHeld ? "FAIL as it must" : "CHECK (an HDR intermediate composed)");
        check(hdrHeld, "post: no focus image from a frame whose doubled outputs are all HDR intermediates");
        std::printf(
            "d3d12 multiview gate F1b post: eyes_wrong=%d draw_wrong=%d veil_wrong=%d dispatch_wrong=%d "
            "outside_touched=%d cut_outside_touched=%d right_eye_wrong=%d histogram_touched=%d image_wrong=%d "
            "-> %s\n",
            eyeWrong, drawWrong, veilWrong, dispatchWrong, outsideTouched, cutTouched, rightWrong, histTouched,
            imageWrong,
            eyeWrong + drawWrong + veilWrong + dispatchWrong + outsideTouched + cutTouched + rightWrong + histTouched +
                        imageWrong ==
                    0
                ? "PASS"
                : "CHECK (see the FAIL lines)");
        // ---- The final pass: the image the game submits to OpenXR (a swap chain image, not a room texture) written by
        // a full-screen draw reading the room (a tonemap with FXAA off). Traced back from the submitted image, the draw
        // is made again into a texture of ours: its focus views are the focus image (slice 1's content, sRGB-encoded as
        // the game's view writes it), the game's image as the game drew it. Control: the image not submitted. Then the
        // fallback: 30 frames without a post source compose the debug view; the final pass back takes over again.
        {
            mv::set_stages(mv::kStagePost, false);
            D3D12_RESOURCE_DESC sd = colour->GetDesc();
            sd.DepthOrArraySize = 1;
            sd.MipLevels = 1;
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            sd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            ComPtr<ID3D12Resource> sw;  // (a shared heap, as a runtime's swap chain image: never a room texture)
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_SHARED, &sd, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                              nullptr, IID_PPV_ARGS(&sw));
            static const int chainKey = 0;
            ID3D12Resource* swImages[] = {sw.Get()};
            mv::swapchain_images(&chainKey, swImages, 1);
            ComPtr<ID3D12DescriptorHeap> swHeap;
            const D3D12_DESCRIPTOR_HEAP_DESC shd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
            r.device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&swHeap));
            const D3D12_CPU_DESCRIPTOR_HANDLE swRtv = swHeap->GetCPUDescriptorHandleForHeapStart();
            D3D12_RENDER_TARGET_VIEW_DESC srv8{};
            srv8.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            srv8.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            r.device->CreateRenderTargetView(sw.Get(), &srv8, swRtv);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC tp = fp;
            tp.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            ComPtr<ID3D12PipelineState> tonemapPso;
            r.device->CreateGraphicsPipelineState(&tp, IID_PPV_ARGS(&tonemapPso));
            const mv::SubmittedView views[2] = {{&chainKey, 0, 0, int32_t(kEye), int32_t(kEye)},
                                                {&chainKey, int32_t(kEye), 0, int32_t(kEye), int32_t(kEye)}};
            auto tonemap = [&]() {  // the game's last pass: the room's scene colour into the submitted image
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), tonemapPso.Get());
                ID3D12DescriptorHeap* hs[] = {big.Get()};
                r.list->SetDescriptorHeaps(1, hs);
                D3D12_RESOURCE_BARRIER b3[3] = {};
                b3[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                r.list->ResourceBarrier(3, b3);
                const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
                r.list->ClearRenderTargetView(swRtv, grey, 0, nullptr);
                r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                r.list->RSSetViewports(1, &whole);
                r.list->RSSetScissorRects(1, &sc);
                r.list->SetGraphicsRootSignature(gRoot.Get());
                r.list->SetGraphicsRootDescriptorTable(0, gpuAt(100));
                r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                r.list->DrawInstanced(3, 1, 0, 0);
                for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                r.list->ResourceBarrier(3, b3);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            // An 8-bit texture's bytes (row pitch 512), from `state`.
            auto bytes8 = [&](ID3D12Resource* t, D3D12_RESOURCE_STATES state, UINT w, UINT h, DXGI_FORMAT f) {
                const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                D3D12_RESOURCE_DESC rbd = bd;
                rbd.Width = 512ull * h;
                ComPtr<ID3D12Resource> back;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&back));
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER b{};
                b.Transition = {t, 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION dst{back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                dst.PlacedFootprint.Footprint = {f, w, h, 1, 512};
                D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                r.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                r.list->ResourceBarrier(1, &b);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
                std::vector<uint8_t> out(512ull * h);
                uint8_t* q = nullptr;
                back->Map(0, nullptr, reinterpret_cast<void**>(&q));
                std::memcpy(out.data(), q, out.size());
                back->Unmap(0, nullptr);
                return out;
            };
            auto srgb = [](float c) {
                const double v = std::clamp(static_cast<double>(c), 0.0, 1.0);
                return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055;
            };
            // Control first: the image not submitted as a projection view, the draw stays single.
            mv::submitted(nullptr, 0);
            const uint64_t passes0 = mv::final_passes();
            tonemap();
            const bool controlSingle = mv::final_passes() == passes0;
            std::printf("d3d12 multiview gate F1b final pass control: the image not submitted, doubled=%llu -> %s\n",
                        static_cast<unsigned long long>(mv::final_passes() - passes0),
                        controlSingle ? "FAIL as it must" : "CHECK (doubled)");
            check(controlSingle, "final pass: a draw into a swap chain image not submitted stays single");
            mv::submitted(views, 2);
            postRecord(whole, false);  // (B: the same pass into a room texture, the expected slice 0 and 1)
            const std::vector<float> fb0 = read_slice(r, bTex.Get(), 0), fb1 = read_slice(r, bTex.Get(), 1);
            tonemap();
            const bool doubled = mv::final_passes() == passes0 + 1;
            mv::frame_from(g, 1.0, 0);
            const int fromFinal = mv::post_source();
            const std::vector<uint8_t> game =
                bytes8(sw.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, kAtlasW, kEye, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            int gameWrong = 0, finalWrong = -1, handed = -1;
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = 0; x < kAtlasW; ++x)
                    for (int c = 0; c < 3; ++c)
                        gameWrong +=
                            close_to(game[y * 512 + x * 4 + c] / 255.0, srgb(fb0[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                ? 0
                                : 1;
            ID3D12Resource* img = nullptr;
            D3D12_RESOURCE_STATES imgState{};
            const uint64_t serial0 = mv::debug_serial();
            if (mv::debug_image(img, imgState) && img && img->GetDesc().Width == areaW) {
                // (handed in the submitted image's own format: the compositor reads it as it reads the eyes)
                handed = static_cast<int>(img->GetDesc().Format);
                const std::vector<uint8_t> q = bytes8(img, imgState, areaW, areaH, img->GetDesc().Format);
                finalWrong = 0;
                for (UINT y = 0; y < areaH; ++y)
                    for (UINT x = 0; x < areaW; ++x)
                        for (int c = 0; c < 3; ++c)
                            finalWrong += close_to(q[y * 512 + x * 4 + c] / 255.0, srgb(fb1[(y * kAtlasW + x) * 4 + c]),
                                                   1.5 / 255)
                                              ? 0
                                              : 1;
            }
            const bool finalOk = doubled && fromFinal == 2 && gameWrong == 0 && finalWrong == 0 &&
                                 handed == static_cast<int>(sw->GetDesc().Format) && mv::debug_serial() >= serial0 &&
                                 errors("final pass") == 0;
            std::printf(
                "d3d12 multiview gate F1b final pass: doubled=%d source=%d game_wrong=%d image_wrong=%d of %u "
                "handed_fmt=%d -> %s\n",
                doubled ? 1 : 0, fromFinal, gameWrong, finalWrong, areaW * areaH * 3, handed,
                finalOk ? "PASS" : "CHECK (see the FAIL lines)");
            check(finalOk,
                  "final pass: the draw into the submitted image made again into our texture (the focus image its "
                  "slice-1 content, sRGB as the game's view writes it), the game's image untouched, no debug layer "
                  "error");
            // The check ([experiment] ace_multiview_check): the focus image against the eye at the box edge, read back
            // after the final pass's list ran (never a stall), judged a frame on.
            {
                mv::set_check(true);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                double cf = 0, ce = 0, ratio = 0;
                bool checkHeld = false;
                const bool read = mv::check_last(cf, ce, ratio, checkHeld);
                const bool checkOk = read && ratio >= 0.9 && ratio <= 1.1 && !checkHeld && errors("check") == 0;
                std::printf("d3d12 multiview gate F1b check: read=%d focus=%.3f eye=%.3f ratio=%.2f held=%d -> %s\n",
                            read ? 1 : 0, cf, ce, ratio, checkHeld ? 1 : 0, checkOk ? "PASS" : "CHECK (see above)");
                check(checkOk, "check: the focus image's box edge read back and matched against the eye's");
                mv::set_check(false);
            }
            // ---- focus_aa's deferred redraw through the shipped hooks. Lists recorded on two threads (A moves the
            // scene colour room as a scene list would; B is the final pass) and submitted through the hooked queue.
            // Nothing of ours is recorded into them beyond the redraw that stands (the focus image always exists);
            // our deferred list after the game's call runs the queued focus AA (a fake upscaler of the mod's writing a
            // known pattern), hands it back into slice 1 and draws the final pass again over our texture: the pattern
            // reaches the focus image. Also: work queued in an earlier call, a list reset after its capture, two
            // threads submitting on one queue, and controls (a texture no barrier set, a simultaneous-access room).
            {
                // two patterns (not atlas-sized: never rooms), cleared to known colours, then COPY_SOURCE
                D3D12_RESOURCE_DESC patDesc = colour->GetDesc();
                patDesc.Width = kAtlasW + 2;
                patDesc.DepthOrArraySize = 1;
                patDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                ComPtr<ID3D12Resource> pat[2];
                ComPtr<ID3D12DescriptorHeap> patRtv;
                const D3D12_DESCRIPTOR_HEAP_DESC prd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
                r.device->CreateDescriptorHeap(&prd, IID_PPV_ARGS(&patRtv));
                const UINT rtvInc = r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                const float colours[2][4] = {{0.9f, 0.1f, 0.2f, 1}, {0.1f, 0.8f, 0.9f, 1}};
                for (int i = 0; i < 2; ++i) {
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &patDesc,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&pat[i]));
                    D3D12_CPU_DESCRIPTOR_HANDLE h = patRtv->GetCPUDescriptorHandleForHeapStart();
                    h.ptr += i * rtvInc;
                    r.device->CreateRenderTargetView(pat[i].Get(), nullptr, h);
                    r.list->ClearRenderTargetView(h, colours[i], 0, nullptr);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {pat[i].Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(1, &b);
                }
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                struct Fake {
                    ID3D12Resource* pattern = nullptr;
                    int calls = 0;
                } fake;
                const auto fakeUpscale = [](void* context, const mv::FocusUpscale& u) -> bool {
                    auto* f = static_cast<Fake*>(context);
                    if (!f->pattern || !u.list || !u.output) return false;
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST};
                    u.list->ResourceBarrier(1, &b);
                    D3D12_TEXTURE_COPY_LOCATION to{u.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                        from{f->pattern, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                    const D3D12_BOX box{0, 0, 0, u.width, u.height, 1};
                    u.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    u.list->ResourceBarrier(1, &b);
                    ++f->calls;
                    return true;
                };
                mv::set_focus_upscaler(fakeUpscale, &fake);
                mv::set_stages(mv::kStagePost | mv::kStageDlss, false);
                mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                ComPtr<ID3D12CommandAllocator> aAlloc, bAlloc;
                ComPtr<ID3D12GraphicsCommandList> aList, bList;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&aAlloc));
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&bAlloc));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, aAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&aList));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, bAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&bList));
                aList->Close();
                bList->Close();
                ID3D12Resource* extra = nullptr;  // (a control's texture in slot 102, moved by B when `extraMove`)
                bool extraMove = false;
                ID3D12Resource* jobTarget[2] = {colour.Get(), colour.Get()};  // (the jobs' hand-back targets)
                ID3D12Resource* writeAfter = nullptr;  // (a texture A copies into `writeInto` after its jobs)
                ID3D12Resource* writeInto = nullptr;   // (a room the jobs read as depth, which the final pass doesn't)
                ID3D12Resource* jobDepth = colour.Get();
                auto recordA = [&](bool queueJobs) {  // the scene colour room moved and back (a scene list's copy)
                    aAlloc->Reset();
                    aList->Reset(aAlloc.Get(), nullptr);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    aList->ResourceBarrier(1, &b);
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    aList->ResourceBarrier(1, &b);
                    for (int e = 0; queueJobs && e < 2; ++e)
                        mv::queue_focus_job_for_tests(aList.Get(), e, colour.Get(), jobDepth, colour.Get(),
                                                      jobTarget[e]);
                    if (writeAfter) {  // (an input room written after the trigger, slice 0, as ACE's composite)
                        D3D12_RESOURCE_BARRIER w{};
                        w.Transition = {writeInto, 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_COPY_DEST};
                        aList->ResourceBarrier(1, &w);
                        D3D12_TEXTURE_COPY_LOCATION to{writeInto, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            from{writeAfter, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                        const D3D12_BOX box{0, 0, 0, 8, 8, 1};
                        aList->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
                        std::swap(w.Transition.StateBefore, w.Transition.StateAfter);
                        aList->ResourceBarrier(1, &w);
                    }
                    aList->Close();
                };
                // The final pass's variants (the controls): its pipeline and root signature, a root UAV, predication,
                // a blend factor; and a list C after B in the same call.
                ID3D12PipelineState* bPso = tonemapPso.Get();
                ID3D12RootSignature* bRoot = gRoot.Get();
                D3D12_GPU_VIRTUAL_ADDRESS bRootUav = 0;
                ID3D12Resource* bPredicate = nullptr;
                bool bBlendSet = false;
                const float bBlend[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                std::function<void(ID3D12GraphicsCommandList*)> recordC;
                ComPtr<ID3D12CommandAllocator> cAlloc;
                ComPtr<ID3D12GraphicsCommandList> cList;
                r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cAlloc));
                r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cAlloc.Get(), nullptr,
                                            IID_PPV_ARGS(&cList));
                cList->Close();
                auto recordB = [&](bool arm) {  // the final pass into the submitted image (as tonemap above)
                    bAlloc->Reset();
                    bList->Reset(bAlloc.Get(), bPso);
                    ID3D12GraphicsCommandList* bl = bList.Get();
                    ID3D12DescriptorHeap* hs[] = {big.Get()};
                    bl->SetDescriptorHeaps(1, hs);
                    D3D12_RESOURCE_BARRIER b4[4] = {};
                    b4[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b4[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b4[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b4[3].Transition = {extra, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    const UINT nb = extraMove ? 4 : 3;
                    bl->ResourceBarrier(nb, b4);
                    for (int e = 0; arm && e < 2; ++e) {  // (the mod's observer after the game's upscaler call)
                        mv::FocusAaInputs in;
                        in.list = bl;
                        in.eye = e;
                        in.colour = in.depth = in.motion = colour.Get();
                        in.gameOutput = colour.Get();
                        mv::focus_aa_arm(in);
                    }
                    const float grey[4] = {0.5f, 0.5f, 0.5f, 1};
                    bl->ClearRenderTargetView(swRtv, grey, 0, nullptr);
                    bl->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                    const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                    bl->RSSetViewports(1, &whole);
                    bl->RSSetScissorRects(1, &sc);
                    bl->SetGraphicsRootSignature(bRoot);
                    bl->SetGraphicsRootDescriptorTable(0, gpuAt(100));
                    if (bRootUav) bl->SetGraphicsRootUnorderedAccessView(1, bRootUav);
                    if (bBlendSet) bl->OMSetBlendFactor(bBlend);
                    bl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    if (bPredicate) bl->SetPredication(bPredicate, 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
                    bl->DrawInstanced(3, 1, 0, 0);
                    if (bPredicate) bl->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
                    for (auto& x : b4) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    bl->ResourceBarrier(nb, b4);
                    bl->Close();
                };
                auto both = [&](bool arm) {  // recorded on two threads, one call
                    std::thread ta([&] { recordA(false); });
                    std::thread tb([&] { recordB(arm); });
                    ta.join();
                    tb.join();
                    if (recordC) {
                        cAlloc->Reset();
                        cList->Reset(cAlloc.Get(), nullptr);
                        recordC(cList.Get());
                        cList->Close();
                    }
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get(), cList.Get()};
                    r.queue->ExecuteCommandLists(recordC ? 3 : 2, lists);
                    r.wait();
                };
                auto focusImage = [&]() {  // the focus image's bytes (empty: none)
                    mv::frame_from(g, 1.0, 0);
                    ID3D12Resource* img = nullptr;
                    D3D12_RESOURCE_STATES st{};
                    if (!mv::debug_image(img, st) || !img || img->GetDesc().Width != areaW)
                        return std::vector<uint8_t>{};
                    return bytes8(img, st, areaW, areaH, img->GetDesc().Format);
                };
                auto wrongVsNoAa = [&](const std::vector<uint8_t>& q) {  // pixels unlike the image without AA
                    if (q.empty()) return -1;
                    int wrong = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                wrong += close_to(q[y * 512 + x * 4 + c] / 255.0, srgb(fb1[(y * kAtlasW + x) * 4 + c]),
                                                  1.5 / 255)
                                             ? 0
                                             : 1;
                    return wrong;
                };
                auto differ = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                    if (a.empty() || b.empty()) return -1;
                    int n = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                n += std::abs(int(a[y * 512 + x * 4 + c]) - int(b[y * 512 + x * 4 + c])) > 2 ? 1 : 0;
                    return n;
                };
                const int total = static_cast<int>(areaW * areaH * 3);
                uint64_t l0 = 0, fin0 = 0, x0 = 0, l1 = 0, fin1 = 0, x1 = 0, v0 = 0, d0 = 0, v1 = 0, d1 = 0;
                // 1: no AA queued: the deferred redraw alone, the image as the in-list one made it
                mv::deferred_counts(l0, fin0, x0);
                both(false);
                mv::deferred_counts(l1, fin1, x1);
                const int plainWrong = wrongVsNoAa(focusImage());
                const bool plainOk = l1 == l0 + 1 && fin1 == fin0 + 1 && x1 == x0 && plainWrong == 0;
                // 2: the AA armed after B's "upscaler", the fake writing pattern 1, then pattern 2
                fake.pattern = pat[0].Get();
                mv::deferred_views(v0, d0);
                both(true);
                mv::deferred_views(v1, d1);
                const std::vector<uint8_t> img1 = focusImage();
                fake.pattern = pat[1].Get();
                both(true);
                const std::vector<uint8_t> img2 = focusImage();
                const int aa1 = wrongVsNoAa(img1), aa12 = differ(img1, img2);
                const bool aaOk = v1 == v0 + 2 && d1 == d0 && fake.calls >= 4 && aa1 > total / 4 && aa12 > total / 4;
                // 2b: frame generation's inputs (the mod's start framegen=1): the deferred list copies focus_aa's
                // vectors and depth of each focus view into the provider's ring right after it ran, the trigger the
                // eyes' upscaler inputs; both handed fresh with the focus image of their frame, once. Control: the
                // provider off copies nothing (what today's core does).
                {
                    const mv::FramegenCounts fc0 = mv::framegen_counts();
                    mv::set_framegen_for_tests(true);
                    fake.pattern = pat[0].Get();
                    both(true);
                    (void)focusImage();
                    const mv::FramegenCounts fc1 = mv::framegen_counts();
                    mv::FramegenView f2, f3, e0, again2;
                    const bool got2 = mv::framegen_view(2, f2), got3 = mv::framegen_view(3, f3);
                    const bool gotE = mv::framegen_view(0, e0);
                    const bool gotAgain = mv::framegen_view(2, again2);
                    const DXGI_FORMAT vf = f2.motion ? f2.motion->GetDesc().Format : DXGI_FORMAT_UNKNOWN;
                    const bool focusOk = fc1.focusCopies == fc0.focusCopies + 2 && got2 && got3 && f2.fresh &&
                                         f3.fresh && f2.width == used.focusW && f2.height == used.focusH &&
                                         vf == DXGI_FORMAT_R16G16_FLOAT && f2.motion != f3.motion && gotAgain &&
                                         !again2.fresh;
                    const bool eyeOk =
                        fc1.eyeCopies == fc0.eyeCopies + 2 && gotE && e0.fresh && e0.width == kAtlasW / 2;
                    std::printf(
                        "ace gate p1-focus-copies: focus copies +%llu (view 2 %ux%u fmt %d fresh=%d, view 3 "
                        "fresh=%d, again fresh=%d); eye copies +%llu (view 0 %ux%u fresh=%d); image frame %llu "
                        "-> %s\n",
                        static_cast<unsigned long long>(fc1.focusCopies - fc0.focusCopies), f2.width, f2.height,
                        static_cast<int>(vf), f2.fresh ? 1 : 0, f3.fresh ? 1 : 0, again2.fresh ? 1 : 0,
                        static_cast<unsigned long long>(fc1.eyeCopies - fc0.eyeCopies), e0.width, e0.height,
                        e0.fresh ? 1 : 0, static_cast<unsigned long long>(mv::framegen_image_frame()),
                        focusOk && eyeOk ? "PASS" : "CHECK (see the framegen lines in the log)");
                    check(focusOk,
                          "framegen: the deferred list copied both focus views' vectors (RG16F, focus size) "
                          "and depth, handed fresh once with their frame's focus image");
                    check(eyeOk, "framegen: the eyes' upscaler inputs copied at the trigger, handed fresh");
                    mv::set_framegen_for_tests(false);
                    const mv::FramegenCounts fc2 = mv::framegen_counts();
                    both(true);
                    (void)focusImage();
                    const mv::FramegenCounts fc3 = mv::framegen_counts();
                    const bool copiedOff = fc3.focusCopies != fc2.focusCopies || fc3.eyeCopies != fc2.eyeCopies;
                    mv::FramegenView off;
                    const bool handedOff = mv::framegen_view(2, off);
                    std::printf(
                        "ace gate p1-focus-copies control: provider off: copies +%llu, a view handed=%d -> %s\n",
                        static_cast<unsigned long long>(fc3.focusCopies - fc2.focusCopies), handedOff ? 1 : 0,
                        copiedOff || handedOff ? "PASS (CHECK: the control should fail)" : "FAIL as it must");
                    check(!copiedOff && !handedOff, "framegen control: off, nothing copied or handed (today's core)");
                    // 2c: the eye copies' contents and states on our own textures, through focus_aa_arm as a mod's
                    // observer calls it (eye 1): the right region and base, the upscaler's size; the source's state
                    // put back (a barrier from it after, the debug layer clean); a depth-stencil depth (D32, D16)
                    // through the stage; a reactive mask; a state the list didn't set refused.
                    mv::set_framegen_for_tests(true);
                    const UINT tw = kAtlasW, th = kEye;
                    ComPtr<ID3D12Resource> mot =
                        make_filled(r, DXGI_FORMAT_R32G32_FLOAT, tw, th, 8, [](UINT x, UINT y, uint8_t* t) {
                            const float v[2] = {float(x), float(y + 1000)};
                            std::memcpy(t, v, 8);
                        });
                    ComPtr<ID3D12Resource> dep =
                        make_filled(r, DXGI_FORMAT_R32_FLOAT, tw, th, 4, [](UINT x, UINT y, uint8_t* t) {
                            const float v = float(x) * 0.001f + float(y);
                            std::memcpy(t, &v, 4);
                        });
                    ComPtr<ID3D12Resource> rea =
                        make_filled(r, DXGI_FORMAT_R8_UNORM, tw, th, 1,
                                    [](UINT x, UINT y, uint8_t* t) { *t = static_cast<uint8_t>((x * 3 + y) & 0xff); });
                    const auto armOn = [&](ID3D12Resource* depth, D3D12_RESOURCE_STATES depthWas,
                                           D3D12_RESOURCE_STATES depthAs, ID3D12Resource* reactive, bool bases,
                                           bool setStates, D3D12_RESOURCE_STATES motionWas) {
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        D3D12_RESOURCE_BARRIER b[3] = {};
                        UINT nb = 0;
                        if (setStates) {
                            b[nb++].Transition = {mot.Get(), 0, motionWas,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                            b[nb++].Transition = {depth, 0, depthWas, depthAs};
                            if (reactive)
                                b[nb++].Transition = {reactive, 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(nb, b);
                        }
                        mv::FocusAaInputs in;
                        in.list = r.list.Get();
                        in.eye = 1;
                        in.colour = in.motion = mot.Get();
                        in.depth = depth;
                        in.gameOutput = mot.Get();
                        in.reactive = reactive;
                        in.reactiveBits = 0xff;
                        if (bases) {
                            for (auto& base : in.inputBase) base[0] = kEye, base[1] = 0;
                            in.basesGiven = true;
                            in.inputSize[0] = 48, in.inputSize[1] = 40;
                            in.sizeGiven = true;
                        }
                        mv::focus_aa_arm(in);
                        if (setStates) {  // (from the states set above: our copies must have put them back)
                            for (UINT i = 0; i < nb; ++i)
                                b[i].Transition = {b[i].Transition.pResource, 0, b[i].Transition.StateAfter,
                                                   D3D12_RESOURCE_STATE_COPY_SOURCE};
                            r.list->ResourceBarrier(nb, b);
                        }
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    };
                    (void)errors("framegen contents before");
                    const mv::FramegenCounts k0 = mv::framegen_counts();
                    armOn(dep.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                          rea.Get(), true, true, D3D12_RESOURCE_STATE_COPY_DEST);
                    const int errA = errors("framegen contents");
                    const mv::FramegenCounts k1 = mv::framegen_counts();
                    mv::FramegenView ea;
                    const bool gotA = mv::framegen_entry_for_tests(1, ea);
                    int wrongM = -1, wrongD = -1, wrongR = -1;
                    UINT rw = 0, rh = 0;
                    if (gotA && ea.motion && ea.depth && ea.reactive) {
                        const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        const std::vector<uint8_t> m = read_sub0(r, ea.motion, rest, 8, rw, rh);
                        const std::vector<uint8_t> d = read_sub0(r, ea.depth, rest, 4, rw, rh);
                        const std::vector<uint8_t> q = read_sub0(r, ea.reactive, rest, 1, rw, rh);
                        wrongM = wrongD = wrongR = 0;
                        for (UINT y = 0; y < rh; ++y)
                            for (UINT x = 0; x < rw; ++x) {
                                float mv2[2], fgDv;
                                std::memcpy(mv2, &m[(size_t(y) * rw + x) * 8], 8);
                                std::memcpy(&fgDv, &d[(size_t(y) * rw + x) * 4], 4);
                                const UINT sx = x + kEye;
                                wrongM += mv2[0] == float(sx) && mv2[1] == float(y + 1000) ? 0 : 1;
                                wrongD += fgDv == float(sx) * 0.001f + float(y) ? 0 : 1;
                                wrongR += q[size_t(y) * rw + x] == static_cast<uint8_t>((sx * 3 + y) & 0xff) ? 0 : 1;
                            }
                    }
                    const bool contentsOk = gotA && k1.eyeCopies == k0.eyeCopies + 1 && rw == 48 && rh == 40 &&
                                            wrongM == 0 && wrongD == 0 && wrongR == 0 && ea.reactiveBits == 0xff &&
                                            errA == 0;
                    std::printf(
                        "ace gate p1-eye-contents: eye 1 base 64,0 size %ux%u; wrong vectors=%d depth=%d "
                        "reactive=%d (bits 0x%x); source states put back, debug errors=%d -> %s\n",
                        rw, rh, wrongM, wrongD, wrongR, static_cast<unsigned>(ea.reactiveBits), errA,
                        contentsOk ? "PASS" : "CHECK (a region, base, size or state wrong)");
                    check(contentsOk,
                          "framegen: eye 1's vectors, depth and reactive mask copied from its base at the "
                          "upscaler's size, the sources' states put back (debug layer clean)");
                    // Depth-stencil depths (rooms: atlas-sized), cleared to 0.25: through the stage, D32 and D16.
                    ComPtr<ID3D12DescriptorHeap> fgDsvHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC dhd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
                    r.device->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&fgDsvHeap));
                    const auto dsDepth = [&](DXGI_FORMAT f) {
                        const D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                        const D3D12_RESOURCE_DESC dd{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                                     0,
                                                     tw,
                                                     th,
                                                     1,
                                                     1,
                                                     f,
                                                     {1, 0},
                                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                                     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
                        D3D12_CLEAR_VALUE cv{};
                        cv.Format = f;
                        cv.DepthStencil.Depth = 0.25f;
                        ComPtr<ID3D12Resource> t;
                        r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd,
                                                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&t));
                        if (!t) return t;
                        D3D12_DEPTH_STENCIL_VIEW_DESC fgDv{};
                        fgDv.Format = f;
                        fgDv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                        r.device->CreateDepthStencilView(t.Get(), &fgDv,
                                                         fgDsvHeap->GetCPUDescriptorHandleForHeapStart());
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        r.list->ClearDepthStencilView(fgDsvHeap->GetCPUDescriptorHandleForHeapStart(),
                                                      D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, 0, nullptr);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                        return t;
                    };
                    const auto stagedCase = [&](DXGI_FORMAT f, UINT bpp, int& wrong, bool& copied, int& errs) {
                        ComPtr<ID3D12Resource> ds = dsDepth(f);
                        wrong = -1, copied = false, errs = -1;
                        if (!ds) return;
                        const mv::FramegenCounts c0 = mv::framegen_counts();
                        armOn(ds.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_DEPTH_READ, nullptr,
                              false, true, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        errs = errors(f == DXGI_FORMAT_D16_UNORM ? "framegen D16 staged" : "framegen D32 staged");
                        copied = mv::framegen_counts().eyeCopies == c0.eyeCopies + 1;
                        mv::FramegenView e;
                        if (!copied || !mv::framegen_entry_for_tests(1, e) || !e.depth) return;
                        UINT w = 0, h = 0;
                        const std::vector<uint8_t> v =
                            read_sub0(r, e.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, bpp, w, h);
                        wrong = 0;
                        for (UINT i = 0; i < w * h; ++i) {
                            if (bpp == 4) {
                                float x;
                                std::memcpy(&x, &v[size_t(i) * 4], 4);
                                wrong += x == 0.25f ? 0 : 1;
                            } else {
                                uint16_t x;
                                std::memcpy(&x, &v[size_t(i) * 2], 2);
                                wrong += std::abs(int(x) - 16384) <= 1 ? 0 : 1;
                            }
                        }
                        // (mot is left in COPY_SOURCE by armOn: the next case moves it from there)
                    };
                    int wrong32 = 0, wrong16 = 0, err32 = 0, err16 = 0;
                    bool copied32 = false, copied16 = false;
                    // (mot rests in COPY_SOURCE after the first case)
                    stagedCase(DXGI_FORMAT_D32_FLOAT, 4, wrong32, copied32, err32);
                    stagedCase(DXGI_FORMAT_D16_UNORM, 2, wrong16, copied16, err16);
                    const bool stagedOk =
                        copied32 && wrong32 == 0 && err32 == 0 && copied16 && wrong16 == 0 && err16 == 0;
                    std::printf(
                        "ace gate p1-eye-staged: D32 copied=%d wrong=%d errors=%d; D16 copied=%d wrong=%d "
                        "errors=%d -> %s\n",
                        copied32 ? 1 : 0, wrong32, err32, copied16 ? 1 : 0, wrong16, err16,
                        stagedOk ? "PASS" : "CHECK (a depth-stencil depth not copied through the stage)");
                    check(stagedOk,
                          "framegen: depth-stencil depths (D32, D16) copied whole into the stage, the eye's "
                          "region from there, debug layer clean");
                    // A state the list's own barriers didn't set: refused (by state), nothing copied.
                    const mv::FramegenCounts n0 = mv::framegen_counts();
                    armOn(dep.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, true,
                          false, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    const int errN = errors("framegen not exact");
                    const mv::FramegenCounts n1 = mv::framegen_counts();
                    const bool refusedOk =
                        n1.refusedState == n0.refusedState + 1 && n1.eyeCopies == n0.eyeCopies && errN == 0;
                    std::printf("ace gate p1-eye-not-exact: refused by state +%llu, copies +%llu, errors=%d -> %s\n",
                                static_cast<unsigned long long>(n1.refusedState - n0.refusedState),
                                static_cast<unsigned long long>(n1.eyeCopies - n0.eyeCopies), errN,
                                refusedOk ? "FAIL as it must (no exact state: no copy)"
                                          : "CHECK (copied from a state "
                                            "not set by the list)");
                    check(refusedOk, "framegen: an input whose state the list didn't set is refused, nothing copied");
                    mv::set_framegen_for_tests(false);
                }
                // 3: the work queued in A, submitted in an earlier call than B's final pass
                fake.pattern = pat[0].Get();
                mv::deferred_views(v0, d0);
                recordA(true);
                {
                    ID3D12CommandList* lists[] = {aList.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                }
                recordB(false);
                {
                    ID3D12CommandList* lists[] = {bList.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                mv::deferred_views(v1, d1);
                const int earlierVs1 = differ(focusImage(), img1);
                const bool earlierOk = v1 == v0 + 2 && earlierVs1 == 0;
                // 4: B reset after its capture and closed empty before it was submitted: no deferred list
                mv::deferred_counts(l0, fin0, x0);
                recordB(false);
                bAlloc->Reset();
                bList->Reset(bAlloc.Get(), nullptr);
                bList->Close();
                {
                    ID3D12CommandList* lists[] = {bList.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                mv::deferred_counts(l1, fin1, x1);
                const bool resetOk = l1 == l0 && fin1 == fin0;
                // 5: two threads submitting on the one queue at once, four rounds
                mv::deferred_counts(l0, fin0, x0);
                for (int round = 0; round < 4; ++round) {
                    recordA(false);
                    recordB(false);
                    std::thread sa([&] {
                        ID3D12CommandList* lists[] = {aList.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                    });
                    std::thread sb([&] {
                        ID3D12CommandList* lists[] = {bList.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                    });
                    sa.join();
                    sb.join();
                    r.wait();
                }
                mv::deferred_counts(l1, fin1, x1);
                const bool threadsOk = fin1 == fin0 + 4 && x1 == x0;
                const bool deferredOk =
                    plainOk && aaOk && earlierOk && resetOk && threadsOk && errors("deferred redraw") == 0;
                std::printf(
                    "d3d12 multiview gate focus aa deferred: plain_wrong=%d aa_vs_plain=%d of %d pattern_1_vs_2=%d "
                    "earlier_call=%d reset=%d two_threads=%d -> %s\n",
                    plainWrong, aa1, total, aa12, earlierOk ? 1 : 0, resetOk ? 1 : 0, threadsOk ? 1 : 0,
                    deferredOk ? "PASS" : "CHECK (see the FAIL lines)");
                fake.pattern = nullptr;
                // Slot 102 a texture made in PIXEL_SHADER_RESOURCE that no barrier ever moved: its initial state is
                // its state (it can't be promoted out of it or decay): drawn again. Control 1: a writable one made in COMMON.
                D3D12_RESOURCE_DESC fd = expo->GetDesc();
                ComPtr<ID3D12Resource> fresh, freshCommon;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &fd,
                                                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                  IID_PPV_ARGS(&fresh));
                fd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;  // (writable: no read as it is)
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &fd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&freshCommon));
                r.device->CreateShaderResourceView(fresh.Get(), &sv2, cpuAt(big.Get(), 102));
                mv::deferred_counts(l0, fin0, x0);
                both(false);
                mv::deferred_counts(l1, fin1, x1);
                const bool initialTaken = x1 == x0 && fin1 == fin0 + 1;
                std::printf(
                    "d3d12 multiview gate focus aa deferred initial state: a texture made in "
                    "PIXEL_SHADER_RESOURCE, never moved, drawn again=%d -> %s\n",
                    initialTaken ? 1 : 0, initialTaken ? "PASS" : "CHECK");
                r.device->CreateShaderResourceView(freshCommon.Get(), &sv2, cpuAt(big.Get(), 102));
                mv::deferred_counts(l0, fin0, x0);
                both(false);
                mv::deferred_counts(l1, fin1, x1);
                const bool unknownRefused = x1 == x0 + 1 && fin1 == fin0 && initialTaken;
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a writable texture made in COMMON, never moved, "
                    "redrawn=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(fin1 - fin0),
                    unknownRefused ? "FAIL as it must" : "CHECK (drawn again from a guessed state)");
                // Control 3: slot 102 rewritten after B was recorded, before its submission (legal for a volatile
                // range: the GPU reads it at execution): the capture's reads are stale.
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (the exposure: known)
                mv::deferred_counts(l0, fin0, x0);
                recordA(false);
                recordB(false);
                r.device->CreateShaderResourceView(fresh.Get(), &sv2, cpuAt(big.Get(), 102));
                {
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get()};
                    r.queue->ExecuteCommandLists(2, lists);
                    r.wait();
                }
                mv::deferred_counts(l1, fin1, x1);
                const bool rewriteRefused = x1 == x0 + 1 && fin1 == fin0;
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a read descriptor rewritten after "
                    "recording, redrawn=%llu -> %s\n",
                    static_cast<unsigned long long>(fin1 - fin0),
                    rewriteRefused ? "FAIL as it must" : "CHECK (drawn again with stale barriers)");
                // Control 2: slot 102 a simultaneous-access room texture (B moves it; its state still decays).
                D3D12_RESOURCE_DESC simd = colour->GetDesc();
                simd.DepthOrArraySize = 1;
                simd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
                ComPtr<ID3D12Resource> sim;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &simd, D3D12_RESOURCE_STATE_COMMON,
                                                  nullptr, IID_PPV_ARGS(&sim));
                bool simRefused = false;
                if (sim) {
                    r.device->CreateShaderResourceView(sim.Get(), &sv2, cpuAt(big.Get(), 102));
                    extra = sim.Get();
                    extraMove = true;
                    mv::deferred_counts(l0, fin0, x0);
                    both(false);
                    mv::deferred_counts(l1, fin1, x1);
                    simRefused = x1 == x0 + 1 && fin1 == fin0;
                    extra = nullptr;
                    extraMove = false;
                }
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a simultaneous-access room, redrawn=%llu "
                    "-> %s\n",
                    static_cast<unsigned long long>(fin1 - fin0),
                    simRefused ? "FAIL as it must" : "CHECK (drawn again from a decaying state)");
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (the exposure back)
                // ---- the second review's checks (each: its counts before and after one frame) ----
                uint64_t v0b = 0, d0b = 0, v1b = 0, d1b = 0;
                const auto frameCounts = [&](auto&& run) {
                    mv::deferred_counts(l0, fin0, x0);
                    mv::deferred_views(v0b, d0b);
                    run();
                    mv::deferred_counts(l1, fin1, x1);
                    mv::deferred_views(v1b, d1b);
                };
                fake.pattern = pat[0].Get();
                // (a) the image found in the layer's order: frame() at xrEndFrame, then debug_image.
                uint64_t m0 = 0, w0 = 0, m1 = 0, w1 = 0;
                both(false);  // (a whole frame first: the controls above submitted frames without ending them)
                (void)focusImage();
                mv::deferred_image_counts(m0, w0);
                both(false);
                (void)focusImage();
                mv::deferred_image_counts(m1, w1);
                const bool matched = m1 == m0 + 1;
                std::printf(
                    "d3d12 multiview gate focus aa deferred image: this frame's list found=%llu (waited on "
                    "another queue %llu) -> %s\n",
                    static_cast<unsigned long long>(m1 - m0), static_cast<unsigned long long>(w1 - w0),
                    matched ? "PASS" : "CHECK");
                // (b) a room heldByCapture only by a capture that is dropped (its list reset unsubmitted), a job using that
                // room queued on another list: the release drops the job under the jobs' lock (no self-deadlock).
                bool released = false;
                {
                    D3D12_RESOURCE_DESC roomDesc2 = colour->GetDesc();
                    ComPtr<ID3D12Resource> room2;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &roomDesc2,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&room2));
                    aAlloc->Reset();
                    aList->Reset(aAlloc.Get(), nullptr);
                    mv::queue_focus_job_for_tests(aList.Get(), 0, colour.Get(), colour.Get(), colour.Get(),
                                                  room2.Get());
                    aList->Close();
                    recordB(false);
                    const bool heldByCapture = mv::hold_in_capture_for_tests(bList.Get(), room2.Get());
                    room2.Reset();
                    mv::deferred_views(v0b, d0b);
                    bAlloc->Reset();
                    bList->Reset(bAlloc.Get(), nullptr);  // (the capture dropped: room2's last reference)
                    bList->Close();
                    mv::deferred_views(v1b, d1b);
                    released = heldByCapture && d1b == d0b + 1;
                }
                std::printf(
                    "d3d12 multiview gate focus aa deferred release: a room freed by a dropped capture, its "
                    "queued job dropped=%d -> %s\n",
                    released ? 1 : 0, released ? "PASS" : "CHECK");
                // (c) one eye's hand-back target a room the final pass doesn't read: that eye dropped, the other done.
                D3D12_RESOURCE_DESC rd4 = colour->GetDesc();
                ComPtr<ID3D12Resource> otherRoom;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rd4, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&otherRoom));
                jobTarget[0] = otherRoom.Get();
                frameCounts([&] {
                    recordA(true);
                    recordB(false);
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get()};
                    r.queue->ExecuteCommandLists(2, lists);
                    r.wait();
                });
                jobTarget[0] = colour.Get();
                const bool notRead = v1b == v0b + 1 && d1b == d0b + 1 && fin1 == fin0 + 1;
                const uint64_t notReadDone = v1b - v0b, notReadDropped = d1b - d0b;
                // (c2) an input room written after the trigger (slice 0, as ACE's composite of its upscaled output
                // into the scene colour; here a room the final pass doesn't read, so later checks keep their image):
                // the focus AA runs on the end-of-submission contents, both eyes done.
                writeAfter = pat[1].Get();
                writeInto = otherRoom.Get();
                jobDepth = otherRoom.Get();
                frameCounts([&] {
                    recordA(true);
                    recordB(false);
                    ID3D12CommandList* lists[] = {aList.Get(), bList.Get()};
                    r.queue->ExecuteCommandLists(2, lists);
                    r.wait();
                });
                writeAfter = nullptr;
                writeInto = nullptr;
                jobDepth = colour.Get();
                const bool afterRuns = v1b == v0b + 2 && d1b == d0b && fin1 == fin0 + 1;
                std::printf(
                    "d3d12 multiview gate focus aa deferred written after: an input room written after the "
                    "trigger, done=%llu dropped=%llu -> %s\n",  // (its line in the log names the copy)
                    static_cast<unsigned long long>(v1b - v0b), static_cast<unsigned long long>(d1b - d0b),
                    afterRuns ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: a hand-back target the final pass doesn't "
                    "read, done=%llu dropped=%llu -> %s\n",
                    static_cast<unsigned long long>(notReadDone), static_cast<unsigned long long>(notReadDropped),
                    notRead ? "FAIL as it must" : "CHECK (AA run where it's never seen)");
                // A refused frame: no deferred redraw, its armed AA dropped (the fake upscaler would write pattern 2
                // over pattern 1 in slice 1), the image the game list's redraw made (as the frame before it).
                // (`inList` false: the core's own redraw in the game's list refuses that pass too, so no image is
                // made and only "no deferred redraw, no AA" is checked)
                const auto refusedPlain = [&](const char* what, bool inList = true) {
                    const auto saveC = recordC;
                    recordC = nullptr;
                    both(false);
                    const std::vector<uint8_t> before = focusImage();
                    recordC = saveC;
                    fake.pattern = pat[1].Get();
                    frameCounts([&] { both(true); });
                    fake.pattern = pat[0].Get();
                    const int wrong = differ(before, focusImage());
                    const bool ok = inList ? x1 == x0 + 1 && fin1 == fin0 && v1b == v0b && d1b >= d0b + 2 && wrong == 0
                                           : fin1 == fin0 && v1b == v0b;
                    std::printf(
                        "d3d12 multiview gate focus aa deferred control: %s, redrawn=%llu aa_done=%llu "
                        "image_wrong=%d -> %s\n",
                        what, static_cast<unsigned long long>(fin1 - fin0), static_cast<unsigned long long>(v1b - v0b),
                        wrong, ok ? "FAIL as it must" : "CHECK (drawn again, or the image isn't the plain one)");
                    return ok;
                };
                // (d) written later in the same call: C copies the exposure's own value into it after B.
                ComPtr<ID3D12Resource> expo2;
                D3D12_RESOURCE_DESC ed = expo->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ed, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&expo2));
                {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), nullptr);
                    D3D12_RESOURCE_BARRIER b2[2] = {};
                    b2[0].Transition = {expo.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(1, b2);
                    r.list->CopyResource(expo2.Get(), expo.Get());
                    std::swap(b2[0].Transition.StateBefore, b2[0].Transition.StateAfter);
                    b2[1].Transition = {expo2.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST,
                                        D3D12_RESOURCE_STATE_COPY_SOURCE};
                    r.list->ResourceBarrier(2, b2);
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                recordC = [&](ID3D12GraphicsCommandList* c) { c->CopyResource(expo.Get(), expo2.Get()); };
                const bool laterCopy = refusedPlain("a texture it reads copied into later in the call");
                // (e) a root UAV in the final pass's root signature.
                recordC = nullptr;
                D3D12_ROOT_PARAMETER up2p[2] = {gp, {}};
                up2p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
                up2p[1].Descriptor = {0, 9};
                up2p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                const auto uBlob = serialize({2, up2p, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                ComPtr<ID3D12RootSignature> uRoot;
                r.device->CreateRootSignature(0, uBlob.data(), uBlob.size(), IID_PPV_ARGS(&uRoot));
                D3D12_GRAPHICS_PIPELINE_STATE_DESC uPsoDesc = tp;
                uPsoDesc.pRootSignature = uRoot.Get();
                ComPtr<ID3D12PipelineState> uPso;
                r.device->CreateGraphicsPipelineState(&uPsoDesc, IID_PPV_ARGS(&uPso));
                bool rootUav = false;
                if (uRoot && uPso) {
                    bRoot = uRoot.Get();
                    bPso = uPso.Get();
                    bRootUav = hist->GetGPUVirtualAddress();
                    rootUav =
                        refusedPlain("a root UAV (its writes unknown: not redrawn in the game's list either)", false);
                    bRoot = gRoot.Get();
                    bPso = tonemapPso.Get();
                    bRootUav = 0;
                }
                // (f) a predicated final pass (the predicate lets it draw).
                D3D12_RESOURCE_DESC pb = expo->GetDesc();
                pb = {D3D12_RESOURCE_DIMENSION_BUFFER,
                      0,
                      256,
                      1,
                      1,
                      1,
                      DXGI_FORMAT_UNKNOWN,
                      {1, 0},
                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                      D3D12_RESOURCE_FLAG_NONE};
                ComPtr<ID3D12Resource> predBuf;  // (zeroed at creation: NOT_EQUAL_ZERO draws)
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pb, D3D12_RESOURCE_STATE_PREDICATION,
                                                  nullptr, IID_PPV_ARGS(&predBuf));
                bPredicate = predBuf.Get();
                const bool predicated = refusedPlain("a predicated final pass");
                bPredicate = nullptr;
                // (g) a clear and a draw into a texture the final pass reads, later in the call (slot 102 a render
                // target texture of the right size; its states set through the hooked queue first).
                D3D12_RESOURCE_DESC rtDesc = expo->GetDesc();
                rtDesc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
                rtDesc.Width = rtDesc.Height = 4;
                rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                ComPtr<ID3D12Resource> rtTex;
                ComPtr<ID3D12DescriptorHeap> rtHeap;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &rtDesc,
                                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rtTex));
                const D3D12_DESCRIPTOR_HEAP_DESC rth{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                r.device->CreateDescriptorHeap(&rth, IID_PPV_ARGS(&rtHeap));
                const D3D12_CPU_DESCRIPTOR_HANDLE rtTexRtv = rtHeap->GetCPUDescriptorHandleForHeapStart();
                D3D12_RENDER_TARGET_VIEW_DESC rtvd{};
                rtvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                rtvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                r.device->CreateRenderTargetView(rtTex.Get(), &rtvd, rtTexRtv);
                D3D12_SHADER_RESOURCE_VIEW_DESC rsv = sv2;
                rsv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                r.device->CreateShaderResourceView(rtTex.Get(), &rsv, cpuAt(big.Get(), 102));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 110), cpuAt(stage.Get(), 0),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (C's draw reads 110-112)
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 111));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 112), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                {
                    ComPtr<ID3D12CommandAllocator> sa;
                    ComPtr<ID3D12GraphicsCommandList> sl;
                    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&sa));
                    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, sa.Get(), nullptr,
                                                IID_PPV_ARGS(&sl));
                    const float zero[4] = {};
                    sl->ClearRenderTargetView(rtTexRtv, zero, 0, nullptr);
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {rtTex.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    sl->ResourceBarrier(1, &b);
                    sl->Close();
                    ID3D12CommandList* lists[] = {sl.Get()};
                    r.queue->ExecuteCommandLists(1, lists);  // (through the hook: the book has its state)
                    r.wait();
                }
                frameCounts([&] { both(false); });
                const bool rtKnown = fin1 == fin0 + 1 && x1 == x0;  // (without C: drawn again)
                const auto intoRt = [&](ID3D12GraphicsCommandList* c, bool draw) {
                    D3D12_RESOURCE_BARRIER b{};
                    b.Transition = {rtTex.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET};
                    c->ResourceBarrier(1, &b);
                    D3D12_RESOURCE_BARRIER reads[3] = {};  // (C's draw reads the scene colour, veil and exposure)
                    reads[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_RENDER_TARGET,
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    reads[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    reads[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    if (draw) {
                        c->ResourceBarrier(3, reads);
                        ID3D12DescriptorHeap* hs[] = {big.Get()};
                        c->SetDescriptorHeaps(1, hs);
                        c->SetPipelineState(tonemapPso.Get());
                        c->OMSetRenderTargets(1, &rtTexRtv, FALSE, nullptr);
                        const D3D12_VIEWPORT vp{0, 0, 4, 4, 0, 1};
                        const D3D12_RECT sc4{0, 0, 4, 4};
                        c->RSSetViewports(1, &vp);
                        c->RSSetScissorRects(1, &sc4);
                        c->SetGraphicsRootSignature(gRoot.Get());
                        c->SetGraphicsRootDescriptorTable(0, gpuAt(110));
                        c->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        c->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : reads) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        c->ResourceBarrier(3, reads);
                    } else {
                        const float zero[4] = {};
                        c->ClearRenderTargetView(rtTexRtv, zero, 0, nullptr);
                    }
                    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                    c->ResourceBarrier(1, &b);
                };
                recordC = [&](ID3D12GraphicsCommandList* c) { intoRt(c, false); };
                frameCounts([&] { both(false); });
                const bool laterClear = x1 == x0 + 1 && fin1 == fin0;
                recordC = [&](ID3D12GraphicsCommandList* c) { intoRt(c, true); };
                frameCounts([&] { both(false); });
                const bool laterDraw = x1 == x0 + 1 && fin1 == fin0;
                recordC = nullptr;
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: written later by a clear=%d, by a draw=%d "
                    "(without them drawn again=%d) -> %s\n",
                    laterClear ? 1 : 0, laterDraw ? 1 : 0, rtKnown ? 1 : 0,
                    laterClear && laterDraw && rtKnown ? "FAIL as it must" : "CHECK");
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 102), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (the exposure back)
                // (h) the blend factor replayed: the deferred image equals the game list's (focus_aa off) one.
                D3D12_GRAPHICS_PIPELINE_STATE_DESC bp = tp;
                D3D12_RENDER_TARGET_BLEND_DESC& rb0 = bp.BlendState.RenderTarget[0];
                rb0.BlendEnable = TRUE;
                rb0.SrcBlend = rb0.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
                rb0.DestBlend = rb0.DestBlendAlpha = D3D12_BLEND_ZERO;
                rb0.BlendOp = rb0.BlendOpAlpha = D3D12_BLEND_OP_ADD;
                rb0.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                ComPtr<ID3D12PipelineState> blendPso;
                r.device->CreateGraphicsPipelineState(&bp, IID_PPV_ARGS(&blendPso));
                bool blendOk = false;
                int blendDiff = -1, blendVsPlain = -1;
                if (blendPso) {
                    bPso = blendPso.Get();
                    bBlendSet = true;
                    mv::set_focus_aa_for_tests(false, 0);
                    both(false);
                    const std::vector<uint8_t> inList = focusImage();
                    mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                    frameCounts([&] { both(false); });
                    const std::vector<uint8_t> deferredImg = focusImage();
                    blendDiff = differ(inList, deferredImg);
                    blendVsPlain = wrongVsNoAa(inList);
                    blendOk = fin1 == fin0 + 1 && blendDiff == 0 && blendVsPlain > total / 4;
                    bPso = tonemapPso.Get();
                    bBlendSet = false;
                }
                std::printf(
                    "d3d12 multiview gate focus aa deferred blend: deferred vs the game list's image differ=%d "
                    "(blend factor 0.5 vs plain %d) -> %s\n",
                    blendDiff, blendVsPlain, blendOk ? "PASS" : "CHECK");
                std::printf(
                    "d3d12 multiview gate focus aa deferred control: written later by a copy=%d, a root "
                    "UAV=%d, predicated=%d (refused with the plain image) -> %s\n",
                    laterCopy ? 1 : 0, rootUav ? 1 : 0, predicated ? 1 : 0,
                    laterCopy && rootUav && predicated ? "FAIL as it must" : "CHECK");
                // (i) the state hooks' cost per call: the same recording with them in and out.
                const auto recordMany = [&]() {
                    const UINT kCalls = 200000;
                    aAlloc->Reset();
                    aList->Reset(aAlloc.Get(), nullptr);
                    aList->SetGraphicsRootSignature(gRoot.Get());
                    const auto t0 = std::chrono::steady_clock::now();
                    for (UINT i = 0; i < kCalls; ++i) {
                        aList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        aList->OMSetStencilRef(i & 255);
                    }
                    const double ns =
                        std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() /
                        (2.0 * kCalls);
                    aList->Close();
                    return ns;
                };
                {  // (the submitting thread's time per frame in the book and our deferred list, these frames)
                    uint64_t la = 0, fa = 0, xa = 0, lb = 0, fb = 0, xb = 0;
                    mv::deferred_counts(la, fa, xa);
                    double book0 = 0, book1 = 0;
                    const double cost0 = mv::deferred_cpu_ms(&book0);
                    for (int k = 0; k < 20; ++k) both(true);
                    const double cost1 = mv::deferred_cpu_ms(&book1);
                    mv::deferred_counts(lb, fb, xb);
                    std::printf(
                        "d3d12 multiview gate focus aa deferred cost: %.3f ms per frame on the submitting thread, "
                        "%.3f of it the book and checks (%llu lists, 2 focus views each, WARP) -> %s\n",
                        (cost1 - cost0) / 20, (book1 - book0) / 20, static_cast<unsigned long long>(lb - la),
                        (book1 - book0) / 20 < 0.05 ? "PASS" : "CHECK");
                }
                double withHooks = 1e9, without = 1e9;
                for (int k = 0; k < 3; ++k) withHooks = std::min(withHooks, recordMany());
                mv::set_focus_aa_for_tests(false, 0);
                for (int k = 0; k < 3; ++k) without = std::min(without, recordMany());
                mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                const double perCall = withHooks - without;
                std::printf(
                    "d3d12 multiview gate focus aa state hook cost: %.1f ns per call (%.1f with the hooks, %.1f "
                    "without; 95k calls/s = %.2f ms/s) -> %s\n",
                    perCall, withHooks, without, perCall * 95000 / 1e6, perCall < 40 ? "PASS" : "CHECK");
                const bool moreOk = matched && released && notRead && afterRuns && laterCopy && rootUav && predicated &&
                                    rtKnown && laterClear && laterDraw && blendOk;
                fake.pattern = nullptr;
                mv::set_focus_upscaler(nullptr, nullptr);
                mv::set_focus_aa_for_tests(false, 0);  // (the shipping hook set again)
                mv::set_stages(mv::kStagePost, false);
                check(
                    deferredOk && unknownRefused && rewriteRefused && simRefused && moreOk &&
                        errors("deferred controls") == 0,
                    "focus aa deferred: through the hooked queue, our list after the game's call draws the final pass "
                    "again with the queued AA in slice 1 (a fake upscaler's pattern reaches the focus image), work "
                    "queued in an earlier call too, a reset list's capture dropped, two threads submitting at once; "
                    "0 debug errors; a texture no barrier set, a descriptor rewritten after recording and a "
                    "simultaneous-access room refused; the image matched in the layer's order; a room released by a "
                    "dropped capture with a job queued (no self-deadlock); a target not read dropped; written later "
                    "(a copy, a clear, a draw), a root UAV and predication refused with the plain image; the blend "
                    "factor replayed");
            }
            // No debug fallback: no final pass (the image not submitted), only HDR intermediates doubled, for 31 frames
            // and with the scene drawn: the source is none, nothing composed (the periphery alone), never the debug
            // source; the final pass back takes over. Control: with a hold of 100 s, a frame without one keeps it.
            mv::set_source_hold(100000);
            mv::submitted(nullptr, 0);
            for (int i = 0; i < 4; ++i) {
                postRecord(whole, false);
                mv::frame_from(g, 1.0, 0);
            }
            const int kept = mv::post_source();
            mv::set_source_hold(0);
            int most = 0;
            for (int i = 0; i < 31; ++i) {
                postRecord(whole, false);
                mv::frame_from(g, 1.0, 0);
                most = std::max(most, mv::post_source());
            }
            record(true);  // (the scene drawn: the debug mode's source, never the post path's)
            mv::frame_from(g, 1.0, 0);
            const int after31 = mv::post_source();
            ID3D12Resource* fb = nullptr;
            D3D12_RESOURCE_STATES fbState{};
            const bool noImage = !mv::debug_image(fb, fbState);
            std::printf(
                "d3d12 multiview gate F1b no fallback control: a hold of 100 s, 4 frames without a final pass, "
                "source=%d -> %s\n",
                kept, kept == 2 ? "FAIL as it must" : "CHECK (let go)");
            mv::submitted(views, 2);
            tonemap();
            mv::frame_from(g, 1.0, 0);
            const int backTo = mv::post_source();
            const bool fallbackOk =
                kept == 2 && most < 3 && after31 == 0 && noImage && backTo == 2 && errors("final fallback") == 0;
            std::printf("d3d12 multiview gate F1b no fallback: most=%d source31=%d image=%d back=%d -> %s\n", most,
                        after31, noImage ? 0 : 1, backTo, fallbackOk ? "PASS" : "CHECK (see the FAIL lines)");
            check(fallbackOk,
                  "final pass: without one the periphery alone (never the debug source, nothing composed); the "
                  "final pass back takes over");
            // ---- The final pass's own input left stale: B written on slice 0 by a pass kept single (an odd viewport)
            // from the scene colour; C written by an unseen writer (an indirect dispatch: NGX's place) with B made
            // readable as its window opened; the final pass reads C. B's slice 1 is stale too, so C's is filled from
            // the nearest fresh ancestor, the scene colour: the focus image is the tonemap of the scene's slice 1.
            // Control: B written from no room texture and no stereo draw this frame: nothing to fill C from, held.
            // Then a stale read off the final pass's path (C read by a dispatch into D, the final pass reading the
            // scene colour) doesn't hold; the check runs with the debug source too.
            {
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 600), cpuAt(stage.Get(), 7),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // C, the veil, the exposure
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 601));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 602), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 610));  // no room texture
                r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 611));
                r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 612), cpuAt(stage.Get(), 2),
                                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                ComPtr<ID3D12CommandSignature> isig;
                const D3D12_INDIRECT_ARGUMENT_DESC iarg{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
                const D3D12_COMMAND_SIGNATURE_DESC isd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &iarg, 0};
                r.device->CreateCommandSignature(&isd, nullptr, IID_PPV_ARGS(&isig));
                D3D12_RESOURCE_DESC iad = bd;
                iad.Width = 256;
                ComPtr<ID3D12Resource> iargs;
                r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &iad, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                  nullptr, IID_PPV_ARGS(&iargs));
                {
                    D3D12_DISPATCH_ARGUMENTS* a = nullptr;
                    iargs->Map(0, nullptr, reinterpret_cast<void**>(&a));
                    *a = {kAtlasW / 8, kEye / 8, 1};
                    iargs->Unmap(0, nullptr);
                }
                auto run = [&]() {
                    r.list->Close();
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                };
                auto begin = [&](ID3D12PipelineState* pso) {
                    r.allocator->Reset();
                    r.list->Reset(r.allocator.Get(), pso);
                    ID3D12DescriptorHeap* hs[] = {big.Get()};
                    r.list->SetDescriptorHeaps(1, hs);
                };
                // B on slice 0 only: a full-screen draw over a third of the atlas (kept single), from `table`.
                auto keptB = [&](UINT table) {
                    begin(postPso.Get());
                    D3D12_RESOURCE_BARRIER b3[3] = {};
                    b3[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    r.list->ResourceBarrier(3, b3);
                    r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
                    const D3D12_VIEWPORT third{0, 0, float(kAtlasW / 3), float(kEye), 0, 1};
                    const D3D12_RECT sc{0, 0, LONG(kAtlasW / 3), LONG(kEye)};
                    r.list->RSSetViewports(1, &third);
                    r.list->RSSetScissorRects(1, &sc);
                    r.list->SetGraphicsRootSignature(gRoot.Get());
                    r.list->SetGraphicsRootDescriptorTable(0, gpuAt(table));
                    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    r.list->DrawInstanced(3, 1, 0, 0);
                    for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(3, b3);
                    run();
                };
                // C written by an unseen writer (B into C, indirect), B made readable as C's window opens.
                auto unseenC = [&]() {
                    begin(nullptr);
                    D3D12_RESOURCE_BARRIER open[2] = {};
                    open[0].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                    open[1].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                          D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                    r.list->ResourceBarrier(2, open);
                    r.list->SetPipelineState(csPso2.Get());
                    r.list->SetComputeRootSignature(cRoot.Get());
                    r.list->SetComputeRootDescriptorTable(0, gpuAt(200));
                    r.list->ExecuteIndirect(isig.Get(), 1, iargs.Get(), 0, nullptr, 0);
                    for (auto& x : open) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(2, open);
                    run();
                };
                // The final pass reading C (table 600) into the submitted image.
                auto tonemapC = [&]() {
                    begin(tonemapPso.Get());
                    D3D12_RESOURCE_BARRIER b3[3] = {};
                    b3[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    r.list->ResourceBarrier(3, b3);
                    r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                    const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                    r.list->RSSetViewports(1, &whole);
                    r.list->RSSetScissorRects(1, &sc);
                    r.list->SetGraphicsRootSignature(gRoot.Get());
                    r.list->SetGraphicsRootDescriptorTable(0, gpuAt(600));
                    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    r.list->DrawInstanced(3, 1, 0, 0);
                    for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(3, b3);
                    run();
                };
                // C read by a doubled dispatch into D (off the final pass's path when the final pass reads the scene).
                auto cIntoD = [&]() {
                    begin(nullptr);
                    D3D12_RESOURCE_BARRIER fb[2] = {};
                    fb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                    fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                    r.list->ResourceBarrier(2, fb);
                    r.list->SetPipelineState(finalPso.Get());
                    r.list->SetComputeRootSignature(cRoot.Get());
                    r.list->SetComputeRootDescriptorTable(0, gpuAt(500));
                    r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                    for (auto& x : fb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                    r.list->ResourceBarrier(2, fb);
                    run();
                };
                auto sliceDiff = [&](ID3D12Resource* a, ID3D12Resource* b) {  // slice 1s in the focus area
                    const std::vector<float> a1 = read_slice(r, a, 1), b1 = read_slice(r, b, 1);
                    int wrong = 0;
                    for (UINT y = 0; y < used.focusH; ++y)
                        for (UINT x = 0; x < 2 * used.focusW; ++x)
                            for (int c = 0; c < 4; ++c)
                                wrong += a1[(y * kAtlasW + x) * 4 + c] == b1[(y * kAtlasW + x) * 4 + c] ? 0 : 1;
                    return wrong;
                };
                mv::submitted(views, 2);
                // The expected focus image: the pass over the scene colour into B (both slices).
                record(true);
                mv::frame_from(g, 1.0, 0);
                postRecord(whole, false);
                const std::vector<float> want1 = read_slice(r, bTex.Get(), 1);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                record(true);  // (this frame: the scene drawn, then B kept single, C unseen, the final pass on C)
                keptB(100);
                unseenC();
                const uint64_t held0 = mv::count(mv::kPostHeld);
                tonemapC();
                mv::frame_from(g, 1.0, 0);
                const int cWrong = sliceDiff(cTex.Get(), colour.Get());
                const bool notHeld = mv::count(mv::kPostHeld) == held0;
                const int source = mv::post_source();
                int fillImageWrong = -1;
                ID3D12Resource* fillImg = nullptr;
                D3D12_RESOURCE_STATES fillState{};
                if (mv::debug_image(fillImg, fillState) && fillImg && fillImg->GetDesc().Width == areaW) {
                    const std::vector<uint8_t> q = bytes8(fillImg, fillState, areaW, areaH, fillImg->GetDesc().Format);
                    fillImageWrong = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                fillImageWrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                           srgb(want1[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                                      ? 0
                                                      : 1;
                }
                // Control: B from no room texture, no stereo draw this frame: C can't be filled, the image held.
                keptB(610);
                unseenC();
                const uint64_t held1 = mv::count(mv::kPostHeld);
                tonemapC();
                mv::frame_from(g, 1.0, 0);
                const bool ctlHeld = mv::count(mv::kPostHeld) > held1;
                ID3D12Resource* ctlImg = nullptr;
                const bool ctlShown = mv::debug_image(ctlImg, fillState) && ctlImg;
                std::printf(
                    "d3d12 multiview gate F1b final input fill control: no fresh ancestor, held=%d shown=%d -> %s\n",
                    ctlHeld ? 1 : 0, ctlShown ? 1 : 0,
                    ctlHeld && !ctlShown ? "FAIL as it must" : "CHECK (filled or shown)");
                const bool fillOk = cWrong == 0 && notHeld && source == 2 && fillImageWrong == 0 && ctlHeld &&
                                    !ctlShown && errors("final input fill") == 0;
                std::printf(
                    "d3d12 multiview gate F1b final input fill: c_slice1_wrong=%d held=%d source=%d image_wrong=%d of "
                    "%u -> %s\n",
                    cWrong, notHeld ? 0 : 1, source, fillImageWrong, areaW * areaH * 3,
                    fillOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(fillOk,
                      "freshness: the final pass's input left stale by an unseen writer whose input is stale too is "
                      "filled from the nearest fresh ancestor (the scene colour): the focus image is the tonemap of "
                      "the scene's slice 1; with none, held");
                // Off the path: C stale (no fill possible) read by a dispatch into D; the final pass reads the scene.
                mv::frame_from(g, 1.0, 0);
                keptB(610);
                unseenC();
                cIntoD();
                const uint64_t held2 = mv::count(mv::kPostHeld);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                const bool offFree = mv::count(mv::kPostHeld) == held2 && mv::post_source() == 2;
                std::printf(
                    "d3d12 multiview gate F1b stale off the final path: held=%d source=%d -> %s (its control: the "
                    "final input fill control, the same stale C on the path, held)\n",
                    offFree ? 0 : 1, mv::post_source(), offFree && ctlHeld ? "PASS" : "CHECK (held off the path)");
                check(offFree && ctlHeld && errors("stale off path") == 0,
                      "pass graph: a stale room the final pass never reads (by this frame's writes and reads) doesn't "
                      "hold the focus image; one it reads does");
                // The check with another source: no final pass drawn (the image submitted), a display-format output
                // doubled (the post chain's room output), its image handed and checked. Control: the check off.
                int lastSource = -1;
                const uint32_t checks0 = mv::check_count(lastSource);
                for (int i = 0; i < 4; ++i) {
                    postRecord(whole, false, true);
                    mv::frame_from(g, 1.0, 0);
                }
                ID3D12Resource* dimg = nullptr;
                mv::debug_image(dimg, fillState);
                const bool ctlNone = mv::check_count(lastSource) == checks0;
                std::printf("d3d12 multiview gate F1b check any source control: the check off, checks=%u -> %s\n",
                            mv::check_count(lastSource) - checks0, ctlNone ? "FAIL as it must" : "CHECK (checked)");
                mv::set_check(true);
                postRecord(whole, false, true);
                mv::frame_from(g, 1.0, 0);
                const bool composed = mv::debug_image(dimg, fillState) && dimg;
                uint32_t checks = 0;
                for (int i = 0; i < 20 && (checks = mv::check_count(lastSource)) == checks0; ++i) {
                    r.wait();
                    postRecord(whole, false, true);
                    mv::frame_from(g, 1.0, 0);
                    mv::debug_image(dimg, fillState);
                }
                const bool anyOk =
                    composed && checks > checks0 && lastSource == 1 && ctlNone && errors("check any source") == 0;
                std::printf("d3d12 multiview gate F1b check any source: composed=%d checks=%u source=%d -> %s\n",
                            composed ? 1 : 0, checks - checks0, lastSource, anyOk ? "PASS" : "CHECK (see above)");
                check(anyOk,
                      "check: run with the focus image as handed for another source too (a room output), not only "
                      "the final pass's");
                mv::set_check(false);
                tonemap();
                mv::frame_from(g, 1.0, 0);
                // ---- The post chain off (the default): the same frame (the scene drawn, B kept single, C by an
                // unseen writer, the final pass on C). The final pass's colour read is our copy of the stereo-drawn
                // scene colour's slice 1, the room its input C descends from by the pass graph (C <- B <- the scene):
                // the focus image is the final pass's tonemap of the scene's slice 1, as the eye's tonemap of the
                // same scene content. Control: no stereo pass for 6 frames (no copy within 2 frames): the final pass
                // stays single, the source none, nothing composed.
                mv::set_post_chain(false);
                auto chainOffFrame = [&](bool scene) {
                    if (scene) record(true);
                    keptB(100);
                    unseenC();
                    tonemapC();
                    mv::frame_from(g, 1.0, 0);
                };
                chainOffFrame(true);  // (the scene chosen at the final pass: copied from the next stereo pass on)
                const uint64_t offPasses0 = mv::final_passes();
                chainOffFrame(true);
                const bool offDoubled = mv::final_passes() > offPasses0;
                const int offSource = mv::post_source();
                const bool sceneIsColour = mv::scene_room() == static_cast<const void*>(colour.Get());
                int offWrong = -1;
                ID3D12Resource* offImg = nullptr;
                if (mv::debug_image(offImg, fillState) && offImg && offImg->GetDesc().Width == areaW) {
                    const std::vector<uint8_t> q = bytes8(offImg, fillState, areaW, areaH, offImg->GetDesc().Format);
                    offWrong = 0;
                    for (UINT y = 0; y < areaH; ++y)
                        for (UINT x = 0; x < areaW; ++x)
                            for (int c = 0; c < 3; ++c)
                                offWrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                     srgb(want1[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                                ? 0
                                                : 1;
                }
                const bool offOk =
                    offDoubled && offSource == 2 && sceneIsColour && offWrong == 0 && errors("post chain off") == 0;
                std::printf(
                    "d3d12 multiview gate F1b chain off: doubled=%d source=%d scene_is_colour=%d image_wrong=%d of %u "
                    "-> %s\n",
                    offDoubled ? 1 : 0, offSource, sceneIsColour ? 1 : 0, offWrong, areaW * areaH * 3,
                    offOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(offOk,
                      "chain off: the final pass's input substituted with the stereo scene colour's slice 1 (found by "
                      "its lineage) gives the eye's tonemap for the same scene content");
                uint64_t lastPasses = 0;
                for (int i = 0; i < 6; ++i) {
                    lastPasses = mv::final_passes();
                    chainOffFrame(false);
                }
                const bool ctlSingle = mv::final_passes() == lastPasses;
                ID3D12Resource* ctlOffImg = nullptr;
                const bool ctlOffShown = mv::debug_image(ctlOffImg, fillState);
                const bool ctlOff = ctlSingle && mv::post_source() == 0 && !ctlOffShown;
                std::printf(
                    "d3d12 multiview gate F1b chain off control: no stereo pass for 6 frames, doubled=%d source=%d "
                    "shown=%d -> %s\n",
                    ctlSingle ? 0 : 1, mv::post_source(), ctlOffShown ? 1 : 0,
                    ctlOff ? "FAIL as it must" : "CHECK (drawn from an old copy)");
                check(ctlOff && errors("post chain off control") == 0,
                      "chain off: no scene copy within 2 frames: the final pass stays single, the periphery alone");
                // ---- The chain off, the final pass's input outside the room (rooms for render targets and depth only:
                // a compute pass's output): N written by a dispatch from the scene colour, made by the game but no room
                // (made in our scope here, as ace_multiview_rooms_extra=0 leaves it); the final pass reads N. Its input
                // is chosen among all its 2D reads, traced to the scene colour by the pass graph, and its view swapped
                // to our copy of the scene's slice 1: the focus image is the tonemap of the scene's slice 1. Control:
                // the input chosen among room reads only (the old way): none, the final pass single, no image.
                {
                    ComPtr<ID3D12Resource> nTex;
                    D3D12_RESOURCE_DESC nd = colour->GetDesc();
                    nd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    {
                        const mv::OwnScope own;  // (no room: as an atlas-size UAV texture is with rooms_extra=0)
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &nd,
                                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                          IID_PPV_ARGS(&nTex));
                    }
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 800), cpuAt(stage.Get(), 0),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // the scene colour
                    r.device->CreateUnorderedAccessView(nTex.Get(), nullptr, &uv2, cpuAt(big.Get(), 801));
                    r.device->CreateShaderResourceView(nTex.Get(), &sv2, cpuAt(big.Get(), 810));
                    r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 811));
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 812), cpuAt(stage.Get(), 2),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // the exposure
                    auto writeN = [&]() {  // N = the scene colour, by a dispatch (the graph: N <- the scene)
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->SetPipelineState(finalPso.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(800));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto tonemapN = [&]() {  // the final pass reading N (table 810) into the submitted image
                        begin(tonemapPso.Get());
                        D3D12_RESOURCE_BARRIER b3[3] = {};
                        b3[0].Transition = {nTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(3, b3);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(810));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(3, b3);
                        run();
                    };
                    auto nFrame = [&]() {
                        record(true);
                        writeN();
                        tonemapN();
                        mv::frame_from(g, 1.0, 0);
                    };
                    auto image_wrong = [&]() {
                        ID3D12Resource* img = nullptr;
                        if (!mv::debug_image(img, fillState) || !img || img->GetDesc().Width != areaW) return -1;
                        const std::vector<uint8_t> q = bytes8(img, fillState, areaW, areaH, img->GetDesc().Format);
                        int wrong = 0;
                        for (UINT y = 0; y < areaH; ++y)
                            for (UINT x = 0; x < areaW; ++x)
                                for (int c = 0; c < 3; ++c)
                                    wrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                      srgb(want1[(y * kAtlasW + x) * 4 + c]), 1.5 / 255)
                                                 ? 0
                                                 : 1;
                        return wrong;
                    };
                    // Control first (the old way), then the new.
                    mv::final_input_rooms_only(true);
                    uint64_t ctlPasses = 0;
                    for (int i = 0; i < 3; ++i) {
                        ctlPasses = mv::final_passes();
                        nFrame();
                    }
                    const bool oldSingle = mv::final_passes() == ctlPasses;
                    const int oldSource = mv::post_source(), oldWrong = image_wrong();
                    mv::final_input_rooms_only(false);
                    nFrame();  // (the scene chosen at the final pass: copied from the next stereo pass on)
                    const uint64_t nPasses0 = mv::final_passes();
                    nFrame();
                    const bool nDoubled = mv::final_passes() > nPasses0;
                    const int nSource = mv::post_source(), nWrong = image_wrong();
                    const bool nScene = mv::scene_room() == static_cast<const void*>(colour.Get());
                    const bool nOk = nDoubled && nSource == 2 && nScene && nWrong == 0 && errors("final input") == 0;
                    std::printf(
                        "d3d12 multiview gate F1 final input outside the room: doubled=%d source=%d "
                        "scene_is_colour=%d image_wrong=%d of %u -> %s\n",
                        nDoubled ? 1 : 0, nSource, nScene ? 1 : 0, nWrong, areaW * areaH * 3,
                        nOk ? "PASS" : "CHECK (see the FAIL lines)");
                    const bool oldFails = oldSingle && (oldWrong != 0);
                    std::printf(
                        "d3d12 multiview gate F1 final input outside the room control: input among room reads only, "
                        "doubled=%d source=%d image_wrong=%d -> %s\n",
                        oldSingle ? 0 : 1, oldSource, oldWrong,
                        oldFails ? "FAIL as it must" : "CHECK (the old way found it: the check can't tell)");
                    check(nOk && oldFails,
                          "chain off: the final pass's input outside the room (a compute pass's output) traced to "
                          "the scene colour and read as its slice 1: the focus image is the tonemap of the scene's "
                          "slice 1; chosen among room reads only, none");
                    // ---- The chain off with a display tail (ACE on track: FXAA after the tonemap): N from the scene
                    // by a dispatch, the tonemap over N into L (a display-referred room), the final pass a copy of L
                    // into the submitted image. The tonemap is made again on slice 1 fed from the scene copy, the
                    // final pass reads L's slice 1: the focus image is the tonemap of the scene's slice 1. Control:
                    // no tail (the old way): the copy fed the HDR scene copy, the tonemap skipped, a wrong image.
                    constexpr char kCopyPs[] = R"(
Texture2D<float4> A : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target { return A.Load(int3(pos.xy, 0)); })";
                    const auto cps = dxil::compile_hlsl(kCopyPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC cpp = fp;
                    cpp.PS = {cps.data(), cps.size()};
                    cpp.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    ComPtr<ID3D12PipelineState> copyPso;
                    r.device->CreateGraphicsPipelineState(&cpp, IID_PPV_ARGS(&copyPso));
                    D3D12_RESOURCE_DESC ld = colour->GetDesc();
                    ld.DepthOrArraySize = 1;
                    ld.MipLevels = 1;
                    ld.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    ld.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                    ComPtr<ID3D12Resource> lTex, l3Tex;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&lTex));
                    D3D12_RESOURCE_DESC l3d = ld;
                    l3d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    l3d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &l3d,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&l3Tex));
                    ComPtr<ID3D12DescriptorHeap> lHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC lhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&lhd, IID_PPV_ARGS(&lHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE lRtv = lHeap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_RENDER_TARGET_VIEW_DESC lv{};
                    lv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    lv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    r.device->CreateRenderTargetView(lTex.Get(), &lv, lRtv);
                    D3D12_SHADER_RESOURCE_VIEW_DESC ls = sv2;
                    ls.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                    D3D12_SHADER_RESOURCE_VIEW_DESC l3s = sv2;
                    l3s.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    for (UINT k = 0; k < 3; ++k) {  // (the copy reads L only: its table L three times)
                        r.device->CreateShaderResourceView(lTex.Get(), &ls, cpuAt(big.Get(), 900 + k));
                        r.device->CreateShaderResourceView(l3Tex.Get(), &l3s, cpuAt(big.Get(), 910 + k));
                    }
                    r.device->CreateShaderResourceView(nTex.Get(), &sv2, cpuAt(big.Get(), 920));  // L3 = N
                    D3D12_UNORDERED_ACCESS_VIEW_DESC l3u = uv2;
                    l3u.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    r.device->CreateUnorderedAccessView(l3Tex.Get(), nullptr, &l3u, cpuAt(big.Get(), 921));
                    const bool lRoom = mv::is_room(lTex.Get()) && mv::is_room(l3Tex.Get());
                    // The tonemap over N (table 810) into `into`.
                    auto tonemapInto = [&](ID3D12Resource* into, D3D12_CPU_DESCRIPTOR_HANDLE rtv) {
                        begin(tonemapPso.Get());
                        D3D12_RESOURCE_BARRIER b3[3] = {};
                        b3[0].Transition = {nTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(3, b3);
                        (void)into;
                        r.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(810));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(3, b3);
                        run();
                    };
                    // The final pass: `from` (table `at`) copied into the submitted image.
                    auto copyFinal = [&](ID3D12Resource* from, UINT at) {
                        begin(copyPso.Get());
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {from, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(at));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto l3FromN = [&]() {  // L3 written by a dispatch from N (no draw: no tail pass)
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b2[2] = {};
                        b2[0].Transition = {nTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        b2[1].Transition = {l3Tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                        r.list->ResourceBarrier(2, b2);
                        r.list->SetPipelineState(finalPso.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(920));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        for (auto& x : b2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(2, b2);
                        run();
                    };
                    auto tailFrame = [&](bool roomL) {
                        record(true);
                        writeN();
                        if (roomL)
                            tonemapInto(lTex.Get(), lRtv);
                        else
                            l3FromN();
                        copyFinal(roomL ? lTex.Get() : l3Tex.Get(), roomL ? 900 : 910);
                        mv::frame_from(g, 1.0, 0);
                    };
                    // Control first: no tail (the old way). (D5: the final pass's pipeline changes here: one line.)
                    const int path0 = log_count("the game's AA or post path changed");
                    mv::display_tail_off(true);
                    tailFrame(true);
                    const int path1 = log_count("the game's AA or post path changed");
                    for (int i = 0; i < 2; ++i) tailFrame(true);
                    const int path2 = log_count("the game's AA or post path changed");
                    std::printf("d3d12 multiview gate F1 post path line: the final pipeline changed, lines %d -> %s\n",
                                path1 - path0, path1 > path0 ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate F1 post path line control: unchanged for 2 frames, lines %d -> %s\n",
                        path2 - path1, path2 == path1 ? "FAIL as it must" : "CHECK (said again)");
                    check(path1 > path0 && path2 == path1,
                          "post: one line when the final pass's pipeline (the game's AA or post path) changes, none "
                          "while it doesn't");
                    const uint64_t oldTailPasses = mv::final_passes();
                    tailFrame(true);
                    const bool oldTailDoubled = mv::final_passes() > oldTailPasses;
                    const int oldTailWrong = image_wrong();
                    mv::display_tail_off(false);
                    for (int i = 0; i < 3; ++i) tailFrame(true);  // (the tail found, then made again)
                    const uint64_t tailPasses0 = mv::final_passes();
                    tailFrame(true);
                    const bool tailDoubled = mv::final_passes() > tailPasses0;
                    const int tailSource = mv::post_source(), tailWrong = image_wrong();
                    const bool tailOk =
                        lRoom && tailDoubled && tailSource == 2 && tailWrong == 0 && errors("display tail") == 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail: l_room=%d doubled=%d source=%d image_wrong=%d of %u "
                        "-> %s\n",
                        lRoom ? 1 : 0, tailDoubled ? 1 : 0, tailSource, tailWrong, areaW * areaH * 3,
                        tailOk ? "PASS" : "CHECK (see the FAIL lines)");
                    const bool oldTailFails = oldTailDoubled && oldTailWrong > 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail control: no tail, the copy fed the HDR scene copy, "
                        "doubled=%d image_wrong=%d -> %s\n",
                        oldTailDoubled ? 1 : 0, oldTailWrong,
                        oldTailFails ? "FAIL as it must" : "CHECK (the old way right: the check can't tell)");
                    check(tailOk && oldTailFails,
                          "chain off, a display-referred final input: its display tail (the tonemap into a room) made "
                          "again on slice 1 from the scene copy, the final pass on its slice 1: the focus image is "
                          "the tonemap of the scene's slice 1; without the tail, a wrong image");
                    // The display tail's other shapes. Each image compared with its expected one (sRGB-encoded, as
                    // the swap chain image holds it); an 8-bit UNORM image in between holds linear values, so those
                    // compare within 4/255 (its quantization near black, sRGB-encoded).
                    auto wrongAgainst = [&](const std::vector<float>& want, double tol, float scale) {
                        ID3D12Resource* img = nullptr;
                        if (!mv::debug_image(img, fillState) || !img || img->GetDesc().Width != areaW) return -1;
                        const std::vector<uint8_t> q = bytes8(img, fillState, areaW, areaH, img->GetDesc().Format);
                        int wrong = 0;
                        for (UINT y = 0; y < areaH; ++y)
                            for (UINT x = 0; x < areaW; ++x)
                                for (int c = 0; c < 3; ++c)
                                    wrong += close_to(q[y * 512 + x * 4 + c] / 255.0,
                                                      srgb(want[(y * kAtlasW + x) * 4 + c] * scale), tol)
                                                 ? 0
                                                 : 1;
                        return wrong;
                    };
                    // (1) L3, a room, written by a dispatch from the scene colour (x 0.001): a dispatch tail pass (the
                    // head) made again on slice 1 from the scene copy. Control: no tail: the copy fed the HDR scene
                    // copy, a wrong image.
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 960), cpuAt(stage.Get(), 0),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // the scene colour
                    r.device->CreateUnorderedAccessView(l3Tex.Get(), nullptr, &l3u, cpuAt(big.Get(), 961));  // L3
                    auto l3Scaled = [&]() {
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b2[2] = {};
                        b2[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        b2[1].Transition = {l3Tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                        r.list->ResourceBarrier(2, b2);
                        r.list->SetPipelineState(csPso2.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(960));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        for (auto& x : b2) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(2, b2);
                        run();
                    };
                    auto roomDispatchFrame = [&]() {
                        record(true);
                        l3Scaled();
                        copyFinal(l3Tex.Get(), 910);
                        mv::frame_from(g, 1.0, 0);
                    };
                    record(true);
                    const std::vector<float> scene1 = read_slice(r, colour.Get(), 1);
                    mv::frame_from(g, 1.0, 0);
                    mv::display_tail_off(true);
                    for (int i = 0; i < 3; ++i) roomDispatchFrame();
                    const int r3Old = wrongAgainst(scene1, 4.0 / 255, 0.001f);
                    mv::display_tail_off(false);
                    for (int i = 0; i < 3; ++i) roomDispatchFrame();
                    const uint64_t r3Passes0 = mv::final_passes();
                    roomDispatchFrame();
                    const bool r3Doubled = mv::final_passes() > r3Passes0;
                    const int r3Wrong = wrongAgainst(scene1, 4.0 / 255, 0.001f);
                    const bool r3Ok = r3Doubled && r3Wrong == 0 && errors("display tail dispatch room") == 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail dispatch into a room: doubled=%d image_wrong=%d of %u -> "
                        "%s\n",
                        r3Doubled ? 1 : 0, r3Wrong, areaW * areaH * 3, r3Ok ? "PASS" : "CHECK (see the FAIL lines)");
                    std::printf(
                        "d3d12 multiview gate F1 display tail dispatch into a room control: no tail, image_wrong=%d -> "
                        "%s\n",
                        r3Old, r3Old != 0 ? "FAIL as it must" : "CHECK (right anyway)");
                    check(r3Ok && r3Old != 0,
                          "chain off: a display tail pass that is a dispatch into a room (the tonemap's place) made "
                          "again on slice 1 from the scene copy; without the tail, a wrong image");
                    // (2) The tonemap into X2, an sRGB render target outside the room, the copy reads X2: the tonemap
                    // made again into ours, the copy reads ours. Control: no texture of ours (the tail refused, as
                    // before this change): the final pass single, no image.
                    // (3) The tonemap into L (a room), a dispatch copies L into X, a UAV-only UNORM texture outside the
                    // room, the copy reads X: the dispatch made again into ours. Control: no texture of ours, refused.
                    // (the game's, made while rooms are off: live textures outside the room)
                    ComPtr<ID3D12Resource> x2Tex, xTex;
                    mv::set_touch(false, true);
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&x2Tex));
                    D3D12_RESOURCE_DESC xd = ld;
                    xd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    xd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &xd,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      IID_PPV_ARGS(&xTex));
                    mv::set_touch(true, true);
                    ComPtr<ID3D12DescriptorHeap> xHeap;
                    r.device->CreateDescriptorHeap(&lhd, IID_PPV_ARGS(&xHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE x2Rtv = xHeap->GetCPUDescriptorHandleForHeapStart();
                    r.device->CreateRenderTargetView(x2Tex.Get(), &lv, x2Rtv);
                    // (views made in the CPU heap and copied, as a game does: a texture outside the room)
                    r.device->CreateShaderResourceView(x2Tex.Get(), &ls, cpuAt(stage.Get(), 13));
                    r.device->CreateShaderResourceView(xTex.Get(), &l3s, cpuAt(stage.Get(), 14));
                    r.device->CreateUnorderedAccessView(xTex.Get(), nullptr, &l3u, cpuAt(stage.Get(), 15));
                    for (UINT k = 0; k < 3; ++k) {
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 930 + k), cpuAt(stage.Get(), 13),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 950 + k), cpuAt(stage.Get(), 14),
                                                        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    }
                    r.device->CreateShaderResourceView(lTex.Get(), &ls, cpuAt(big.Get(), 940));  // L (a room)
                    r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 941), cpuAt(stage.Get(), 15),
                                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    auto copyFrom = [&](ID3D12Resource* from, UINT at, D3D12_RESOURCE_STATES st) {
                        begin(copyPso.Get());
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {from, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, st,
                                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(at));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto lIntoX = [&]() {  // the dispatch: L copied into X
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {lTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->SetPipelineState(finalPso.Get());
                        r.list->SetComputeRootSignature(cRoot.Get());
                        r.list->SetComputeRootDescriptorTable(0, gpuAt(940));
                        r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    auto plainDrawFrame = [&]() {
                        record(true);
                        writeN();
                        tonemapInto(x2Tex.Get(), x2Rtv);
                        copyFrom(x2Tex.Get(), 930, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        mv::frame_from(g, 1.0, 0);
                    };
                    auto plainDispatchFrame = [&]() {
                        record(true);
                        writeN();
                        tonemapInto(lTex.Get(), lRtv);
                        lIntoX();
                        copyFrom(xTex.Get(), 950, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        mv::frame_from(g, 1.0, 0);
                    };
                    const bool xOutside = !mv::is_room(x2Tex.Get()) && !mv::is_room(xTex.Get());
                    auto runCase = [&](auto frame, double tol, int& wrong, bool& doubled, bool& ctlSingle) {
                        mv::tail_ours_off(true);  // (control first: no texture of ours)
                        for (int i = 0; i < 3; ++i) frame();
                        const uint64_t c0 = mv::final_passes();
                        for (int i = 0; i < 2; ++i) frame();
                        ctlSingle = mv::final_passes() == c0;
                        mv::tail_ours_off(false);
                        for (int i = 0; i < 3; ++i) frame();  // (the tail found, ours made, drawn)
                        const uint64_t p0 = mv::final_passes();
                        frame();
                        doubled = mv::final_passes() > p0;
                        wrong = wrongAgainst(want1, tol, 1.0f);
                    };
                    int x2Wrong = -1, xWrong = -1;
                    bool x2Doubled = false, xDoubled = false, x2Ctl = false, xCtl = false;
                    runCase(plainDrawFrame, 1.5 / 255, x2Wrong, x2Doubled, x2Ctl);
                    runCase(plainDispatchFrame, 4.0 / 255, xWrong, xDoubled, xCtl);
                    const int oursErrors = errors("display tail ours");
                    const bool oursOk =
                        xOutside && x2Doubled && x2Wrong == 0 && xDoubled && xWrong == 0 && oursErrors == 0;
                    std::printf(
                        "d3d12 multiview gate F1 display tail ours: outside_the_room=%d; a draw into one: doubled=%d "
                        "image_wrong=%d; a dispatch into one: doubled=%d image_wrong=%d (of %u) -> %s\n",
                        xOutside ? 1 : 0, x2Doubled ? 1 : 0, x2Wrong, xDoubled ? 1 : 0, xWrong, areaW * areaH * 3,
                        oursOk ? "PASS" : "CHECK (see the FAIL lines)");
                    std::printf(
                        "d3d12 multiview gate F1 display tail ours control: no texture of ours, the final pass single "
                        "(draw %d, dispatch %d) -> %s\n",
                        x2Ctl ? 1 : 0, xCtl ? 1 : 0, x2Ctl && xCtl ? "FAIL as it must" : "CHECK (drawn)");
                    check(oursOk && x2Ctl && xCtl,
                          "chain off: a display tail texture outside the room (a draw's target, a dispatch's UAV): "
                          "its pass made again into a texture of ours, the next pass reads ours: the focus image the "
                          "tonemap of the scene's slice 1; without ours, refused");
                }
                // ---- focus_aa as ACE drives it (the chain off): an offline fixture of ACE's frame, checked on PIXELS.
                // Each frame: S the stereo scene (colour and depth rooms), V a stereo velocity pass (a vectors room,
                // 0.5 x (current - previous) NDC by its pixel shader), M a later writer (the scene colour cleared,
                // both slices, after S), B and C as above, F the final pass with the mod's trigger (its told jitter,
                // its exposure: a 1x1 only a followed list ever moved) armed before its draw. The fake upscaler
                // passes its colour through, marks a 4x4 corner, and reads back what it was given. Asserted: the
                // focus image shows the mark (the AA reaches what the final pass reads), the colour it got is S's
                // (not M's clear), its vectors are the expected focus pixels for the known camera move (sign and
                // size), its jitter the told one x density, its exposure the test's value, both eyes every frame.
                {
                    mv::set_stages(mv::kStagePost | mv::kStageDlss, false);
                    mv::set_focus_aa_for_tests(true, mv::kFocusAaAuto | mv::kFocusAaModUpscaler);
                    std::string verr;
                    static const char kVelVs[] = R"(
cbuffer Pass : register(b1) { float4x4 view0, view1, proj0, proj1, plain0, plain1, prev0, prev1; };
cbuffer Obj : register(b2) { float4x4 model; };
struct VOut { float4 pos : SV_Position; float4 cur : SCREEN_POS; float4 old : SCREEN_POS_PREVIOUS;
              uint vp : SV_ViewportArrayIndex; };
VOut main(float3 p : POSITION, uint id : SV_InstanceID) {
    const bool right = (id & 1) != 0;
    const float4 w = mul(float4(p, 1), model);
    const float4 v = mul(w, right ? view1 : view0);
    VOut o;
    o.pos = mul(v, right ? proj1 : proj0);
    o.cur = mul(v, right ? plain1 : plain0);
    o.old = mul(w, right ? prev1 : prev0);
    o.vp = id & 1;
    return o;
})";
                    static const char kVelPs[] = R"(
float2 main(float4 pos : SV_Position, float4 cur : SCREEN_POS, float4 old : SCREEN_POS_PREVIOUS) : SV_Target {
    return 0.5 * (cur.xy / cur.w - old.xy / old.w);
})";
                    const auto vvs =
                        dxil::compile_hlsl(kVelVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    const auto vps =
                        dxil::compile_hlsl(kVelPs, {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    D3D12_ROOT_PARAMETER vp2[2] = {};
                    vp2[0].ParameterType = vp2[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    vp2[0].Descriptor = {1, 0};
                    vp2[1].Descriptor = {2, 0};
                    const auto vBlob =
                        serialize({2, vp2, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
                    ComPtr<ID3D12RootSignature> vRoot;
                    r.device->CreateRootSignature(0, vBlob.data(), vBlob.size(), IID_PPV_ARGS(&vRoot));
                    D3D12_INPUT_ELEMENT_DESC vl[] = {{"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                                                      D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC vpd{};
                    vpd.pRootSignature = vRoot.Get();
                    vpd.VS = {vvs.data(), vvs.size()};
                    vpd.PS = {vps.data(), vps.size()};
                    vpd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                    vpd.SampleMask = UINT_MAX;
                    vpd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                    vpd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                    vpd.InputLayout = {vl, 1};
                    vpd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                    vpd.NumRenderTargets = 1;
                    vpd.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
                    vpd.SampleDesc.Count = 1;
                    const uint64_t twins0 = mv::count(mv::kTwinsMade);
                    ComPtr<ID3D12PipelineState> vPso;
                    r.device->CreateGraphicsPipelineState(&vpd, IID_PPV_ARGS(&vPso));
                    const auto vUntil = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    while (mv::count(mv::kTwinsMade) == twins0 && std::chrono::steady_clock::now() < vUntil)
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    // the vectors room (an atlas RG16F render target), its view; the constants (identity matrices,
                    // the previous frame's moved by t in NDC: the vectors -t/2 everywhere)
                    D3D12_RESOURCE_DESC vd2 = colour->GetDesc();
                    vd2.Format = DXGI_FORMAT_R16G16_FLOAT;
                    ComPtr<ID3D12Resource> velRoom, vConst, vQuad, expoIn, expoUp, mark, rb;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd2,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                      IID_PPV_ARGS(&velRoom));
                    ComPtr<ID3D12DescriptorHeap> vRtvHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC vrh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&vrh, IID_PPV_ARGS(&vRtvHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE velRtv = vRtvHeap->GetCPUDescriptorHandleForHeapStart();
                    D3D12_RENDER_TARGET_VIEW_DESC vrv{};
                    vrv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    vrv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                    r.device->CreateRenderTargetView(velRoom.Get(), &vrv, velRtv);
                    const float tMove[2] = {0.1f, -0.2f};
                    D3D12_RESOURCE_DESC cbd{D3D12_RESOURCE_DIMENSION_BUFFER,
                                            0,
                                            1024,
                                            1,
                                            1,
                                            1,
                                            DXGI_FORMAT_UNKNOWN,
                                            {1, 0},
                                            D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                            D3D12_RESOURCE_FLAG_NONE};
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&vConst));
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&vQuad));
                    {
                        float* c = nullptr;
                        vConst->Map(0, nullptr, reinterpret_cast<void**>(&c));
                        std::memset(c, 0, 1024);
                        for (int m = 0; m < 9; ++m)  // 8 Pass matrices, then (at 512) the model: identity
                            for (int k = 0; k < 4; ++k) c[(m == 8 ? 128 : m * 16) + k * 4 + k] = 1.0f;
                        for (int m = 6; m < 8; ++m) {  // prev0, prev1 (column-major: register k is column k)
                            c[m * 16 + 0 * 4 + 3] = tMove[0];
                            c[m * 16 + 1 * 4 + 3] = tMove[1];
                        }
                        vConst->Unmap(0, nullptr);
                        float* q = nullptr;
                        vQuad->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        const float quad[12] = {-1, -1, 0.5f, -1, 1, 0.5f, 1, -1, 0.5f, 1, 1, 0.5f};
                        std::memcpy(q, quad, sizeof(quad));
                        vQuad->Unmap(0, nullptr);
                    }
                    // the exposure: a 1x1 R32F the game's upscaler reads, 0.75, its state set by a followed list
                    D3D12_RESOURCE_DESC exd = colour->GetDesc();
                    exd.Width = exd.Height = 1;
                    exd.Format = DXGI_FORMAT_R32_FLOAT;
                    exd.Flags = D3D12_RESOURCE_FLAG_NONE;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &exd,
                                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                      IID_PPV_ARGS(&expoIn));
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&expoUp));
                    {
                        float* e = nullptr;
                        expoUp->Map(0, nullptr, reinterpret_cast<void**>(&e));
                        e[0] = 0.75f;
                        expoUp->Unmap(0, nullptr);
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {expoIn.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                        D3D12_RESOURCE_STATE_COPY_DEST};
                        r.list->ResourceBarrier(1, &b);
                        D3D12_TEXTURE_COPY_LOCATION to{expoIn.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            from{expoUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                        from.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 256};
                        r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    }
                    // the mark: 4x4 of 0.5 (where the scene is the clear's -1: black there without it)
                    D3D12_RESOURCE_DESC md = colour->GetDesc();
                    md.Width = md.Height = 4;
                    md.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                    {
                        const mv::OwnScope own;  // (ours: never a room)
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md,
                                                          D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                          IID_PPV_ARGS(&mark));
                    }
                    D3D12_RESOURCE_DESC rbd = cbd;
                    rbd.Width = 4096;
                    const D3D12_HEAP_PROPERTIES rbp{D3D12_HEAP_TYPE_READBACK};
                    r.device->CreateCommittedResource(&rbp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&rb));
                    {  // (the mark's value: cleared through a view of ours)
                        ComPtr<ID3D12DescriptorHeap> mh;
                        const D3D12_DESCRIPTOR_HEAP_DESC mhd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                        r.device->CreateDescriptorHeap(&mhd, IID_PPV_ARGS(&mh));
                        const mv::OwnScope own;
                        r.device->CreateRenderTargetView(mark.Get(), nullptr, mh->GetCPUDescriptorHandleForHeapStart());
                        r.allocator->Reset();
                        r.list->Reset(r.allocator.Get(), nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {mark.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET};
                        r.list->ResourceBarrier(1, &b);
                        const float half[4] = {0.5f, 0.5f, 0.5f, 1};
                        r.list->ClearRenderTargetView(mh->GetCPUDescriptorHandleForHeapStart(), half, 0, nullptr);
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        r.list->Close();
                        ID3D12CommandList* lists[] = {r.list.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    }
                    struct Seen {
                        ID3D12Resource* mark = nullptr;
                        ID3D12Resource* rb = nullptr;
                        int calls = 0, withExposure = 0;
                        float jitter[2] = {}, density[2] = {};
                        uint32_t w = 0, h = 0;
                    } seen;
                    seen.mark = mark.Get();
                    seen.rb = rb.Get();
                    const auto fakeUp = [](void* context, const mv::FocusUpscale& u) -> bool {
                        auto* sn = static_cast<Seen*>(context);
                        ID3D12GraphicsCommandList* l = u.list;
                        if (!l || !u.output || !u.colour || !u.motion) return false;
                        ++sn->calls;
                        sn->jitter[0] = u.jitter[0], sn->jitter[1] = u.jitter[1];
                        sn->density[0] = u.density[0], sn->density[1] = u.density[1];
                        sn->w = u.width, sn->h = u.height;
                        const D3D12_RESOURCE_STATES in = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        ID3D12Resource* srcs[3] = {u.colour, u.motion, nullptr};
#ifdef SIMQVFR_MV12_FOCUS_AA_OURS
                        if (u.exposure) srcs[2] = u.exposure, ++sn->withExposure;
#endif
                        // what it was given, one texel each (the colour and vectors at 2,2; the exposure)
                        const DXGI_FORMAT fmts[3] = {u.colour->GetDesc().Format, u.motion->GetDesc().Format,
                                                     srcs[2] ? srcs[2]->GetDesc().Format : DXGI_FORMAT_UNKNOWN};
                        D3D12_RESOURCE_BARRIER b[4] = {};
                        UINT nb = 0;
                        for (int i = 0; i < 3; ++i)
                            if (srcs[i])
                                b[nb++].Transition = {srcs[i], 0,
                                                      i == 2 ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                                                             : in,
                                                      D3D12_RESOURCE_STATE_COPY_SOURCE};
                        b[nb++].Transition = {u.output, 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              D3D12_RESOURCE_STATE_COPY_DEST};
                        l->ResourceBarrier(nb, b);
                        for (int i = 0; i < 3; ++i) {
                            if (!srcs[i]) continue;
                            D3D12_TEXTURE_COPY_LOCATION to{sn->rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                                from{srcs[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                            to.PlacedFootprint = {static_cast<UINT64>(i) * 1024, {fmts[i], 1, 1, 1, 256}};
                            const D3D12_BOX one{i == 2 ? 0u : 2u, i == 2 ? 0u : 2u, 0,
                                                i == 2 ? 1u : 3u, i == 2 ? 1u : 3u, 1};
                            l->CopyTextureRegion(&to, 0, 0, 0, &from, &one);
                        }
                        D3D12_TEXTURE_COPY_LOCATION out{u.output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            col{u.colour, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                            mk{sn->mark, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                        l->CopyTextureRegion(&out, 0, 0, 0, &col, nullptr);  // (passed through)
                        l->CopyTextureRegion(&out, 0, 0, 0, &mk, nullptr);   // (the corner marked)
                        for (UINT i = 0; i < nb; ++i)
                            std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
                        l->ResourceBarrier(nb, b);
                        return true;
                    };
                    mv::set_focus_upscaler(fakeUp, &seen);
                    const float told[2] = {0.25f, -0.125f};
                    ID3D12PipelineState* velPso = vPso.Get();
                    bool staticScene = false;             // (the velocity pass: zero but for a small object)
                    ComPtr<ID3D12Resource> quadSmall;     // (that object's quad)
                    std::function<void()> afterVelocity;  // (the packing pass, when run)
                    auto velocityPass = [&]() {
                        begin(velPso);
                        r.list->OMSetRenderTargets(1, &velRtv, FALSE, nullptr);
                        D3D12_VIEWPORT v2[2] = {{0, 0, float(kEye), float(kEye), 0, 1},
                                                {float(kEye), 0, float(kEye), float(kEye), 0, 1}};
                        D3D12_RECT s2[2] = {{0, 0, LONG(kEye), LONG(kEye)}, {LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)}};
                        r.list->RSSetViewports(2, v2);
                        r.list->RSSetScissorRects(2, s2);
                        r.list->SetGraphicsRootSignature(vRoot.Get());
                        r.list->SetGraphicsRootConstantBufferView(0, vConst->GetGPUVirtualAddress());
                        r.list->SetGraphicsRootConstantBufferView(1, vConst->GetGPUVirtualAddress() + 512);
                        if (staticScene) {  // (no motion written for static geometry: zero there)
                            const float none[4] = {};
                            r.list->ClearRenderTargetView(velRtv, none, 0, nullptr);
                        }
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
                        const D3D12_VERTEX_BUFFER_VIEW qv{(staticScene ? quadSmall : vQuad)->GetGPUVirtualAddress(), 48,
                                                          12};
                        r.list->IASetVertexBuffers(0, 1, &qv);
                        r.list->DrawInstanced(4, 2, 0, 0);
                        run();
                    };
                    auto laterWriter = [&]() {  // M: the scene colour cleared after S (both slices: the core's)
                        begin(nullptr);
                        const float seven[4] = {7, 7, 7, 7};
                        r.list->ClearRenderTargetView(rtv, seven, 0, nullptr);
                        run();
                    };
                    // the depth the trigger names: the scene's depth target, or (ACE's case) a hi-Z room a single pass
                    // makes from it (here a clear: no stereo pass ever draws it)
                    ID3D12Resource* armDepth = depth.Get();
                    D3D12_RESOURCE_DESC hzd = colour->GetDesc();
                    hzd.Format = DXGI_FORMAT_R32_FLOAT;
                    hzd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    ComPtr<ID3D12Resource> hiZ;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &hzd,
                                                      D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&hiZ));
                    ComPtr<ID3D12DescriptorHeap> hzHeap;
                    const D3D12_DESCRIPTOR_HEAP_DESC hzh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                    r.device->CreateDescriptorHeap(&hzh, IID_PPV_ARGS(&hzHeap));
                    const D3D12_CPU_DESCRIPTOR_HANDLE hzRtv = hzHeap->GetCPUDescriptorHandleForHeapStart();
                    r.device->CreateRenderTargetView(hiZ.Get(), nullptr, hzRtv);
                    bool hiZPass = false, slice0Writer = false;
                    UINT finalTable = 600;     // (C, the veil, the exposure; the read-only variants swap the veil)
                    auto finalArmed = [&]() {  // F: the final pass, the mod's trigger armed before its draw
                        begin(tonemapPso.Get());
                        D3D12_RESOURCE_BARRIER b3[3] = {};
                        b3[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(3, b3);
                        for (int e = 0; e < 2; ++e) {
                            mv::FocusAaInputs in;
                            in.list = r.list.Get();
                            in.eye = e;
                            in.colour = colour.Get();
                            in.depth = armDepth;
                            in.motion = velRoom.Get();
                            in.gameOutput = colour.Get();
                            in.jitter[0] = told[0], in.jitter[1] = told[1];
#ifdef SIMQVFR_MV12_FOCUS_AA_OURS
                            in.exposure = expoIn.Get();
#endif
                            mv::focus_aa_arm(in);
                        }
                        r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                        const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                        r.list->RSSetViewports(1, &whole);
                        r.list->RSSetScissorRects(1, &sc);
                        r.list->SetGraphicsRootSignature(gRoot.Get());
                        r.list->SetGraphicsRootDescriptorTable(0, gpuAt(finalTable));
                        r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        r.list->DrawInstanced(3, 1, 0, 0);
                        for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                        r.list->ResourceBarrier(3, b3);
                        run();
                    };
                    auto frameAce = [&](bool m) {
                        record(true);
                        velocityPass();
                        if (afterVelocity) afterVelocity();
                        if (hiZPass) {  // (made by a single pass after the scene: its slice 1 never drawn)
                            begin(nullptr);
                            const float far0[4] = {0, 0, 0, 0};
                            r.list->ClearRenderTargetView(hzRtv, far0, 0, nullptr);
                            run();
                        }
                        if (slice0Writer) {  // M, slice 0 only: a copy into the scene colour from outside the rooms
                            begin(nullptr);
                            D3D12_RESOURCE_BARRIER w{};
                            w.Transition = {colour.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            D3D12_RESOURCE_STATE_COPY_DEST};
                            r.list->ResourceBarrier(1, &w);
                            D3D12_TEXTURE_COPY_LOCATION to{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                                from{mark.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                            r.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                            std::swap(w.Transition.StateBefore, w.Transition.StateAfter);
                            r.list->ResourceBarrier(1, &w);
                            run();
                        }
                        if (m) laterWriter();
                        keptB(100);
                        unseenC();
                        finalArmed();
                        mv::frame_from(g, 1.0, 0);
                    };
                    auto focusImg = [&]() {
                        ID3D12Resource* img = nullptr;
                        if (!mv::debug_image(img, fillState) || !img || img->GetDesc().Width != areaW)
                            return std::vector<uint8_t>{};
                        return bytes8(img, fillState, areaW, areaH, img->GetDesc().Format);
                    };
                    auto readRb = [&](float (&colourTexel)[4], float (&mvTexel)[2], float& expoTexel) {
                        uint8_t* q = nullptr;
                        rb->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        std::memcpy(colourTexel, q, 16);
                        const uint16_t* h16 = reinterpret_cast<const uint16_t*>(q + 1024);
                        auto half = [](uint16_t hv) {
                            const uint32_t sgn = (hv >> 15) & 1, ex = (hv >> 10) & 31, man = hv & 1023;
                            const float v = ex == 0
                                                ? std::ldexp(static_cast<float>(man), -24)
                                                : std::ldexp(static_cast<float>(man | 1024), static_cast<int>(ex) - 25);
                            return sgn ? -v : v;
                        };
                        mvTexel[0] = half(h16[0]), mvTexel[1] = half(h16[1]);
                        std::memcpy(&expoTexel, q + 2048, 4);
                        rb->Unmap(0, nullptr);
                    };
                    // the plain image (no AA yet: the first frame learns which rooms are the inputs)
                    frameAce(true);
                    const std::vector<uint8_t> plainImg = focusImg();
                    uint64_t v0f = 0, d0f = 0, v1f = 0, d1f = 0;
                    int framesOk = 0, markBad = 0, restBad = 0, colourBad = 0, mvBad = 0, jitterBad = 0, expoBad = 0;
                    float lastMv[2] = {}, lastColour[4] = {}, lastExpo = 0, wantMv[2] = {};
                    const int kFixtureFrames = 20;
                    uint64_t fl0 = 0, ff0 = 0, fx0 = 0, fl1 = 0, ff1 = 0, fx1 = 0;
                    mv::deferred_counts(fl0, ff0, fx0);
                    const uint64_t finals0 = mv::final_passes();
                    for (int fr = 0; fr < kFixtureFrames; ++fr) {
                        mv::deferred_views(v0f, d0f);
                        const int calls0 = seen.calls;
                        frameAce(true);
                        mv::deferred_views(v1f, d1f);
                        const std::vector<uint8_t> fimg = focusImg();
                        float ct[4] = {}, mt[2] = {}, et = 0;
                        readRb(ct, mt, et);
                        // marked corner: 4x4 at each eye's focus view origin changed (red); the rest as the plain image
                        int mb = fimg.empty() ? 1 : 0, rest = fimg.empty() || plainImg.empty() ? 1 : 0;
                        for (UINT y = 0; y < areaH && !fimg.empty() && !plainImg.empty(); ++y)
                            for (UINT x = 0; x < areaW; ++x) {
                                const UINT lx = x % (areaW / 2);
                                const bool corner = lx < 4 && y < 4;
                                for (int c = 0; c < 3; ++c) {
                                    const int got = fimg[y * 512 + x * 4 + c], was = plainImg[y * 512 + x * 4 + c];
                                    if (corner)
                                        mb += c == 0 && std::abs(got - was) <= 2 ? 1 : 0;
                                    else
                                        rest += std::abs(got - was) > 2 ? 1 : 0;
                                }
                            }
                        // the expected vectors: v = 0.5 x (current - previous) = -t/2 NDC; towards the previous
                        // frame in eye pixels (-v.x x eye width, +v.y x eye height), x density
                        wantMv[0] = (tMove[0] / 2) * kEye * seen.density[0];
                        wantMv[1] = (-tMove[1] / 2) * kEye * seen.density[1];
                        const bool mvOk = std::fabs(mt[0] - wantMv[0]) < 0.02f * std::fabs(wantMv[0]) + 0.01f &&
                                          std::fabs(mt[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                        const bool jitOk = std::fabs(seen.jitter[0] - told[0] * seen.density[0]) < 1e-4f &&
                                           std::fabs(seen.jitter[1] - told[1] * seen.density[1]) < 1e-4f;
                        const bool colOk = ct[0] != 7.0f;  // (S's scene, not M's clear)
                        const bool expoOk = et == 0.75f;
                        markBad += mb ? 1 : 0;
                        restBad += rest ? 1 : 0;
                        colourBad += colOk ? 0 : 1;
                        mvBad += mvOk ? 0 : 1;
                        jitterBad += jitOk ? 0 : 1;
                        expoBad += expoOk ? 0 : 1;
                        framesOk += v1f == v0f + 2 && d1f == d0f && seen.calls == calls0 + 2 && !mb && !rest && colOk &&
                                            mvOk && jitOk && expoOk
                                        ? 1
                                        : 0;
                        if (fr == kFixtureFrames - 1 && !fimg.empty() && !plainImg.empty())
                            std::printf(
                                "  (ace fixture: corner 0,0 got %d,%d,%d plain %d,%d,%d; 1,1 got %d plain %d)\n",
                                fimg[0], fimg[1], fimg[2], plainImg[0], plainImg[1], plainImg[2], fimg[512 + 4],
                                plainImg[512 + 4]);
                        std::memcpy(lastMv, mt, sizeof(mt));
                        std::memcpy(lastColour, ct, sizeof(ct));
                        lastExpo = et;
                    }
                    // ACE's ground: static geometry writes no motion (its velocity room 0 there; only a small object
                    // drawn), and a packing pass (a dispatch per eye, its constant buffer the inverse, current and
                    // previous projections and the eye's pixel offset) makes the camera motion from depth. The focus
                    // views' vectors at a static texel must be the camera move (the core's own camera motion, from
                    // the packing pass's rows of this frame).
                    static const char kPackCs[] = R"(
cbuffer Pack : register(b0) {
    column_major float4x4 inverseViewProj; column_major float4x4 viewProj; column_major float4x4 prevViewProj;
    float2 rcpRes; float2 jitter; int4 indices; float4 misc; float2 pixelOffset; float2 pad;
};
Texture2D<float> depthT : register(t0);
Texture2D<float2> velT : register(t1);
RWTexture2D<float2> outT : register(u0);
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
    const uint2 px = uint2(pixelOffset + float2(id.xy));
    const float d = depthT.Load(int3(px, 0));
    const float2 v = velT.Load(int3(px, 0));
    float2 o = 0;
    if (v.x == 0 && v.y == 0) {
        const float2 uv = (float2(id.xy) + 0.5) * rcpRes;
        const float4 ndc = float4(uv.x * 2 - 1, -(uv.y * 2 - 1), d, 1);
        const float4 p = mul(inverseViewProj, ndc);
        const float4 w = float4(p.xyz / p.w, 1);
        const float4 c = mul(viewProj, w), q = mul(prevViewProj, w);
        o = (c.xy / c.w - q.xy / q.w) * float2(0.5, -0.5);
    }
    const float2 own = float2(v.x, -v.y);
    outT[px] = (v.x != 0 || v.y != 0 ? own : o) * misc.z;
})";
                    const auto packCs =
                        dxil::compile_hlsl(kPackCs, {L"-T", L"cs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    D3D12_DESCRIPTOR_RANGE pr[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
                                                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0}};
                    D3D12_ROOT_PARAMETER pp3[3] = {};
                    pp3[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                    pp3[0].Descriptor = {0, 0};
                    pp3[1].ParameterType = pp3[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                    pp3[1].DescriptorTable = {1, &pr[0]};
                    pp3[2].DescriptorTable = {1, &pr[1]};
                    const auto pBlob = serialize({3, pp3, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
                    ComPtr<ID3D12RootSignature> packRoot;
                    r.device->CreateRootSignature(0, pBlob.data(), pBlob.size(), IID_PPV_ARGS(&packRoot));
                    uint32_t pc0 = 0, pf0 = 0, pc1 = 0, pf1 = 0;
#ifdef SIMQVFR_MV12_CAMERA_MOTION
                    mv::camera_motion_counts(pc0, pf0);
#endif
                    D3D12_COMPUTE_PIPELINE_STATE_DESC pkd{};
                    pkd.pRootSignature = packRoot.Get();
                    pkd.CS = {packCs.data(), packCs.size()};
                    ComPtr<ID3D12PipelineState> packPso;
                    r.device->CreateComputePipelineState(&pkd, IID_PPV_ARGS(&packPso));
                    const auto pUntil = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    do {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
#ifdef SIMQVFR_MV12_CAMERA_MOTION
                        mv::camera_motion_counts(pc1, pf1);
#endif
                    } while (pf1 == pf0 && std::chrono::steady_clock::now() < pUntil);
                    // its constant buffers (identity inverse and current, the previous moved by t: camera motion
                    // -t/2 in the vectors' convention), its output (not a room: UAV only), its views
                    ComPtr<ID3D12Resource> packCb, packOut;
                    D3D12_RESOURCE_DESC pcb = cbd;
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &pcb,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&packCb));
                    {
                        float* c = nullptr;
                        packCb->Map(0, nullptr, reinterpret_cast<void**>(&c));
                        std::memset(c, 0, 1024);
                        for (int eye = 0; eye < 2; ++eye) {
                            float* e = c + eye * 128;  // (512 bytes apart: two buffers)
                            for (int m = 0; m < 3; ++m)
                                for (int k = 0; k < 4; ++k) e[m * 16 + k * 4 + k] = 1.0f;
                            e[32 + 12] = tMove[0];  // prevViewProj's column 3: the translation
                            e[32 + 13] = tMove[1];
                            e[48] = 1.0f / kEye, e[49] = 1.0f / kEye;  // rcpRes
                            e[58] = -1.0f;                             // misc.z: the sign
                            e[60] = eye ? float(kEye) : 0.0f;          // pixelOffset
                        }
                        packCb->Unmap(0, nullptr);
                    }
                    D3D12_RESOURCE_DESC pod = vd2;
                    pod.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &pod,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                      IID_PPV_ARGS(&packOut));
                    r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &cbd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                      IID_PPV_ARGS(&quadSmall));
                    {
                        float* q = nullptr;
                        quadSmall->Map(0, nullptr, reinterpret_cast<void**>(&q));
                        const float quad[12] = {0.6f, 0.6f, 0.5f, 0.6f, 1, 0.5f, 1, 0.6f, 0.5f, 1, 1, 0.5f};
                        std::memcpy(q, quad, sizeof(quad));
                        quadSmall->Unmap(0, nullptr);
                    }
                    D3D12_SHADER_RESOURCE_VIEW_DESC vsv{};
                    vsv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    vsv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    vsv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    vsv.Texture2D.MipLevels = 1;
                    r.device->CreateShaderResourceView(velRoom.Get(), &vsv, cpuAt(big.Get(), 1300));
                    r.device->CreateShaderResourceView(velRoom.Get(), &vsv, cpuAt(big.Get(), 1301));
                    D3D12_UNORDERED_ACCESS_VIEW_DESC puv{};
                    puv.Format = DXGI_FORMAT_R16G16_FLOAT;
                    puv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    r.device->CreateUnorderedAccessView(packOut.Get(), nullptr, &puv, cpuAt(big.Get(), 1302));
                    auto packingPass = [&]() {  // the game's packing pass: a dispatch per eye
                        begin(nullptr);
                        D3D12_RESOURCE_BARRIER b{};
                        b.Transition = {velRoom.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                        r.list->ResourceBarrier(1, &b);
                        r.list->SetPipelineState(packPso.Get());
                        r.list->SetComputeRootSignature(packRoot.Get());
                        r.list->SetComputeRootDescriptorTable(1, gpuAt(1300));
                        r.list->SetComputeRootDescriptorTable(2, gpuAt(1302));
                        for (int eye = 0; eye < 2; ++eye) {
                            r.list->SetComputeRootConstantBufferView(0, packCb->GetGPUVirtualAddress() + eye * 512);
                            r.list->Dispatch(kEye / 8, kEye / 8, 1);
                        }
                        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                        r.list->ResourceBarrier(1, &b);
                        run();
                    };
                    staticScene = true;
                    afterVelocity = packingPass;
                    float camMv[2] = {};
                    int camFrames = 0;
                    frameAce(true);  // (the rooms learned)
                    for (int fr = 0; fr < 4; ++fr) {
                        uint64_t ca0 = 0, cb0 = 0, ca1 = 0, cb1 = 0;
                        mv::deferred_views(ca0, cb0);
                        frameAce(true);
                        mv::deferred_views(ca1, cb1);
                        float ct[4] = {}, et = 0;
                        readRb(ct, camMv, et);
                        const bool mvOk = std::fabs(camMv[0] - wantMv[0]) < 0.02f * std::fabs(wantMv[0]) + 0.01f &&
                                          std::fabs(camMv[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                        camFrames += ca1 == ca0 + 2 && cb1 == cb0 && mvOk ? 1 : 0;
                    }
                    staticScene = false;  // (the packing pass stays: once found, a frame without it gets no AA)
                    const bool camOk = camFrames == 4 && pf1 > pf0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture camera motion: static geometry writes no "
                        "motion, the packing pass found=%d, a static texel's vectors %.3f,%.3f (want %.3f,%.3f), "
                        "frames ok %d of 4 -> %s\n",
                        pf1 > pf0 ? 1 : 0, camMv[0], camMv[1], wantMv[0], wantMv[1], camFrames,
                        camOk ? "PASS" : "CHECK");
                    // The box moving with the gaze: each frame both boxes 1/16 NDC right. A static texel's vectors gain
                    // the box's move (its origin's move in eye pixels x density), from the frame the move is drawn in.
                    float boxMv[2] = {};
                    const float boxStep = 0.0625f;
                    for (int fr = 0; fr < 3; ++fr) {
                        g.centre[0][0] += boxStep;
                        g.centre[1][0] += boxStep;
                        frameAce(true);
                        float ct[4] = {}, et = 0;
                        readRb(ct, boxMv, et);
                    }
                    const float boxWant = wantMv[0] + boxStep * 0.5f * kEye * seen.density[0];
                    const bool boxOk = std::fabs(boxMv[0] - boxWant) < 0.02f * std::fabs(boxWant) + 0.01f &&
                                       std::fabs(boxMv[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture box move: the boxes %.4f NDC right each frame: "
                        "vectors %.3f,%.3f (want %.3f,%.3f: the camera move plus the box's) -> %s\n",
                        boxStep, boxMv[0], boxMv[1], boxWant, wantMv[1], boxOk ? "PASS" : "CHECK");
                    g.centre[0][0] -= 3 * boxStep;
                    g.centre[1][0] -= 3 * boxStep;
                    frameAce(true);
                    frameAce(true);
                    // ACE's case: the trigger names a hi-Z room made from the scene depth by a single pass; and a
                    // slice-0-only writer after S: the depth is the scene's depth target's, both eyes done, the image
                    // marked as before.
                    auto variant = [&](bool hz, bool s0) {
                        hiZPass = hz, slice0Writer = s0;
                        armDepth = hz ? hiZ.Get() : depth.Get();
                        int ok = 0;
                        frameAce(true);  // (the trigger's rooms learned)
                        for (int fr = 0; fr < 4; ++fr) {
                            uint64_t a0 = 0, b0 = 0, a1 = 0, b1 = 0;
                            mv::deferred_views(a0, b0);
                            frameAce(true);
                            mv::deferred_views(a1, b1);
                            const std::vector<uint8_t> vimg = focusImg();
                            bool marked = !vimg.empty() && !plainImg.empty();
                            for (UINT y = 0; y < 4 && marked; ++y)
                                for (UINT x = 0; x < 4; ++x)
                                    marked = marked &&
                                             std::abs(int(vimg[y * 512 + x * 4]) - int(plainImg[y * 512 + x * 4])) > 2;
                            float ct[4] = {}, mt[2] = {}, et = 0;
                            readRb(ct, mt, et);
                            ok += a1 == a0 + 2 && b1 == b0 && marked && ct[0] != 7.0f && ct[0] != 0.5f ? 1 : 0;
                        }
                        hiZPass = slice0Writer = false;
                        armDepth = depth.Get();
                        return ok;
                    };
                    const int hzOk = variant(true, false), s0Ok = variant(false, true);
                    const bool variantsOk = hzOk == 4 && s0Ok == 4;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture variants: the trigger's depth a hi-Z room made "
                        "by a single pass, frames ok %d of 4; a slice-0-only writer after the scene, frames ok "
                        "%d of 4 -> %s\n",
                        hzOk, s0Ok, variantsOk ? "PASS" : "CHECK");
                    // The sign pinned by structure: a vectors shader writing previous - current (the minuend the previous
                    // position) gives the same focus vectors. Control (computed): the vectors at ACE's told scale (1 x
                    // density, what the core used before) are wrong in size and x sign.
                    static const char kVelPsFlipped[] = R"(
float2 main(float4 pos : SV_Position, float4 cur : SCREEN_POS, float4 old : SCREEN_POS_PREVIOUS) : SV_Target {
    return 0.5 * (old.xy / old.w - cur.xy / cur.w);
})";
                    const auto vps2 = dxil::compile_hlsl(kVelPsFlipped,
                                                         {L"-T", L"ps_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &verr);
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC vpd2 = vpd;
                    vpd2.PS = {vps2.data(), vps2.size()};
                    const uint64_t twins1 = mv::count(mv::kTwinsMade);
                    ComPtr<ID3D12PipelineState> vPso2;
                    r.device->CreateGraphicsPipelineState(&vpd2, IID_PPV_ARGS(&vPso2));
                    const auto vUntil2 = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    while (mv::count(mv::kTwinsMade) == twins1 && std::chrono::steady_clock::now() < vUntil2)
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    {  // (the previous - current shader's room content is +t/2: its prev matrices are the same)
                        float* c = nullptr;
                        vConst->Map(0, nullptr, reinterpret_cast<void**>(&c));
                        for (int m = 6; m < 8; ++m) {
                            c[m * 16 + 0 * 4 + 3] = tMove[0];
                            c[m * 16 + 1 * 4 + 3] = tMove[1];
                        }
                        vConst->Unmap(0, nullptr);
                    }
                    velPso = vPso2.Get();
                    float flipMv[2] = {};
                    for (int fr = 0; fr < 3; ++fr) {
                        frameAce(true);
                        float ct[4] = {}, et = 0;
                        readRb(ct, flipMv, et);
                    }
                    velPso = vPso.Get();
                    const bool flipOk = std::fabs(flipMv[0] - wantMv[0]) < 0.02f * std::fabs(wantMv[0]) + 0.01f &&
                                        std::fabs(flipMv[1] - wantMv[1]) < 0.02f * std::fabs(wantMv[1]) + 0.01f;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture vectors sign: a shader writing previous - "
                        "current: %.3f,%.3f (want %.3f,%.3f) -> %s\n",
                        flipMv[0], flipMv[1], wantMv[0], wantMv[1], flipOk ? "PASS" : "CHECK");
                    const float oldRule[2] = {(-tMove[0] / 2) * seen.density[0], (-tMove[1] / 2) * seen.density[1]};
                    const bool oldWrong = std::fabs(oldRule[0] - wantMv[0]) > 1.0f;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture vectors control (computed): the raw values x "
                        "ACE's told scale 1 x density give %.3f,%.3f (want %.3f,%.3f) -> %s\n",
                        oldRule[0], oldRule[1], wantMv[0], wantMv[1],
                        oldWrong ? "FAIL as it must" : "CHECK (can't tell)");
                    // ACE on track: FXAA after the tonemap. In one list: the trigger armed, the tonemap over C into
                    // L (a display-referred room), the final pass a copy of L. The focus AA goes into the scene copy,
                    // which only the display tail's first pass reads: our deferred list draws the tail again before
                    // the final pass, so the mark reaches the focus image. Control: the tail not drawn again there
                    // (its passes once, in the game's list, before the AA): no mark.
                    int tailMarked = 0, tailCtlMarked = 0, tailRest = 0;
                    int oursMarked = 0, oursCtlMarked = 0, oursRest = 0;
                    bool oursOutside = false;
                    {
                        static const char kCopyPs2[] = R"(
Texture2D<float4> A : register(t0);
float4 main(float4 pos : SV_Position) : SV_Target { return A.Load(int3(pos.xy, 0)); })";
                        const auto cps2 = dxil::compile_hlsl(kCopyPs2, {L"-T", L"ps_6_0", L"-E", L"main"}, &verr);
                        D3D12_GRAPHICS_PIPELINE_STATE_DESC cpd2 = fp;
                        cpd2.PS = {cps2.data(), cps2.size()};
                        cpd2.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        ComPtr<ID3D12PipelineState> copyPso2;
                        r.device->CreateGraphicsPipelineState(&cpd2, IID_PPV_ARGS(&copyPso2));
                        D3D12_RESOURCE_DESC ld2 = colour->GetDesc();
                        ld2.DepthOrArraySize = 1;
                        ld2.MipLevels = 1;
                        ld2.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        ld2.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                        ComPtr<ID3D12Resource> lAce;
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld2,
                                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                          IID_PPV_ARGS(&lAce));
                        ComPtr<ID3D12DescriptorHeap> lh;
                        const D3D12_DESCRIPTOR_HEAP_DESC lhd2{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
                        r.device->CreateDescriptorHeap(&lhd2, IID_PPV_ARGS(&lh));
                        const D3D12_CPU_DESCRIPTOR_HANDLE lAceRtv = lh->GetCPUDescriptorHandleForHeapStart();
                        D3D12_RENDER_TARGET_VIEW_DESC lv2{};
                        lv2.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        lv2.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                        r.device->CreateRenderTargetView(lAce.Get(), &lv2, lAceRtv);
                        D3D12_SHADER_RESOURCE_VIEW_DESC ls2{};
                        ls2.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
                        ls2.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        ls2.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        ls2.Texture2D.MipLevels = 1;
                        for (UINT k = 0; k < 3; ++k)
                            r.device->CreateShaderResourceView(lAce.Get(), &ls2, cpuAt(big.Get(), 1400 + k));
                        // (the tail's texture: L, a room; then LX, one outside the room: a texture of ours for it)
                        ID3D12Resource* tailTex = lAce.Get();
                        D3D12_CPU_DESCRIPTOR_HANDLE tailRtv = lAceRtv;
                        UINT tailTable = 1400;
                        auto tailArmed = [&]() {  // the trigger, the tonemap into L, the copy: one list
                            begin(tonemapPso.Get());
                            D3D12_RESOURCE_BARRIER b3[3] = {};
                            b3[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            b3[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            b3[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                D3D12_RESOURCE_STATE_COPY_DEST,
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(3, b3);
                            for (int e = 0; e < 2; ++e) {
                                mv::FocusAaInputs in;
                                in.list = r.list.Get();
                                in.eye = e;
                                in.colour = colour.Get();
                                in.depth = armDepth;
                                in.motion = velRoom.Get();
                                in.gameOutput = colour.Get();
                                in.jitter[0] = told[0], in.jitter[1] = told[1];
#ifdef SIMQVFR_MV12_FOCUS_AA_OURS
                                in.exposure = expoIn.Get();
#endif
                                mv::focus_aa_arm(in);
                            }
                            const D3D12_RECT sc{0, 0, LONG(kAtlasW), LONG(kEye)};
                            r.list->OMSetRenderTargets(1, &tailRtv, FALSE, nullptr);
                            r.list->RSSetViewports(1, &whole);
                            r.list->RSSetScissorRects(1, &sc);
                            r.list->SetGraphicsRootSignature(gRoot.Get());
                            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(600));
                            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                            r.list->DrawInstanced(3, 1, 0, 0);
                            D3D12_RESOURCE_BARRIER lb{};
                            lb.Transition = {tailTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                             D3D12_RESOURCE_STATE_RENDER_TARGET,
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                            r.list->ResourceBarrier(1, &lb);
                            r.list->SetPipelineState(copyPso2.Get());
                            r.list->OMSetRenderTargets(1, &swRtv, FALSE, nullptr);
                            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(tailTable));
                            r.list->DrawInstanced(3, 1, 0, 0);
                            std::swap(lb.Transition.StateBefore, lb.Transition.StateAfter);
                            r.list->ResourceBarrier(1, &lb);
                            for (auto& x : b3) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
                            r.list->ResourceBarrier(3, b3);
                            run();
                        };
                        auto frameTail = [&]() {
                            record(true);
                            velocityPass();
                            if (afterVelocity) afterVelocity();
                            keptB(100);
                            unseenC();
                            tailArmed();
                            mv::frame_from(g, 1.0, 0);
                        };
                        auto cornerDiff = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
                            int corner = 0, rest = 0;
                            for (UINT y = 0; y < areaH && !a.empty() && !b.empty(); ++y)
                                for (UINT x = 0; x < areaW; ++x) {
                                    const bool c4 = x % (areaW / 2) < 4 && y < 4;
                                    for (int c = 0; c < 3; ++c) {
                                        const bool differs =
                                            std::abs(int(a[y * 512 + x * 4 + c]) - int(b[y * 512 + x * 4 + c])) > 2;
                                        (c4 ? corner : rest) += differs ? 1 : 0;
                                    }
                                }
                            return std::make_pair(corner, rest);
                        };
                        mv::deferred_tail_off(true);  // (control first: the AA's mark never reaches the image)
                        for (int fr = 0; fr < 4; ++fr) frameTail();
                        const std::vector<uint8_t> tailCtlImg = focusImg();
                        tailCtlMarked = tailCtlImg.empty() ? -1 : cornerDiff(tailCtlImg, plainImg).first;
                        mv::deferred_tail_off(false);
                        for (int fr = 0; fr < 2; ++fr) frameTail();  // (the tail captured from the next frame)
                        for (int fr = 0; fr < 4; ++fr) {
                            frameTail();
                            const std::vector<uint8_t> tailImg = focusImg();
                            const auto d = cornerDiff(tailImg, tailCtlImg);
                            tailMarked += !tailImg.empty() && !tailCtlImg.empty() && d.first >= 4 * 4 * 2 ? 1 : 0;
                            tailRest = std::max(tailRest, d.second);
                        }
                        // LX outside the room: the tonemap made again into ours, drawn again in our deferred list.
                        ComPtr<ID3D12Resource> lAceX;
                        mv::set_touch(false, true);  // (the game's, made while rooms are off: outside the room)
                        r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ld2,
                                                          D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                          IID_PPV_ARGS(&lAceX));
                        mv::set_touch(true, true);
                        ComPtr<ID3D12DescriptorHeap> lxh;
                        r.device->CreateDescriptorHeap(&lhd2, IID_PPV_ARGS(&lxh));
                        r.device->CreateRenderTargetView(lAceX.Get(), &lv2, lxh->GetCPUDescriptorHandleForHeapStart());
                        for (UINT k = 0; k < 3; ++k)
                            r.device->CreateShaderResourceView(lAceX.Get(), &ls2, cpuAt(big.Get(), 1410 + k));
                        tailTex = lAceX.Get();
                        tailRtv = lxh->GetCPUDescriptorHandleForHeapStart();
                        tailTable = 1410;
                        oursOutside = !mv::is_room(lAceX.Get());
                        mv::deferred_tail_off(true);  // (control first)
                        for (int fr = 0; fr < 4; ++fr) frameTail();
                        const std::vector<uint8_t> oursCtlImg = focusImg();
                        oursCtlMarked = oursCtlImg.empty() ? -1 : cornerDiff(oursCtlImg, plainImg).first;
                        mv::deferred_tail_off(false);
                        for (int fr = 0; fr < 2; ++fr) frameTail();
                        for (int fr = 0; fr < 4; ++fr) {
                            frameTail();
                            const std::vector<uint8_t> img2 = focusImg();
                            const auto d = cornerDiff(img2, oursCtlImg);
                            oursMarked += !img2.empty() && !oursCtlImg.empty() && d.first >= 4 * 4 * 2 ? 1 : 0;
                            oursRest = std::max(oursRest, d.second);
                        }
                    }
                    const bool oursAaOk =
                        oursOutside && oursMarked == 4 && oursRest == 0 && errors("ace fixture tail ours") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail ours: the tonemap's target outside the "
                        "room=%d, the AA's mark through ours drawn again in our deferred list, frames marked %d of 4, "
                        "other texels changed %d -> %s\n",
                        oursOutside ? 1 : 0, oursMarked, oursRest, oursAaOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail ours control: the tail not drawn again "
                        "there, marked texels %d -> %s\n",
                        oursCtlMarked, oursCtlMarked == 0 ? "FAIL as it must" : "CHECK (marked anyway)");
                    check(
                        oursAaOk && oursCtlMarked == 0,
                        "focus aa with a display tail outside the room: ours drawn again after the AA in our deferred "
                        "list carries the AA into the focus image; drawn once (before it), it can't");
                    const bool tailAaOk = tailMarked == 4 && tailRest == 0 && errors("ace fixture tail") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail: the AA's mark through the tail drawn "
                        "again in our deferred list, frames marked %d of 4, other texels changed %d -> %s\n",
                        tailMarked, tailRest, tailAaOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture display tail control: the tail not drawn again "
                        "there, marked texels %d -> %s\n",
                        tailCtlMarked, tailCtlMarked == 0 ? "FAIL as it must" : "CHECK (marked anyway)");
                    check(tailAaOk && tailCtlMarked == 0,
                          "focus aa with a display tail: the tail's passes drawn again after the AA in our deferred "
                          "list carry the AA into the focus image; drawn once (before it), they can't");
                    // ACE's lensDirt: the final pass also reads a read-only texture made where the core didn't see it
                    // and never moved by a barrier (made in COMMON: promoted implicitly; or made in a read state).
                    // Our deferred list reads it as it is (no barrier), as the game's pass did: the final pass drawn
                    // again there, no debug error. Control: the same with ALLOW_RENDER_TARGET (a state the core can't
                    // know): refused, as before.
                    int asIsDone[2] = {}, rtDone = 0;
                    {
                        D3D12_RESOURCE_DESC dd = colour->GetDesc();
                        dd.Width = 7, dd.Height = 5;  // (no veil level: read as it is by the redraw in the game's list)
                        dd.MipLevels = 1;
                        dd.DepthOrArraySize = 1;
                        dd.Flags = D3D12_RESOURCE_FLAG_NONE;
                        ComPtr<ID3D12Resource> dirt[3];
                        {
                            const mv::OwnScope own;  // (made where the core doesn't see it, as ACE's lensDirt)
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd,
                                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                              IID_PPV_ARGS(&dirt[0]));
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd,
                                                              D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                              IID_PPV_ARGS(&dirt[1]));
                            dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd,
                                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                              IID_PPV_ARGS(&dirt[2]));
                        }
                        for (UINT k = 0; k < 3; ++k) {  // tables 1500, 1510, 1520: C, dirt k, the exposure
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1500 + 10 * k), cpuAt(stage.Get(), 7),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                            r.device->CreateShaderResourceView(dirt[k].Get(), &sv2, cpuAt(stage.Get(), 10 + k));
                            r.device->CopyDescriptorsSimple(
                                1, cpuAt(big.Get(), 1501 + 10 * k), cpuAt(stage.Get(), 10 + k),
                                D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);  // (as a game does)
                            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 1502 + 10 * k), cpuAt(stage.Get(), 2),
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                        }
                        auto doneWith = [&](UINT k) {
                            finalTable = 1500 + 10 * k;
                            frameAce(true);  // (its reads learned)
                            uint64_t a0 = 0, d0 = 0, x0 = 0, a1 = 0, d1 = 0, x1 = 0;
                            mv::deferred_counts(a0, d0, x0);
                            for (int fr = 0; fr < 4; ++fr) frameAce(true);
                            mv::deferred_counts(a1, d1, x1);
                            finalTable = 600;
                            std::printf(
                                "  (read-only variant %u: deferred lists %llu, drawn again %llu, refused %llu; "
                                "read as it is lines %d)\n",
                                k, static_cast<unsigned long long>(a1 - a0), static_cast<unsigned long long>(d1 - d0),
                                static_cast<unsigned long long>(x1 - x0), log_count("read as it is (made"));
                            return static_cast<int>(d1 - d0);
                        };
                        asIsDone[0] = doneWith(0);
                        asIsDone[1] = doneWith(1);
                        rtDone = doneWith(2);
                        frameAce(true);
                    }
                    const bool asIsOk = asIsDone[0] == 4 && asIsDone[1] == 4 && errors("read as it is") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa read-only texture: made unseen and never barriered, read by "
                        "the final pass: drawn again in our deferred list %d of 4 (made in COMMON), %d of 4 (made in "
                        "PIXEL_SHADER_RESOURCE), debug errors 0 -> %s\n",
                        asIsDone[0], asIsDone[1], asIsOk ? "PASS" : "CHECK");
                    std::printf(
                        "d3d12 multiview gate focus aa read-only texture control: the same with ALLOW_RENDER_TARGET, "
                        "drawn again %d of 4 -> %s\n",
                        rtDone, rtDone == 0 ? "FAIL as it must" : "CHECK (read as it is)");
                    check(asIsOk && rtDone == 0,
                          "focus aa: a read-only texture the game's final pass reads with no barrier in the submission "
                          "is read as it is by our deferred redraw; a writable one stays refused");
                    mv::deferred_counts(fl1, ff1, fx1);
                    std::printf(
                        "  (ace fixture: deferred lists %llu, final pass drawn again %llu, refused %llu; in the "
                        "game's list %llu; post source %d)\n",
                        static_cast<unsigned long long>(fl1 - fl0), static_cast<unsigned long long>(ff1 - ff0),
                        static_cast<unsigned long long>(fx1 - fx0),
                        static_cast<unsigned long long>(mv::final_passes() - finals0), mv::post_source());
                    const bool fixtureOk = framesOk == kFixtureFrames && flipOk && oldWrong && variantsOk && boxOk &&
                                           camOk && errors("ace fixture") == 0;
                    std::printf(
                        "d3d12 multiview gate focus aa ace fixture: frames_ok=%d of %d; image: mark_missing=%d "
                        "rest_changed=%d; inputs: colour_was_M=%d (last %.2f); vectors_wrong=%d (last %.3f,%.3f want "
                        "%.3f,%.3f focus px); jitter_wrong=%d (last %.4f,%.4f told %.4f,%.4f x density %.2f); "
                        "exposure_wrong=%d (last %.3f, %d calls with it) -> %s\n",
                        framesOk, kFixtureFrames, markBad, restBad, colourBad, lastColour[0], mvBad, lastMv[0],
                        lastMv[1], wantMv[0], wantMv[1], jitterBad, seen.jitter[0], seen.jitter[1], told[0], told[1],
                        seen.density[0], expoBad, lastExpo, seen.withExposure,
                        fixtureOk ? "PASS" : "CHECK (see the counts)");
                    mv::set_focus_upscaler(nullptr, nullptr);
                    mv::set_focus_aa_for_tests(false, 0);
                    mv::set_stages(mv::kStagePost, false);
                    check(fixtureOk,
                          "focus aa (ACE's frame, the chain off): the AA reaches the image the final pass reads, from "
                          "S's colour (not a later writer's), its vectors the camera move in focus pixels (sign and "
                          "size), its jitter the told one, its exposure the game's, both eyes every frame, 0 debug "
                          "errors");
                }
                mv::set_post_chain(true);
                tonemap();
                mv::frame_from(g, 1.0, 0);
            }
            mv::submitted(nullptr, 0);
            mv::swapchain_gone(&chainKey);
            mv::set_stages(mv::kStagePost, true);
        }
        // ---- Slice 1's freshness: C written on slice 0 by an unseen writer (an indirect dispatch: its writes aren't
        // enumerated) with the scene colour made readable as its window opened; the doubled pass that reads C (C into
        // D) finds C's slice 1 stale and fills it from the scene colour's slice 1 first (a copy). Control: the same
        // with no input made readable as the window opened: not filled, the focus image held.
        {
            mv::set_stages(mv::kStagePost, false);
            ComPtr<ID3D12CommandSignature> sig;
            const D3D12_INDIRECT_ARGUMENT_DESC arg{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
            const D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &arg, 0};
            r.device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&sig));
            D3D12_RESOURCE_DESC ad = bd;
            ad.Width = 256;
            ComPtr<ID3D12Resource> args;
            r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &ad, D3D12_RESOURCE_STATE_GENERIC_READ,
                                              nullptr, IID_PPV_ARGS(&args));
            {
                D3D12_DISPATCH_ARGUMENTS* a = nullptr;
                args->Map(0, nullptr, reinterpret_cast<void**>(&a));
                *a = {kAtlasW / 8, kEye / 8, 1};
                args->Unmap(0, nullptr);
            }
            // withInput: the scene colour made readable in the barrier that opens C's write window.
            auto unseenThenRead = [&](bool withInput) {
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                ID3D12DescriptorHeap* hs[] = {big.Get()};
                r.list->SetDescriptorHeaps(1, hs);
                D3D12_RESOURCE_BARRIER open[3] = {};  // (the scene colour first: of B's format too, the first wins)
                open[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                open[1].Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                open[2].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                if (withInput) {
                    r.list->ResourceBarrier(3, open);
                } else {
                    r.list->ResourceBarrier(2, open);  // (the inputs readable first, on their own)
                    r.list->ResourceBarrier(1, &open[2]);
                }
                r.list->SetPipelineState(csPso2.Get());  // (B into C, through an indirect dispatch: unseen)
                r.list->SetComputeRootSignature(cRoot.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(200));
                r.list->ExecuteIndirect(sig.Get(), 1, args.Get(), 0, nullptr, 0);
                D3D12_RESOURCE_BARRIER fb[2] = {};
                fb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
                fb[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                r.list->ResourceBarrier(2, fb);
                r.list->SetPipelineState(finalPso.Get());  // (C into D: doubled, it reads C)
                r.list->SetComputeRootSignature(cRoot.Get());
                r.list->SetComputeRootDescriptorTable(0, gpuAt(500));
                r.list->Dispatch(kAtlasW / 8, kEye / 8, 1);
                D3D12_RESOURCE_BARRIER back[4] = {};
                back[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_RENDER_TARGET};
                back[1].Transition = {dTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET};
                back[2] = open[0];
                back[3] = open[1];
                for (int k = 2; k < 4; ++k) std::swap(back[k].Transition.StateBefore, back[k].Transition.StateAfter);
                r.list->ResourceBarrier(4, back);
                r.list->Close();
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            };
            auto sameAsScene = [&]() {  // C's slice 1 against the scene colour's (the fill's copy), in the focus area
                const std::vector<float> c1 = read_slice(r, cTex.Get(), 1), s1 = read_slice(r, colour.Get(), 1);
                int wrong = 0;
                for (UINT y = 0; y < used.focusH; ++y)
                    for (UINT x = 0; x < 2 * used.focusW; ++x)
                        for (int c = 0; c < 4; ++c)
                            wrong += c1[(y * kAtlasW + x) * 4 + c] == s1[(y * kAtlasW + x) * 4 + c] ? 0 : 1;
                return wrong;
            };
            // Control first: no input as the window opened (C's slice 1 as the last doubled pass left it).
            record(true);
            mv::frame_from(g, 1.0, 0);
            const uint64_t held0 = mv::count(mv::kPostHeld);
            unseenThenRead(false);
            mv::frame_from(g, 1.0, 0);
            const int ctlWrong = sameAsScene();
            const bool ctlHeld = mv::count(mv::kPostHeld) > held0;
            std::printf(
                "d3d12 multiview gate F1b freshness fill control: no input as the window opened, slice 1 differs in "
                "%d, held=%d (%llu frames) -> %s\n",
                ctlWrong, ctlHeld ? 1 : 0, static_cast<unsigned long long>(mv::count(mv::kPostHeld) - held0),
                ctlWrong && ctlHeld ? "FAIL as it must" : "CHECK (filled without lineage)");
            record(true);
            mv::frame_from(g, 1.0, 0);
            unseenThenRead(true);
            mv::frame_from(g, 1.0, 0);
            const int wrong = sameAsScene();
            const bool ok = wrong == 0 && ctlWrong && ctlHeld && errors("freshness fill") == 0;
            std::printf("d3d12 multiview gate F1b freshness fill: slice1_wrong=%d of %u -> %s\n", wrong,
                        2 * used.focusW * used.focusH * 4, ok ? "PASS" : "CHECK (see the FAIL lines)");
            check(ok,
                  "freshness: a slice 1 left stale by an unseen writer is filled from the input made readable as its "
                  "window opened, before the doubled pass reads it; without one the focus image is held");
            mv::set_stages(mv::kStagePost, true);
        }
        // ---- F1b stage 3 (DLSS per focus view): the core's half (NGX doesn't run on WARP: the mod's evaluation isn't
        // here). An upscaler input traced to its room texture (itself, copied from it); our focus output handed back
        // into slice 1 now (the game's output a room texture), after the game copies its output into one, and after
        // a full-screen pass reads it and writes one. The focus shift moves slice 1's coverage by its pixels.
        {
            mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
            const UINT fw = used.focusW, fh = used.focusH;
            // upscaled: a focus view's upscaled image, 0.75 everywhere; the game's per-view output (not a room texture).
            ComPtr<ID3D12Resource> upscaled, perView;
            D3D12_RESOURCE_DESC od = colour->GetDesc();
            od.Width = fw;
            od.Height = fh;
            od.Flags = D3D12_RESOURCE_FLAG_NONE;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&upscaled));
            od.Width = kEye;
            od.Height = kEye;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&perView));
            {
                float* q = nullptr;
                up2->Map(0, nullptr, reinterpret_cast<void**>(&q));
                for (UINT i = 0; i < 256 * fh / 4; ++i) q[i] = 0.75f;  // (rows of 256 bytes: 16 texels)
                up2->Unmap(0, nullptr);
            }
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            for (UINT x0 = 0; x0 < fw; x0 += 16) {  // (the upload's rows hold 16 texels: the image in strips)
                D3D12_TEXTURE_COPY_LOCATION to{upscaled.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                    from{up2.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
                from.PlacedFootprint.Footprint = {DXGI_FORMAT_R32G32B32A32_FLOAT, std::min(16u, fw - x0), fh, 1, 256};
                r.list->CopyTextureRegion(&to, x0, 0, 0, &from, nullptr);
            }
            D3D12_RESOURCE_BARRIER ob{};
            ob.Transition = {upscaled.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, &ob);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            // focus_source: the room colour itself; the per-view texture once copied from it; a texture of a format
            // several room textures share and no lineage: none.
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            D3D12_RESOURCE_BARRIER cb[2] = {};
            cb[0].Transition = {colour.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(1, cb);
            D3D12_TEXTURE_COPY_LOCATION to{perView.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                from{colour.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            const D3D12_BOX left{0, 0, 0, kEye, kEye, 1};
            r.list->CopyTextureRegion(&to, 0, 0, 0, &from, &left);
            mv::FocusSource itself, copied, none;
            const bool srcItself = mv::focus_source(r.list.Get(), colour.Get(), itself) && itself.how == 1 &&
                                   itself.subresource == 1 && itself.rect[1][0] == fw && itself.rect[1][2] == fw &&
                                   itself.state == D3D12_RESOURCE_STATE_COPY_SOURCE &&
                                   close_to(itself.density[0], fw / (kEye * g.box), 1e-4);
            const bool srcCopied =
                mv::focus_source(r.list.Get(), perView.Get(), copied) && copied.how == 2 && copied.room == colour.Get();
            const bool srcNone = !mv::focus_source(r.list.Get(), veilTex.Get(), none);
            std::swap(cb[0].Transition.StateBefore, cb[0].Transition.StateAfter);
            r.list->ResourceBarrier(1, cb);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            check(srcItself && srcCopied && srcNone && errors("dlss sources") == 0,
                  "dlss: upscaler inputs traced (the room texture itself with its state in the list; a copy of it); "
                  "a texture with no lineage and no single room of its format: none");
            // Hand-backs: into cTex (a room texture, its slice 1 cleared to -3 by postRecord's clear) now; then a copy
            // of the game's per-view output into bTex; then a full-screen pass that reads it and writes bTex.
            auto rect_is = [&](const std::vector<float>& px, int eye, float v) {
                int wrong = 0;
                for (UINT y = 0; y < fh; ++y)
                    for (UINT x = eye * fw; x < (eye + 1) * fw; ++x) wrong += px[(y * kAtlasW + x) * 4] == v ? 0 : 1;
                return wrong;
            };
            const uint64_t hands0 = mv::count(mv::kHandBacks);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            const float clearC[4] = {-3, -3, -3, -3}, clearB[4] = {-2, -2, -2, -2};
            r.list->ClearRenderTargetView(cRtv, clearC, 0, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            cb[0].Transition = {cTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
            r.list->ResourceBarrier(1, cb);
            const int now =
                mv::focus_hand_back(r.list.Get(), cTex.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            const int later =
                mv::focus_hand_back(r.list.Get(), perView.Get(), 0, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            std::swap(cb[0].Transition.StateBefore, cb[0].Transition.StateAfter);
            cb[1].Transition = {perView.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_COPY_SOURCE};
            r.list->ResourceBarrier(2, cb);
            D3D12_RESOURCE_BARRIER bb{};
            bb.Transition = {bTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_COPY_DEST};
            r.list->ResourceBarrier(1, &bb);
            D3D12_TEXTURE_COPY_LOCATION intoB{bTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}},
                fromView{perView.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            r.list->CopyTextureRegion(&intoB, 0, 0, 0, &fromView, nullptr);  // (the game composing its eye's output)
            std::swap(bb.Transition.StateBefore, bb.Transition.StateAfter);
            r.list->ResourceBarrier(1, &bb);
            std::swap(cb[1].Transition.StateBefore, cb[1].Transition.StateAfter);
            r.list->ResourceBarrier(1, &cb[1]);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const std::vector<float> c1h = read_slice(r, cTex.Get(), 1), b1h = read_slice(r, bTex.Get(), 1),
                                     b0h = read_slice(r, bTex.Get(), 0);
            const int nowWrong = rect_is(c1h, 1, 0.75f) + rect_is(c1h, 0, -3.0f);
            const int copyWrong = rect_is(b1h, 0, 0.75f) + rect_is(b1h, 1, -2.0f);
            const bool b0Kept = b0h[0] != 0.75f;  // (slice 0 holds the game's copy, never upscaled)
            // The pass trigger: the game's composite reads the per-view output (table at 400) and writes bTex.
            r.device->CreateShaderResourceView(perView.Get(), &sv2, cpuAt(stage.Get(), 6));
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 400), cpuAt(stage.Get(), 6),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 401));
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 402), cpuAt(stage.Get(), 2),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), postPso.Get());
            const int laterPass =
                mv::focus_hand_back(r.list.Get(), perView.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            ID3D12DescriptorHeap* hs[] = {big.Get()};
            r.list->SetDescriptorHeaps(1, hs);
            D3D12_RESOURCE_BARRIER pb[3] = {};
            pb[0].Transition = {perView.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            pb[1].Transition = {veilTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            pb[2].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(3, pb);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            r.list->RSSetViewports(1, &whole);
            const D3D12_RECT wholeRect{0, 0, LONG(kAtlasW), LONG(kEye)};
            r.list->RSSetScissorRects(1, &wholeRect);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(400));
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            for (auto& x : pb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(3, pb);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const int passWrong = rect_is(read_slice(r, bTex.Get(), 1), 1, 0.75f);
            const uint64_t hands = mv::count(mv::kHandBacks) - hands0;
            std::snprintf(what, sizeof(what),
                          "dlss: focus outputs handed back into slice 1 (now %d wrong; after the game's copy %d wrong; "
                          "after its composite pass %d wrong; %llu in all), slice 0 left the game's",
                          nowWrong, copyWrong, passWrong, static_cast<unsigned long long>(hands));
            const bool handsOk = now == 1 && later == 2 && laterPass == 2 && nowWrong == 0 && copyWrong == 0 &&
                                 passWrong == 0 && b0Kept && hands == 3;
            check(handsOk && errors("dlss hand-backs") == 0, what);
            // The pass after the upscaler does more than copy (the game's per-view output x 2 + 0.5 over the right eye,
            // read by its viewport's coordinates): made again on slice 1 reading our upscaled view in its place, so its
            // work applies to ours (2.0 where ours is 0.75).
            constexpr char kUvVs[] = R"(
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
O main(uint id : SV_VertexID) {
    O o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
    o.uv = p;
    return o;
})";
            constexpr char kMorePs[] = R"(
Texture2D<float4> A : register(t0);
float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    return A.Load(int3(uv * float2(64, 64), 0)) * 2 + 0.5;
})";
            const auto uvs = dxil::compile_hlsl(kUvVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
            const auto mps = dxil::compile_hlsl(kMorePs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC fp2 = fp;
            fp2.VS = {uvs.data(), uvs.size()};
            fp2.PS = {mps.data(), mps.size()};
            ComPtr<ID3D12PipelineState> morePso;
            r.device->CreateGraphicsPipelineState(&fp2, IID_PPV_ARGS(&morePso));
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 410), cpuAt(stage.Get(), 6),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 411), cpuAt(stage.Get(), 2),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            r.device->CopyDescriptorsSimple(1, cpuAt(big.Get(), 412), cpuAt(stage.Get(), 2),
                                            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const uint64_t read0 = mv::count(mv::kHandsRead);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), morePso.Get());
            const int pendMore =
                mv::focus_hand_back(r.list.Get(), perView.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            r.list->SetDescriptorHeaps(1, hs);
            D3D12_RESOURCE_BARRIER mb[2] = {};
            mb[0].Transition = {perView.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            mb[1].Transition = {expo.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            r.list->ResourceBarrier(2, mb);
            r.list->OMSetRenderTargets(1, &bRtv, FALSE, nullptr);
            r.list->ClearRenderTargetView(bRtv, clearB, 0, nullptr);
            const D3D12_VIEWPORT rightVp{float(kEye), 0, float(kEye), float(kEye), 0, 1};
            const D3D12_RECT rightSc{LONG(kEye), 0, LONG(kAtlasW), LONG(kEye)};
            r.list->RSSetViewports(1, &rightVp);
            r.list->RSSetScissorRects(1, &rightSc);
            r.list->SetGraphicsRootSignature(gRoot.Get());
            r.list->SetGraphicsRootDescriptorTable(0, gpuAt(410));
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            r.list->DrawInstanced(3, 1, 0, 0);
            for (auto& x : mb) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            r.list->ResourceBarrier(2, mb);
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const std::vector<float> m1 = read_slice(r, bTex.Get(), 1), m0 = read_slice(r, bTex.Get(), 0);
            int moreWrong = 0, moreEye = 0;
            for (UINT y = 0; y < fh; ++y)
                for (UINT x = 0; x < 2 * fw; ++x)
                    for (int c = 0; c < 4; ++c)
                        moreWrong += m1[(y * kAtlasW + x) * 4 + c] == (x >= fw ? 2.0f : -2.0f) ? 0 : 1;
            for (UINT y = 0; y < kEye; ++y)
                for (UINT x = kEye; x < kAtlasW; ++x)
                    moreEye +=
                        close_to(m0[(y * kAtlasW + x) * 4], a0[(y * kAtlasW + x - kEye) * 4] * 2 + 0.5, 1e-4) ? 0 : 1;
            const bool moreOk =
                pendMore == 2 && moreWrong == 0 && moreEye == 0 && mv::count(mv::kHandsRead) == read0 + 1;
            std::printf(
                "d3d12 multiview gate F1b dlss hand-back read by the next pass: pending=%d focus_wrong=%d "
                "eye_wrong=%d read=%llu -> %s\n",
                pendMore, moreWrong, moreEye, static_cast<unsigned long long>(mv::count(mv::kHandsRead) - read0),
                moreOk ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf(
                "d3d12 multiview gate F1b dlss hand-back read control: a whole-atlas pass, ours copied after it "
                "(its x 2 + 0.5 lost: 0.75 in the focus view, %d wrong) -> %s\n",
                passWrong, passWrong == 0 ? "FAIL as it must" : "CHECK");
            check(moreOk && errors("dlss hand-back read") == 0,
                  "dlss: the pass after the upscaler (x 2 + 0.5) made again on slice 1 reads our upscaled view in "
                  "place of the game's output: its work applies to ours");
            // A depth-stencil source (the room depth): its focus view copied out through the core's stage (D3D12
            // copies depth only whole), its state from the list's barriers, then carried from the list closed last
            // that moved it; a room texture no list ever moved: refused, never assumed.
            {
                record(true);  // (the focus views' depth in slice 1)
                ComPtr<ID3D12Resource> oursD, depthBack, oursBack, eTex;
                D3D12_RESOURCE_DESC dd2 = colour->GetDesc();
                dd2.Width = fw;
                dd2.Height = fh;
                dd2.Format = DXGI_FORMAT_R32_FLOAT;
                dd2.Flags = D3D12_RESOURCE_FLAG_NONE;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd2, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&oursD));
                D3D12_RESOURCE_DESC ed = colour->GetDesc();
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ed, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                  nullptr, IID_PPV_ARGS(&eTex));  // (a room texture never moved)
                D3D12_RESOURCE_DESC two = depth->GetDesc();
                two.DepthOrArraySize = 2;
                D3D12_PLACED_SUBRESOURCE_FOOTPRINT dfp{};
                UINT64 depthBytes = 0;
                r.device->GetCopyableFootprints(&two, 1, 1, 0, &dfp, nullptr, nullptr, &depthBytes);
                const D3D12_HEAP_PROPERTIES rbh{D3D12_HEAP_TYPE_READBACK};
                D3D12_RESOURCE_DESC rbd = bd;
                rbd.Width = depthBytes;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&depthBack));
                rbd.Width = 256 * kEye;
                r.device->CreateCommittedResource(&rbh, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&oursBack));
                const uint64_t focusCopies0 = mv::count(mv::kFocusCopies);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                D3D12_RESOURCE_BARRIER db{};
                db.Transition = {depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                 D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &db);
                mv::FocusSource ds;
                const bool dsFound = mv::focus_source(r.list.Get(), depth.Get(), ds) && ds.how == 1 &&
                                     ds.stateFrom == 1 && ds.state == D3D12_RESOURCE_STATE_COPY_SOURCE;
                const int staged = mv::focus_copy(r.list.Get(), ds, 1, oursD.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION toBack{depthBack.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                    fromDepth{depth.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                toBack.PlacedFootprint = {0, dfp.Footprint};
                fromDepth.SubresourceIndex = 1;
                r.list->CopyTextureRegion(&toBack, 0, 0, 0, &fromDepth, nullptr);
                std::swap(db.Transition.StateBefore, db.Transition.StateAfter);
                r.list->ResourceBarrier(1, &db);
                D3D12_RESOURCE_BARRIER ob2{};
                ob2.Transition = {oursD.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
                r.list->ResourceBarrier(1, &ob2);
                D3D12_TEXTURE_COPY_LOCATION toOurs{oursBack.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}},
                    fromOurs{oursD.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                toOurs.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, fw, fh, 1, 256};
                r.list->CopyTextureRegion(&toOurs, 0, 0, 0, &fromOurs, nullptr);
                std::swap(ob2.Transition.StateBefore, ob2.Transition.StateAfter);
                r.list->ResourceBarrier(1, &ob2);
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                int depthWrong = 0, depthCovered = 0;
                {
                    float* dq = nullptr;
                    float* oq = nullptr;
                    depthBack->Map(0, nullptr, reinterpret_cast<void**>(&dq));
                    oursBack->Map(0, nullptr, reinterpret_cast<void**>(&oq));
                    const UINT dp = dfp.Footprint.RowPitch / 4;
                    for (UINT y = 0; y < fh; ++y)
                        for (UINT x = 0; x < fw; ++x) {
                            const float want = dq[y * dp + fw + x], got = oq[y * 64 + x];
                            depthWrong += got == want ? 0 : 1;
                            depthCovered += want < 1.0f ? 1 : 0;
                        }
                    depthBack->Unmap(0, nullptr);
                    oursBack->Unmap(0, nullptr);
                }
                // Carried: a list that doesn't move the depth (the list above closed with it back in DEPTH_WRITE).
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                mv::FocusSource carried, unknown;
                const bool carriedOk =
                    // (2 carried; 3 when exact: the list that left it already submitted on this list's queue)
                    mv::focus_source(r.list.Get(), depth.Get(), carried) &&
                    (carried.stateFrom == 2 || carried.stateFrom == 3) &&
                    carried.state == D3D12_RESOURCE_STATE_DEPTH_WRITE &&
                    mv::focus_copy(r.list.Get(), carried, 0, oursD.Get(), D3D12_RESOURCE_STATE_COPY_DEST) == 2;
                const bool unknownRefused =
                    mv::focus_source(r.list.Get(), eTex.Get(), unknown) && unknown.stateFrom == 0 &&
                    mv::focus_copy(r.list.Get(), unknown, 0, oursD.Get(), D3D12_RESOURCE_STATE_COPY_DEST) == 0;
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                const bool depthOk = dsFound && staged == 2 && depthWrong == 0 && depthCovered > 0 && carriedOk &&
                                     unknownRefused && mv::count(mv::kFocusCopies) == focusCopies0 + 2;
                std::printf(
                    "d3d12 multiview gate F1b dlss depth copy: found=%d staged=%d wrong=%d covered=%d "
                    "carried=%d unknown_refused=%d -> %s\n",
                    dsFound ? 1 : 0, staged, depthWrong, depthCovered, carriedOk ? 1 : 0, unknownRefused ? 1 : 0,
                    depthOk ? "PASS" : "CHECK (see the FAIL lines)");
                std::printf(
                    "d3d12 multiview gate F1b dlss depth copy control: a room texture no list moved, copied=%d "
                    "-> %s\n",
                    unknownRefused ? 0 : 1, unknownRefused ? "FAIL as it must" : "CHECK (copied)");
                check(depthOk && errors("dlss depth copy") == 0,
                      "dlss: a depth-stencil focus source copied out whole through the core's stage, its state from "
                      "the list or carried from the one closed last; a state never known refused");
            }
            // The focus shift: a pixel to the right moves slice 1's covered pixels of that eye a pixel right.
            auto covered = [&](const std::vector<float>& px, int eye) {
                std::vector<int> c;
                for (UINT y = 0; y < fh; ++y)
                    for (UINT x = eye * fw; x < (eye + 1) * fw; ++x)
                        if (px[(y * kAtlasW + x) * 4] != -1.0f) c.push_back(static_cast<int>(y * kAtlasW + x));
                return c;
            };
            record(true);
            const std::vector<float> plain = read_slice(r, colour.Get(), 1);
            mv::Geometry moved = g;
            moved.shift[0][0] = 1.0f;
            mv::frame_from(moved, 1.0, 0);
            record(true);
            const std::vector<float> shiftedPx = read_slice(r, colour.Get(), 1);
            mv::frame_from(g, 1.0, 0);
            std::vector<int> c0 = covered(plain, 0), cMoved = covered(shiftedPx, 0);
            for (int& i : c0) ++i;
            const bool shiftOk = !c0.empty() && c0 == cMoved && covered(plain, 1) == covered(shiftedPx, 1);
            check(shiftOk && errors("dlss shift") == 0,
                  "dlss: a focus shift of one pixel moves that eye's focus view a pixel right (the other's unchanged)");
            // Control: the stage off: no source, no hand-back.
            mv::set_stages(mv::kStagePost, true);
            mv::FocusSource offSrc;
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            const bool offRefused =
                !mv::focus_source(r.list.Get(), colour.Get(), offSrc) &&
                mv::focus_hand_back(r.list.Get(), cTex.Get(), 0, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE) == 0;
            r.list->Close();
            std::printf(
                "d3d12 multiview gate F1b dlss: sources=%d/%d/%d hand_backs=%llu now_wrong=%d copy_wrong=%d "
                "pass_wrong=%d shift=%d -> %s\n",
                srcItself ? 1 : 0, srcCopied ? 1 : 0, srcNone ? 1 : 0, static_cast<unsigned long long>(hands), nowWrong,
                copyWrong, passWrong, shiftOk ? 1 : 0,
                handsOk && srcItself && srcCopied && srcNone && shiftOk ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf("d3d12 multiview gate F1b dlss control: stage off, source and hand-back refused=%d -> %s\n",
                        offRefused ? 1 : 0, offRefused ? "FAIL as it must" : "CHECK (the control was served)");
            check(offRefused, "dlss: control, the stage off serves no source and no hand-back");
            // A room texture made with its whole mip chain (MipLevels 0): slice 1's mip 0 is subresource `mips`, not
            // 1. A hand-back into it lands there whole (with the mips taken as 1 it went into mip 1 of slice 0, past
            // that mip's size: an out-of-bounds copy the driver takes as it is without the debug layer).
            {
                mv::set_stages(mv::kStagePost | mv::kStageDlss, true);
                D3D12_RESOURCE_DESC md = colour->GetDesc();
                md.MipLevels = 0;
                md.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                const uint64_t rooms0 = mv::count(mv::kRoomTextures), handsM0 = mv::count(mv::kHandBacks);
                ComPtr<ID3D12Resource> mipped, outT;
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &md,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                  IID_PPV_ARGS(&mipped));
                r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COPY_DEST,
                                                  nullptr, IID_PPV_ARGS(&outT));
                const UINT mips = mv::mip_count(md), slice1 = mv::subresource(0, 1, 0, mips, 2);
                uint64_t checked0 = 0, refused0 = 0, checked1 = 0, refused1 = 0;
                mv::validate_counts(checked0, refused0);
                r.allocator->Reset();
                r.list->Reset(r.allocator.Get(), nullptr);
                // (no barrier of this list names it: the plain entry refuses, it never guesses a state; the caller
                // who knows it, as focus_aa does after the game's copy, hands it over)
                const uint64_t dropped0 = mv::count(mv::kHandBacksDropped);
                const int unknown = mv::focus_hand_back(r.list.Get(), mipped.Get(), 1, upscaled.Get(),
                                                        D3D12_RESOURCE_STATE_COPY_SOURCE);
                const bool refusedUnknown = unknown == 0 && mv::count(mv::kHandBacksDropped) == dropped0 + 1;
                std::printf(
                    "d3d12 multiview gate F1b hand-back state: a room texture's state unknown in the list: "
                    "handed=%d -> %s\n",
                    unknown, refusedUnknown ? "refused (no guessed state): PASS" : "CHECK (a state guessed)");
                check(refusedUnknown, "dlss: a hand-back into a room texture of unknown state is refused, not guessed");
                const int handed =
                    mv::hand_back_as(r.list.Get(), mipped.Get(), 1, upscaled.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                r.list->Close();
                {
                    ID3D12CommandList* lists[] = {r.list.Get()};
                    r.queue->ExecuteCommandLists(1, lists);
                    r.wait();
                }
                mv::validate_counts(checked1, refused1);
                const std::vector<float> mipPx =
                    read_slice(r, mipped.Get(), slice1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                const int mipWrong = rect_is(mipPx, 1, 0.75f);
                const int mipErrors = errors("dlss hand-back into a mipped room");
                const bool mipOk = mipped && mv::count(mv::kRoomTextures) == rooms0 + 1 && handed == 1 &&
                                   mv::count(mv::kHandBacks) == handsM0 + 1 && mipWrong == 0 && mipErrors == 0 &&
                                   refused1 == refused0 && checked1 > checked0;
                std::printf(
                    "d3d12 multiview gate F1b validate mips: room_mips=%u slice1_sub=%u handed=%d focus_wrong=%d "
                    "debug_errors=%d checked=%llu refused=%llu -> %s\n",
                    mips, slice1, handed, mipWrong, mipErrors, static_cast<unsigned long long>(checked1 - checked0),
                    static_cast<unsigned long long>(refused1 - refused0),
                    mipOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(mipOk,
                      "validate: a hand-back into a room texture made with its whole mip chain lands in slice "
                      "1's mip 0, no debug layer error, nothing refused");
                // Control: the index the mips taken as 1 gave (a bare 1: mip 1 of slice 0, half the size) is past
                // that mip for a focus view as large as the eye (the density cap) at eye 1's place.
                D3D12_RESOURCE_DESC wide = md;
                wide.DepthOrArraySize = 2;
                const D3D12_RESOURCE_DESC ud = perView->GetDesc();
                const D3D12_BOX ubox{0, 0, 0, kEye, kEye, 1};
                const char* oldWhy = slice1 != 1 && !mv::copy_fault(wide, slice1, kEye, 0, 0, ud, 0, &ubox)
                                         ? mv::copy_fault(wide, 1, kEye, 0, 0, ud, 0, &ubox)
                                         : nullptr;
                std::printf("d3d12 multiview gate F1b validate mips control: the old index 1 -> %s (%s)\n",
                            oldWhy ? "FAIL as it must" : "CHECK (the old index passed)", oldWhy ? oldWhy : "-");
                check(oldWhy != nullptr, "validate: control, the old slice-1 index of a mipped room is refused");
                // A focus copy whose rect is past the room: refused by the validation (nothing reaches D3D12), and
                // with it off the debug layer sees the same call (the control).
                auto copyPast = [&](bool validateOn, int& got, int& layerErrors, uint64_t& refusedNow) {
                    mv::set_validate(validateOn);
                    uint64_t c0 = 0, f0 = 0, c1 = 0, f1 = 0;
                    mv::validate_counts(c0, f0);
                    // (a list of its own: unvalidated, the debug layer fails its Close, and it is never run)
                    ComPtr<ID3D12CommandAllocator> a2;
                    ComPtr<ID3D12GraphicsCommandList> l2;
                    r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a2));
                    r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a2.Get(), nullptr,
                                                IID_PPV_ARGS(&l2));
                    D3D12_RESOURCE_BARRIER mb{};
                    mb.Transition = {mipped.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_STATE_COPY_SOURCE};
                    l2->ResourceBarrier(1, &mb);
                    mv::FocusSource past;
                    got = -1;
                    if (mv::focus_source(l2.Get(), mipped.Get(), past) && past.stateFrom == 1) {
                        past.rect[1][0] = kAtlasW;  // (past the room's width)
                        got = mv::focus_copy(l2.Get(), past, 1, outT.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                    }
                    std::swap(mb.Transition.StateBefore, mb.Transition.StateAfter);
                    l2->ResourceBarrier(1, &mb);
                    if (SUCCEEDED(l2->Close()) && validateOn) {
                        ID3D12CommandList* lists[] = {l2.Get()};
                        r.queue->ExecuteCommandLists(1, lists);
                        r.wait();
                    }
                    mv::validate_counts(c1, f1);
                    refusedNow = f1 - f0;
                    layerErrors =
                        errors(validateOn ? "a focus copy past the room, validated" : "the same, unvalidated");
                    mv::set_validate(true);
                };
                int gotOn = 0, gotOff = 0, errOn = 0, errOff = 0;
                uint64_t refOn = 0, refOff = 0;
                copyPast(true, gotOn, errOn, refOn);
                if (iq) copyPast(false, gotOff, errOff, refOff);  // (never an invalid copy run without the layer)
                const bool pastOk = gotOn == 0 && refOn == 1 && errOn == 0;
                std::printf("d3d12 multiview gate F1b validate refuse: copied=%d refused=%llu debug_errors=%d -> %s\n",
                            gotOn, static_cast<unsigned long long>(refOn), errOn,
                            pastOk ? "PASS" : "CHECK (see the FAIL lines)");
                check(pastOk, "validate: a focus copy past the room refused, nothing reaches D3D12");
                const bool controlFails = !iq || (gotOff == 1 && refOff == 0 && errOff > 0);
                std::printf(
                    "d3d12 multiview gate F1b validate refuse control: validation off, copied=%d debug_errors=%d -> "
                    "%s\n",
                    gotOff, errOff, controlFails ? "FAIL as it must" : "CHECK (the control was served)");
                check(controlFails,
                      "validate: control, the same copy unvalidated reaches D3D12 (the debug layer errs)");
                mv::set_stages(mv::kStagePost, true);
            }
        }
        // A live resize of a veil: the game releases it and makes it again at a quarter (possibly at the same
        // address); ours for the old one retired with it, a new one made at the new size, the doubled draw still right.
        {
            mv::set_stages(mv::kStagePost, true);
            const uint64_t made0 = mv::count(mv::kVeilsMade), retired0 = mv::count(mv::kVeilsRetired);
            const void* oldAddress = veilTex.Get();
            D3D12_RESOURCE_DESC vq = veilTex->GetDesc();
            vq.Width = kAtlasW / 4;
            vq.Height = kEye / 4;
            veilTex.Reset();
            const uint64_t retiredAtRelease = mv::count(mv::kVeilsRetired) - retired0;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vq, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&veilTex));
            const bool sameAddress = veilTex.Get() == oldAddress;
            r.device->CreateShaderResourceView(veilTex.Get(), &sv2, cpuAt(big.Get(), 101));
            const std::vector<float> scene1 = read_slice(r, colour.Get(), 1);  // (the scene the post reads now)
            postRecord(whole, false);
            const std::vector<float> rb1 = read_slice(r, bTex.Get(), 1);
            int resizeWrong = 0;
            for (UINT y = 0; y < areaH; ++y)
                for (UINT x = 0; x < areaW; ++x) {
                    const size_t i = (y * kAtlasW + x) * 4;
                    resizeWrong +=
                        close_to(rb1[i], scene1[i], 1e-4) && close_to(rb1[i + 1], scene1[i + 1], 1e-4) ? 0 : 1;
                }
            const bool resized = retiredAtRelease == 1 && mv::count(mv::kVeilsMade) == made0 + 1 && resizeWrong == 0;
            std::printf(
                "d3d12 multiview gate F1b veil resize: retired_at_release=%llu made=%llu same_address=%d "
                "draw_wrong=%d -> %s\n",
                static_cast<unsigned long long>(retiredAtRelease),
                static_cast<unsigned long long>(mv::count(mv::kVeilsMade) - made0), sameAddress ? 1 : 0, resizeWrong,
                resized ? "PASS" : "CHECK (see the FAIL lines)");
            if (!sameAddress)
                std::puts(
                    "note the resized veil didn't take the old one's address here (the same-address case is "
                    "the release's: ours retired with it)");
            check(resized && errors("veil resize") == 0,
                  "post: a veil released and made again at another size: ours retired with it, a new one made, the "
                  "doubled draw right");
        }
        // Control: the stage off (a mod that doesn't ask for it): slice 1 of the post's output stays as cleared.
        mv::set_stages(0, true);
        postRecord(whole, false);
        const std::vector<float> off1 = read_slice(r, bTex.Get(), 1);
        int offWrong = 0;
        for (UINT y = 0; y < areaH; ++y)
            for (UINT x = 0; x < areaW; ++x) {
                const size_t i = (y * kAtlasW + x) * 4;
                offWrong += close_to(off1[i], a1[i], 1e-4) ? 0 : 1;
            }
        std::printf("d3d12 multiview gate F1b post control: stage off, focus pixels wrong=%d of %u -> %s\n", offWrong,
                    areaW * areaH, offWrong > 0 ? "FAIL as it must" : "CHECK (the control passed)");
        check(offWrong > 0 && errors("post control") == 0, "post: control, the stage off leaves slice 1 unposted");
        mv::frame_from(g, 1.0, 0);
    }

    // ---- F1b stage 2 (per eye): a draw into one eye made again into that eye's focus view ----
    // A pipeline whose vertex shader isn't a stereo one (transparents, smoke, mirrors), drawn once per eye with that
    // eye's viewport: its per-eye twin is queued at its first per-eye draw, then each draw is made again into the eye's
    // focus view (two viewports, the eye's own constants). Slice 1 must hold both focus views as the stereo pass draws
    // them. Control: the stage off leaves the focus views empty.
    {
        mv::set_stages(mv::kStagePost | mv::kStagePerEye, true);
        const auto vs1 = dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
        one.VS = {vs1.data(), vs1.size()};
        ComPtr<ID3D12PipelineState> eyePso;
        r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&eyePso));
        auto perEyeRecord = [&]() {
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), eyePso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(root.Get());
            const float shift[4] = {};
            r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
            r.list->IASetVertexBuffers(0, 1, &vbv);
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                r.list->RSSetViewports(1, &v);
                r.list->RSSetScissorRects(1, &sc);
                r.list->DrawInstanced(4, 1, 0, 0);
            }
            r.list->Close();
            ID3D12CommandList* lists[] = {r.list.Get()};
            r.queue->ExecuteCommandLists(1, lists);
            r.wait();
        };
        const uint64_t twins0 = mv::count(mv::kPerEyeTwins), doubled0 = mv::count(mv::kPerEyeDoubled),
                       waiting0 = mv::count(mv::kPerEyeWaiting);
        perEyeRecord();  // (the first sight: the twin queued, the eyes only)
        const uint64_t waited = mv::count(mv::kPerEyeWaiting) - waiting0;
        const auto by = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::count(mv::kPerEyeTwins) == twins0 && std::chrono::steady_clock::now() < by)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        mv::frame_from(g, 1.0, 0);
        perEyeRecord();
        const int eyesPerEye = wrong_eyes();
        const int focusPerEye = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        const uint64_t doubled = mv::count(mv::kPerEyeDoubled) - doubled0;
        std::snprintf(what, sizeof(what),
                      "per eye: twin made after its first per-eye draw (waited %llu); then both eyes' draws made "
                      "again into their focus views (%llu; eyes wrong %d, focus pixels wrong %d)",
                      static_cast<unsigned long long>(waited), static_cast<unsigned long long>(doubled), eyesPerEye,
                      focusPerEye);
        const bool perEyeOk = waited >= 1 && doubled == 2 && eyesPerEye == 0 && focusPerEye == 0;
        check(perEyeOk && errors("per eye") == 0, what);
        std::printf("d3d12 multiview gate F1b per-eye: waited=%llu doubled=%llu eyes_wrong=%d focus_wrong=%d -> %s\n",
                    static_cast<unsigned long long>(waited), static_cast<unsigned long long>(doubled), eyesPerEye,
                    focusPerEye, perEyeOk ? "PASS" : "CHECK (see the FAIL lines)");
        // A per-eye draw whose pixel shader writes a UAV (an OIT list, a counter): never made again (it would write
        // twice); the eyes as drawn, the focus views left as cleared.
        {
            constexpr char kUavPixel[] = R"(
RWByteAddressBuffer H : register(u0);
float4 main(float4 pos : SV_Position) : SV_Target { H.InterlockedAdd(0, 1); return float4(pos.xy, 0.0, 1.0); })";
            const auto uavPs = dxil::compile_hlsl(kUavPixel, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
            D3D12_ROOT_PARAMETER uavParams[2] = {rp, {}};
            uavParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            uavParams[1].Descriptor = {0, 0};
            const auto uBlob =
                serialize({2, uavParams, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
            ComPtr<ID3D12RootSignature> rootU;
            r.device->CreateRootSignature(0, uBlob.data(), uBlob.size(), IID_PPV_ARGS(&rootU));
            D3D12_GRAPHICS_PIPELINE_STATE_DESC ud = one;
            ud.pRootSignature = rootU.Get();
            ud.PS = {uavPs.data(), uavPs.size()};
            ComPtr<ID3D12PipelineState> uavPso;
            r.device->CreateGraphicsPipelineState(&ud, IID_PPV_ARGS(&uavPso));
            D3D12_RESOURCE_DESC ub = bd;
            ub.Width = 256;
            ub.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> counter;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &ub, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                              nullptr, IID_PPV_ARGS(&counter));
            const uint64_t kept0 = mv::count(mv::kPerEyeUavKept), doubledU0 = mv::count(mv::kPerEyeDoubled);
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), uavPso.Get());
            const float clear[4] = {-1, -1, -1, -1};
            r.list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            r.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
            r.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
            r.list->SetGraphicsRootSignature(rootU.Get());
            const float shift[4] = {};
            r.list->SetGraphicsRoot32BitConstants(0, 4, shift, 0);
            r.list->SetGraphicsRootUnorderedAccessView(1, counter->GetGPUVirtualAddress());
            r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            const D3D12_VERTEX_BUFFER_VIEW vbv{vb->GetGPUVirtualAddress(), sizeof(verts), 8};
            r.list->IASetVertexBuffers(0, 1, &vbv);
            for (int e = 0; e < 2; ++e) {
                const D3D12_VIEWPORT v{float(e * kEye), 0, float(kEye), float(kEye), 0, 1};
                const D3D12_RECT sc{LONG(e * kEye), 0, LONG((e + 1) * kEye), LONG(kEye)};
                r.list->RSSetViewports(1, &v);
                r.list->RSSetScissorRects(1, &sc);
                r.list->DrawInstanced(4, 2, 0, 0);  // (two instances: a scene draw, not a full-screen one)
            }
            r.list->Close();
            {
                ID3D12CommandList* lists[] = {r.list.Get()};
                r.queue->ExecuteCommandLists(1, lists);
                r.wait();
            }
            const std::vector<float> u1 = read_slice(r, colour.Get(), 1);
            int uavTouched = 0;
            for (UINT y = 0; y < used.focusH; ++y)
                for (UINT x = 0; x < 2 * used.focusW; ++x) uavTouched += u1[(y * kAtlasW + x) * 4] == -1.0f ? 0 : 1;
            const uint64_t kept = mv::count(mv::kPerEyeUavKept) - kept0;
            const bool uavSingle =
                kept == 2 && mv::count(mv::kPerEyeDoubled) == doubledU0 && uavTouched == 0 && wrong_eyes() == 0;
            std::printf("d3d12 multiview gate F1b per-eye uav: kept=%llu focus_touched=%d -> %s\n",
                        static_cast<unsigned long long>(kept), uavTouched,
                        uavSingle ? "PASS" : "CHECK (see the FAIL lines)");
            std::printf(
                "d3d12 multiview gate F1b per-eye uav control: the same draws without the UAV made again "
                "(doubled=%llu) -> %s\n",
                static_cast<unsigned long long>(doubled), doubled == 2 ? "FAIL as it must" : "CHECK");
            check(uavSingle && errors("per eye uav") == 0,
                  "per eye: a draw whose pixel shader writes a UAV stays eye only (never written twice)");
        }
        // Control: the stage off (a mod that doesn't ask for it): the per-eye draws stay eye only.
        mv::set_stages(mv::kStagePost, true);
        perEyeRecord();
        const int focusOff = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        std::printf("d3d12 multiview gate F1b per-eye control: stage off, focus pixels wrong=%d -> %s\n", focusOff,
                    focusOff > 0 ? "FAIL as it must" : "CHECK (the control passed)");
        check(focusOff > 0 && wrong_eyes() == 0 && errors("per eye control") == 0,
              "per eye: control, the stage off leaves the focus views empty (eyes still right)");
        mv::set_stages(0, true);
    }

    const uint64_t roomsBefore = mv::count(mv::kRoomsDropped);
    depth.Reset();
    check(mv::count(mv::kRoomsDropped) == roomsBefore + 1, "lifetime: a released room texture's record goes with it");
    check(errors("lifetimes") == 0, "service: no debug layer error after the lifetime steps");

    // The launch cost: a game's launch makes its pipelines through our hooks (ACE: 1084 before its first frame). Ours
    // per pipeline, apart from D3D12's compile, timed as before a first frame.
    {
        const auto oneVs = dxil::compile_hlsl(kOneViewVs, {L"-T", L"vs_6_0", L"-E", L"main"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC one = pd;
        one.VS = {oneVs.data(), oneVs.size()};
        constexpr int kOne = 300, kStereo = 30;
        mv::hook_timing(true);
        const mv::HookTime before = mv::hook_time(mv::kHookPipelines);
        int made = 0;
        for (int i = 0; i < kOne + kStereo; ++i) {
            ComPtr<ID3D12PipelineState> made1;
            made +=
                SUCCEEDED(r.device->CreateGraphicsPipelineState(i < kOne ? &one : &pd, IID_PPV_ARGS(&made1))) ? 1 : 0;
        }
        const mv::HookTime after = mv::hook_time(mv::kHookPipelines);
        mv::hook_timing(false);
        const uint64_t timed = after.calls - before.calls;
        const double oursUs = timed ? (after.oursMs - before.oursMs) * 1000.0 / static_cast<double>(timed) : 0.0;
        const double d3d12Us = timed ? (after.d3d12Ms - before.d3d12Ms) * 1000.0 / static_cast<double>(timed) : 0.0;
        // 50 us a pipeline: 54 ms for ACE's 1084 (the D launch's first frame came 32 s after its session).
        const bool cheap = made == kOne + kStereo && timed == static_cast<uint64_t>(made) && oursUs < 50.0;
        check(cheap, "launch cost: every pipeline timed, ours under 50 us each");
        std::printf(
            "d3d12 multiview gate F1a launch: pipelines=%d timed=%llu ours_us=%.2f slowest_ms=%.3f d3d12_us=%.0f -> "
            "%s\n",
            made, static_cast<unsigned long long>(timed), oursUs, after.slowestMs, d3d12Us,
            cheap ? "PASS" : "CHECK (see the FAIL lines)");
        // Control: after the first frame nothing is timed (the per-call cost the launch line is made of stops there).
        int late = 0;
        for (int i = 0; i < 10; ++i) {
            ComPtr<ID3D12PipelineState> made1;
            late += SUCCEEDED(r.device->CreateGraphicsPipelineState(&one, IID_PPV_ARGS(&made1))) ? 1 : 0;
        }
        const uint64_t lateTimed = mv::hook_time(mv::kHookPipelines).calls - after.calls;
        std::printf(
            "d3d12 multiview gate F1a launch control: %d pipelines after the first frame, timed=%llu -> %s\n", late,
            static_cast<unsigned long long>(lateTimed),
            lateTimed == static_cast<uint64_t>(late) ? "PASS (the control didn't fail: CHECK)" : "FAIL as it must");
        check(lateTimed == 0, "launch cost: nothing timed after the first frame");
    }
    // shader_dump on the multi-view path: the core's own copy switched on (the layer's config read does it), each
    // pipeline's shaders saved as the service sees them, also one it gives no twin (the root signature bisect off).
    // Control: the core's copy off (as when only the mod's copy was switched on): nothing saved.
    {
        static const char kDumpPs[] = R"(
float4 main(float4 pos : SV_Position) : SV_Target { return float4(0.271828, 0.314159, 0.141421, 1); })";
        const auto dps = dxil::compile_hlsl(kDumpPs, {L"-T", L"ps_6_0", L"-E", L"main"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC dd = pd;
        dd.PS = {dps.data(), dps.size()};
        char hex[40] = {};
        for (int i = 4; i < 20 && dps.size() >= 20; ++i)
            std::snprintf(hex + (i - 4) * 2, 3, "%02x", static_cast<uint8_t>(dps[i]));
        const std::filesystem::path file =
            std::filesystem::path(simqvfr::log_directory()) / L"shaders" / (std::string(hex) + ".dxil");
        std::error_code fileError;
        std::filesystem::remove(file, fileError);
        mv::set_touch(true, false);
        simqvfr::shader_dump_for_tests(false);
        {
            ComPtr<ID3D12PipelineState> p0;
            r.device->CreateGraphicsPipelineState(&dd, IID_PPV_ARGS(&p0));
        }
        const bool ctlSaved = std::filesystem::exists(file, fileError);
        simqvfr::shader_dump_for_tests(true);
        {
            ComPtr<ID3D12PipelineState> p1;
            r.device->CreateGraphicsPipelineState(&dd, IID_PPV_ARGS(&p1));
        }
        const bool saved = std::filesystem::exists(file, fileError);
        simqvfr::shader_dump_for_tests(false);
        mv::set_touch(true, true);
        std::printf(
            "d3d12 multiview gate shader dump: a pipeline left without a twin, its pixel shader saved=%d -> %s\n",
            saved, saved ? "PASS" : "CHECK");
        std::printf("d3d12 multiview gate shader dump control: the core's copy off, saved=%d -> %s\n", ctlSaved,
                    ctlSaved ? "CHECK (saved)" : "FAIL as it must");
        check(saved && !ctlSaved,
              "shader dump: the core's copy on saves the shaders the multi-view path sees, before any early return");
    }
    screen_mask_checks(r, errors);  // (before the refused twin below turns doubling off for the session)
    ao_dispatch_checks(r, errors);
    mv::set_stages(0, true);        // (as the checks above left them)
    mv::set_post_chain(true);
    // All or none, in the service: (1) doubling on, a stereo pipeline made just now and drawn at once: its twin is made
    // (or waited for) on the drawing thread, the draw doubled, the eyes never mixed; (2) a stereo pipeline whose twin
    // is refused, drawn into the room targets: doubling off for the session from the next frame, every eye the game's.
    {
        {  // (the lifetime steps released the depth room: the game's depth made again at its view)
            D3D12_RESOURCE_DESC dd = colour->GetDesc();
            dd.Format = DXGI_FORMAT_D32_FLOAT;
            dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            r.device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc,
                                              IID_PPV_ARGS(&depth));
            r.device->CreateDepthStencilView(depth.Get(), &dv, dsv);
        }
        focus_textures_cases();
        const auto settle = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (mv::doubling_counts().pending > 0 && std::chrono::steady_clock::now() < settle)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));  // (the launch-cost pipelines' twins)
        mv::frame_from(g, 1.0, 0);
        mv::frame_from(g, 1.0, 0);
        const bool onBefore = mv::doubling_on();
        constexpr char kFreshVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; nointerpolation uint inst : INSTANCE_INDEX; uint vp : SV_ViewportArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.inst = (id >> 1) * 3u;
    o.vp = id & 1;
    return o;
})";
        const auto fvs = dxil::compile_hlsl(kFreshVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC fd = pd;
        fd.VS = {fvs.data(), fvs.size()};
        const mv::DoublingCounts c0 = mv::doubling_counts();
        const uint64_t d0 = mv::count(mv::kDoubledDraws);
        ComPtr<ID3D12PipelineState> fresh;
        r.device->CreateGraphicsPipelineState(&fd, IID_PPV_ARGS(&fresh));
        ComPtr<ID3D12PipelineState> keep = pso;
        pso = fresh;
        record(true);
        pso = keep;
        const mv::DoublingCounts c1 = mv::doubling_counts();
        const int freshEyes = wrong_eyes(), freshFocus = wrong_focus_pixels(read_slice(r, colour.Get(), 1), used);
        const bool waited = onBefore && mv::count(mv::kDoubledDraws) == d0 + 1 && c1.twinWaits == c0.twinWaits + 1 &&
                            c1.mixed == c0.mixed && freshEyes == 0 && freshFocus == 0 && errors("twin now") == 0;
        std::printf(
            "d3d12 multiview gate F1 all or none, a new pipeline: on=%d doubled=%llu waits=%llu mixed=%llu eyes=%d "
            "focus=%d -> %s\n",
            onBefore, static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - d0),
            static_cast<unsigned long long>(c1.twinWaits - c0.twinWaits),
            static_cast<unsigned long long>(c1.mixed - c0.mixed), freshEyes, freshFocus,
            waited ? "PASS" : "CHECK (see the FAIL lines)");
        check(waited, "all or none: a stereo pipeline made while doubling is on gets its twin at its first draw");
        mv::frame_from(g, 1.0, 0);
        // (2): a stereo VS that writes SV_RenderTargetArrayIndex already: its twin refused.
        constexpr char kTakenVs[] = R"(
cbuffer Game : register(b0) { float4 shift; };
struct VOut { float4 pos : SV_Position; uint vp : SV_ViewportArrayIndex; uint rt : SV_RenderTargetArrayIndex; };
VOut main(float2 p : POSITION, uint id : SV_InstanceID) {
    VOut o;
    o.pos = float4(p + shift.xy, 0.5, 1.0);
    o.vp = id & 1;
    o.rt = 0;
    return o;
})";
        const auto tvs = dxil::compile_hlsl(kTakenVs, {L"-T", L"vs_6_0", L"-E", L"main", L"-Qstrip_reflect"}, &err);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC td2 = pd;
        td2.VS = {tvs.data(), tvs.size()};
        const uint64_t refused0 = mv::count(mv::kTwinsRefused);
        ComPtr<ID3D12PipelineState> taken;
        r.device->CreateGraphicsPipelineState(&td2, IID_PPV_ARGS(&taken));
        const auto by2 = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (mv::count(mv::kTwinsRefused) == refused0 && std::chrono::steady_clock::now() < by2)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const mv::DoublingCounts c2 = mv::doubling_counts();
        pso = taken;
        record(true);
        pso = keep;
        const mv::DoublingCounts c3 = mv::doubling_counts();
        mv::frame_from(g, 1.0, 0);
        const bool offNow = !mv::doubling_on();
        const uint64_t d1 = mv::count(mv::kDoubledDraws);
        record(true);  // (the game's pipeline with a twin ready: drawn as the game made it, eyes right)
        const int offEyes = wrong_eyes();
        mv::frame_from(g, 1.0, 0);
        const bool sessionOff = offNow && !mv::doubling_on() && c3.sessionOff && c3.mixed == c2.mixed + 1 &&
                                mv::count(mv::kDoubledDraws) == d1 && offEyes == 0 && errors("session off") == 0;
        std::printf(
            "d3d12 multiview gate F1 all or none, a refused twin drawn: mixed=%llu session_off=%d then doubled=%llu "
            "eyes=%d -> %s\n",
            static_cast<unsigned long long>(c3.mixed - c2.mixed), c3.sessionOff ? 1 : 0,
            static_cast<unsigned long long>(mv::count(mv::kDoubledDraws) - d1), offEyes,
            sessionOff ? "PASS" : "CHECK (see the FAIL lines)");
        check(sessionOff,
              "all or none: a refused twin drawn into the room targets turns doubling off for the "
              "session, every stereo draw then the game's");
    }
    std::printf(
        "d3d12 multiview gate F1a: roots=%llu rooms=%llu twins=%llu doubled=%llu eyes_wrong=%d focus_wrong=%d cache=%s "
        "-> %s\n",
        static_cast<unsigned long long>(mv::count(mv::kRootsAppended)),
        static_cast<unsigned long long>(mv::count(mv::kRoomTextures)),
        static_cast<unsigned long long>(mv::count(mv::kTwinsMade)),
        static_cast<unsigned long long>(mv::count(mv::kDoubledDraws)), wrongEyes, wrongFocus,
        t.fromCache ? "hit" : "miss",
        wrongEyes == 0 && wrongFocus == 0 && t.fromCache ? "PASS" : "CHECK (see the FAIL lines)");
    return true;
}

}  // namespace

// --pairs <shaders folder> <session log>: a game's stereo pipelines as a shader_dump run logged them ("shader dump: pso
// P vs H ps H"), each pair's twin shaders made (no cache): the F1a rewrite on the game's own shaders (local only).
int pairs(const std::filesystem::path& folder, const std::filesystem::path& logFile) {
    std::ifstream in(logFile);
    std::string line;
    std::map<std::string, std::string> seen;  // vs+ps -> outcome
    std::map<std::string, int> reasons;
    int ok = 0, refused = 0;
    auto read = [&](const std::string& h, std::vector<uint8_t>& out) {
        std::ifstream f(folder / (h + ".dxil"), std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(f), {});
        return !out.empty();
    };
    while (std::getline(in, line)) {
        const size_t at = line.find("shader dump: pso ");
        if (at == std::string::npos) continue;
        char pso[32] = {}, vs[64] = {}, ps[64] = {};
        if (sscanf_s(line.c_str() + at, "shader dump: pso %31s vs %63s ps %63s", pso, 32u, vs, 64u, ps, 64u) != 3)
            continue;
        const std::string key = std::string(vs) + "+" + ps;
        if (seen.count(key)) continue;
        std::vector<uint8_t> v, p;
        if (!read(vs, v)) continue;
        if (std::strcmp(ps, "-") != 0) read(ps, p);
        const D3D12_SHADER_BYTECODE vb{v.data(), v.size()}, pb{p.data(), p.size()};
        if (!mv::is_stereo_vs(vb)) {
            seen[key] = "not stereo";
            continue;
        }
        const mv::TwinShaders t = mv::twin_shaders(vb, pb, 999, 0, L"");
        seen[key] = t.why.empty() ? "ok" : t.why;
        if (t.why.empty()) {
            ++ok;
        } else {
            ++refused;
            ++reasons[t.why.substr(0, 140)];
        }
    }
    for (const auto& [why, n] : reasons) std::printf("  refused %3d: %s\n", n, why.c_str());
    std::printf("d3d12 multiview gate F1a pairs: stereo pipelines (distinct VS+PS) %d, twins ok %d, refused %d -> %s\n",
                ok + refused, ok, refused, ok + refused > 0 && !refused ? "PASS" : "CHECK (see the refusals)");
    return refused || !ok ? 1 : 0;
}

int SIM_QVFR_TEST_MAIN(int argc, char** argv) {
    if (argc > 3 && std::strcmp(argv[1], "--pairs") == 0) return pairs(argv[2], argv[3]);
    {  // (this process's own log, its id in the name: copies run at once never count each other's lines)
        wchar_t lp[MAX_PATH];
        const DWORD n = GetEnvironmentVariableW(L"SIM_QVFR_LOG", lp, MAX_PATH);
        if (n > 0 && n < MAX_PATH - 16)
            SetEnvironmentVariableW(
                L"SIM_QVFR_LOG", (std::wstring(lp) + L"-" + std::to_wstring(GetCurrentProcessId()) + L".log").c_str());
    }
    simqvfr::log_async(false);  // (every line in the test's log, also when a check ends the run)
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // (every printed line out, also when the run ends abruptly)
    AddVectoredExceptionHandler(1, crash_stack);
    logic_checks();
    post_logic_checks();
    dlss_logic_checks();
    validate_logic_checks();
    vram_logic_checks();
    doubling_logic_checks();
    focus_aa_logic_checks();
    focus_aa_mv_checks();
    msaa_patch_checks();
    msaa_resolve_again_checks();
    focus_aa_strict_checks();
    carried_state_checks();
    state_book_checks();
    focus_aa_jitter_checks();
    focus_aa_offset_jitter_checks();
    focus_aa_pick_checks();
    fsr_smoke_checks();
    placement_checks();
    root_checks();
    if (!dxil::dxc_load().compiler) {
        std::puts("note no dxcompiler.dll (SIM_QVFR_DXC_DIR or the Windows SDK): the service run skipped");
        return test_result();
    }
    signature_checks();
    mask_cache_checks();
    mask_logic_checks();
    ghost_logic_checks();
    ghost_depth_checks();
    service_checks();
    std::error_code gone;  // (this process's own caches: proc_temp)
    std::filesystem::remove_all(proc_temp(L"mv12-twin-cache"), gone);
    std::filesystem::remove_all(proc_temp(L"mv12-mask-cache"), gone);
    const int result = test_result();
    // With GPU-based validation on, the process's static teardown faults after every check has passed (the service's
    // device and queues released after the debug layer's own teardown); skipped, the result as it is.
    std::fflush(stdout);
    std::quick_exit(result);
}
