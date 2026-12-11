// Phase 6 (accset5) offline checks, beside the WARP rig's variants (tests/acc_settings_variants_test.cpp):
//   - acc_cut_uv_rewrite (games/acc/api_focus/eye_params.cpp build_value_map, cut_uv_rect): the cut's value map with the fix off
//     and on, at accset4's own sizes. Launch 3 (FSR at 67%: eyes 2796x2246 in 5592x2248, handed over at 4172x3351, the
//     cut 696x559): FSR's EASU constants as AMD's FsrEasuConOffset writes them (con0 = input viewport / output, 0.5 x
//     that - 0.5 + the input's x) are not the cut's with the fix off and are with it on. Launch 2 (FXAA: eyes 3165x2542,
//     the right one at 3168, in 6336x2544, the cut 1038x833): UE's FScreenPassTextureViewportParameters for the right
//     eye (ScreenPosToViewportBias X1 + W/2, UVViewportMin X1/BW = 0.5 beside UVViewportMax) the same way.
//   - the brightness probe on WARP (api_focus_test_picture: the probe's own compute pass and readback): a picture with a
//     darkened right eye and one with a black periphery each give the "was, now" picture line; an even one does not.
//   - the picture window, the mirrors' window, the step pictures' names, sizes and budget, the constant dump line.
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "games/acc/api_focus.h"
#include "games/acc/focus_dlaa.h"
#include "games/acc/game.h"
#include "games/acc/settings_trace.h"
#include "games/adapter.h"

namespace st = acc::settings_trace;
using Microsoft::WRL::ComPtr;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    failures += ok ? 0 : 1;
}
bool near_rel(double a, double b, double rel = 1e-5) { return std::fabs(a - b) <= rel * std::max(1e-9, std::fabs(b)); }
std::string floats(const float* f, int n) {
    std::string s;
    char b[32];
    for (int i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), "%s%.7g", i ? " " : "", f[i]);
        s += b;
    }
    return s;
}

// A picture of four cells (eye L, eye R, focus L, focus R), each a grey level, as the atlas holds them: eyes on top.
ComPtr<ID3D11Texture2D> picture(ID3D11Device* d, const uint8_t (&grey)[4], bool blackEdges, UINT cw, UINT ch) {
    std::vector<uint8_t> px(static_cast<size_t>(2 * cw) * 2 * ch * 4, 0);
    for (UINT y = 0; y < 2 * ch; ++y)
        for (UINT x = 0; x < 2 * cw; ++x) {
            const int v = (y < ch ? 0 : 2) + (x < cw ? 0 : 1);
            const UINT lx = x % cw, ly = y % ch;
            // a black periphery: the eye black but for a box in its middle (a sixth of it), as the focus area alone
            const bool dark = blackEdges && v < 2 && (lx < cw * 5 / 12 || lx >= cw * 7 / 12 || ly < ch * 5 / 12 || ly >= ch * 7 / 12);
            uint8_t* p = &px[(static_cast<size_t>(y) * 2 * cw + x) * 4];
            p[0] = p[1] = p[2] = dark ? 0 : grey[v];
            p[3] = 255;
        }
    const D3D11_TEXTURE2D_DESC td = {2 * cw, 2 * ch, 1, 1, DXGI_FORMAT_B8G8R8A8_TYPELESS, {1, 0}, D3D11_USAGE_DEFAULT,
                                     D3D11_BIND_SHADER_RESOURCE, 0, 0};
    const D3D11_SUBRESOURCE_DATA init = {px.data(), 2 * cw * 4, 0};
    ComPtr<ID3D11Texture2D> t;
    d->CreateTexture2D(&td, &init, &t);
    return t;
}

}  // namespace

int SIM_QVFR_TEST_MAIN() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // ---- acc_cut_uv_rewrite: launch 3's FSR (accset4 capture 4843 pass 1852/1885: EASU into 4172x3351, right eye
    // pair-wide at 4172; ACC's eyes 2796x2246, the right at 2796, in 5592x2248; the cut 696x559)
    {
        acc::ApiFocusTestGeometry g;
        g.eyeW = 2796;
        g.eyeH = 2246;
        g.eyeX1 = 2796;
        g.bufferW = 5592;
        g.bufferH = 2248;
        g.focusW = 696;
        g.focusH = 559;
        g.cut = true;
        const double O = 4172, OH = 3351, w = 2796, h = 2246, x1 = 2796, cw = 696, ch = 559, cx1 = 696 + 2;
        for (int eye = 0; eye < 2; ++eye) {
            const double off = eye ? x1 : 0, coff = eye ? cx1 : 0;
            // con0..con1 (FsrEasuConOffset): viewport/output, 0.5 x that - 0.5 + offset; 1/input size (the targets')
            const float in[8] = {static_cast<float>(w / O), static_cast<float>(h / OH), static_cast<float>(0.5 * w / O - 0.5 + off),
                                 static_cast<float>(0.5 * h / OH - 0.5), static_cast<float>(1 / 5592.0), static_cast<float>(1 / 2248.0),
                                 static_cast<float>(1 / 5592.0), static_cast<float>(-1 / 2248.0)};
            const double want[4] = {cw / O, ch / OH, 0.5 * cw / O - 0.5 + coff, 0.5 * ch / OH - 0.5};
            float before[8], after[8];
            acc::api_focus_test_cut_floats(g, false, 4172, 3351, eye, in, before, 8);
            acc::api_focus_test_cut_floats(g, true, 4172, 3351, eye, in, after, 8);
            bool beforeOk = true, afterOk = true;
            for (int i = 0; i < 4; ++i) {
                beforeOk = beforeOk && near_rel(before[i], want[i], 1e-4);
                afterOk = afterOk && near_rel(after[i], want[i], 1e-4);
            }
            const bool keptInput = after[4] == in[4] && after[5] == in[5];
            std::printf("     FSR eye %d con0 as ACC writes it: %s\n     before (acc_cut_uv_rewrite=0): %s\n     after  "
                        "(acc_cut_uv_rewrite=1): %s\n     the cut's wanted: %.7g %.7g %.7g %.7g\n",
                        eye, floats(in, 4).c_str(), floats(before, 4).c_str(), floats(after, 4).c_str(), want[0], want[1],
                        want[2], want[3]);
            check(!beforeOk, "launch 3 FSR eye " + std::to_string(eye) + ": without the fix the EASU constants stay the full eye's "
                             "(the periphery missing: the upscale reads the whole eye, the cut fills its corner)");
            check(afterOk, "launch 3 FSR eye " + std::to_string(eye) + ": with acc_cut_uv_rewrite the EASU constants are the cut's corner");
            check(keptInput, "launch 3 FSR eye " + std::to_string(eye) + ": the input texture's 1/size kept (the cut keeps the targets)");
        }
    }
    // ---- launch 2's right eye (FXAA, no upscale: eyes 3165x2542, the right at 3168, in 6336x2544; the cut 1038x833)
    {
        acc::ApiFocusTestGeometry g;
        g.eyeW = 3165;
        g.eyeH = 2542;
        g.eyeX1 = 3168;
        g.bufferW = 6336;
        g.bufferH = 2544;
        g.focusW = 1038;
        g.focusH = 833;
        g.cut = true;
        const double w = 3165, h = 2542, x1 = 3168, bw = 6336, bh = 2544, cw = 1038, cx1 = 1038 + 2;
        // FScreenPassTextureViewportParameters from ScreenPosToViewportScale: scale (W/2, -H/2), bias (X1 + W/2, H/2),
        // ViewportMin, ViewportMax, ViewportSize, ViewportSizeInverse, UVViewportMin, UVViewportMax
        const float in[20] = {static_cast<float>(w / 2), static_cast<float>(-h / 2), static_cast<float>(x1 + w / 2), static_cast<float>(h / 2),
                              0, 0, 0, 0,  // (the integer viewport min/max: not the subject here)
                              static_cast<float>(w), static_cast<float>(h), static_cast<float>(1 / w), static_cast<float>(1 / h),
                              static_cast<float>(x1 / bw), 0, static_cast<float>((x1 + w) / bw), static_cast<float>(h / bh),
                              0, 0, 0, 0};
        const double wantBias = cx1 + cw / 2, wantMin = cx1 / bw, wantMax = (cx1 + cw) / bw;
        float before[20], after[20];
        acc::api_focus_test_cut_floats(g, false, 3165, 2542, 1, in, before, 20);
        acc::api_focus_test_cut_floats(g, true, 3165, 2542, 1, in, after, 20);
        std::printf("     launch 2 right eye viewport parameters as ACC writes them: %s\n     before: %s\n     after:  %s\n",
                    floats(in, 16).c_str(), floats(before, 16).c_str(), floats(after, 16).c_str());
        check(!near_rel(before[2], wantBias) && !near_rel(before[12], wantMin),
              "launch 2 right eye: without the fix its centre x (X1 + W/2) and UV minimum (0.5) stay the full eye's");
        check(near_rel(after[2], wantBias), "launch 2 right eye: with acc_cut_uv_rewrite its centre x is the cut's (" +
                                                std::to_string(after[2]) + ")");
        // (the maximum within a texel of the cut's end: the map's (X1 + W)/BW)
        check(near_rel(after[12], wantMin) && std::fabs(after[14] - wantMax) <= 1.01 / bw && after[12] < after[14],
              "launch 2 right eye: with acc_cut_uv_rewrite its UV minimum is the cut's start, below its maximum (" +
                  std::to_string(after[12]) + " .. " + std::to_string(after[14]) + ")");
        check(std::fabs(before[14] - wantMax) <= 1.01 / bw && before[12] > before[14],
              "launch 2 right eye: without it the minimum (0.5) is above the maximum (a clamp reads one column)");
        // the left eye's own (UVViewportMin 0, 0) is left alone
        const float left[4] = {0, 0, static_cast<float>(w / bw), static_cast<float>(h / bh)};
        float lo[4];
        acc::api_focus_test_cut_floats(g, true, 3165, 2542, 0, left, lo, 4);
        check(lo[0] == 0 && near_rel(lo[2], cw / bw), "launch 2 left eye: its UV rectangle the cut's (0 .. cutW/BW)");
    }
    // ---- the brightness probe on WARP
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_1;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context))) {
        check(false, "a WARP device");
        return 1;
    }
    const UINT cw = 192, ch = 144;
    acc::ApiFocusPictureRects rects;
    for (int v = 0; v < 4; ++v) {
        rects.r[v][0] = (v % 2) * cw;
        rects.r[v][1] = (v / 2) * ch;
        rects.r[v][2] = cw;
        rects.r[v][3] = ch;
    }
    struct Case {
        const char* what;
        uint8_t grey[4];
        bool blackEdges;
        bool wantLine;
        const char* trouble;
    };
    const Case cases[] = {
        {"an even picture", {120, 118, 125, 122}, false, false, ""},
        {"a darkened right eye (launch 2's)", {120, 30, 125, 122}, false, true, "eye R"},
        {"a black periphery (launch 3's)", {120, 120, 125, 122}, true, true, "black"},
    };
    for (const Case& c : cases) {
        const ComPtr<ID3D11Texture2D> t = picture(device.Get(), c.grey, c.blackEdges, cw, ch);
        double luma[4] = {}, black[4] = {};
        const bool read = t && acc::api_focus_test_picture(device.Get(), context.Get(), t.Get(), rects, luma, black);
        st::PictureSample s;
        for (int v = 0; v < 4; ++v) {
            s.valid[v] = read;
            s.luma[v] = luma[v];
            s.black[v] = black[v];
        }
        st::PictureWindow win;
        // a window of the even picture first, then two samples of the case (each second's)
        st::PictureSample even;
        for (int v = 0; v < 4; ++v) {
            even.valid[v] = true;
            even.luma[v] = 0.47;
        }
        win.add(even);
        (void)win.tick();
        win.add(s);
        win.add(s);
        const std::vector<std::string> lines = win.tick();
        std::string all;
        for (const std::string& l : lines) {
            all += l + "\n";
            std::printf("     %s\n", l.c_str());
        }
        const bool wasNow = all.find("acc picture: was ") != std::string::npos;
        check(read, std::string(c.what) + ": the probe's pass drew and read back on WARP (luma " + std::to_string(luma[0]) +
                        ", " + std::to_string(luma[1]) + ")");
        check(lines.size() >= 1 && lines[0].rfind("acc picture: eye L mean luma ", 0) == 0,
              std::string(c.what) + ": the window's picture line");
        check(wasNow == c.wantLine && (!c.wantLine || all.find(c.trouble) != std::string::npos),
              std::string(c.what) + (c.wantLine ? ": the was, now line names it" : ": no was, now line"));
    }
    // ---- phase 8: our DLSS output in ACC's DLSS output's format (accset6: R11G11B10 scene colour, R16G16B16A16 output;
    // "ACC's DLSS output twin (format 10) can't take the focus DLAA image (format 26)": the focus views black)
    {
        check(acc::focus_dlaa_output_format(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_UNKNOWN) == DXGI_FORMAT_R11G11B10_FLOAT &&
                  acc::focus_dlaa_output_format(DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_TYPELESS) ==
                      DXGI_FORMAT_R16G16B16A16_FLOAT,
              "our DLSS output's format: the colour's without the fix, ACC's DLSS output's (typed) with it");
        for (const bool fix : {false, true}) {
            const UINT w = 64, h = 48;
            D3D11_TEXTURE2D_DESC td = {2 * w + 2, h, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
            ComPtr<ID3D11Texture2D> colour, depth;
            device->CreateTexture2D(&td, nullptr, &colour);
            td.Format = DXGI_FORMAT_R32_TYPELESS;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
            device->CreateTexture2D(&td, nullptr, &depth);
            acc::FocusDlaaFrame f;
            f.colour = colour.Get();
            f.depth = depth.Get();
            f.width = w;
            f.height = h;
            f.evaluate = false;  // (no NGX on WARP: the inputs and the output texture alone)
            f.outFormat = fix ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_UNKNOWN;
            f.views[0].valid = true;
            const bool ran = acc::focus_dlaa_run(device.Get(), context.Get(), f);
            D3D11_TEXTURE2D_DESC od{};
            od.Format = acc::focus_dlaa_made_output_format();  // (no NGX on WARP: the textures as made)
            const bool family16 = od.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
            std::printf("     focus DLAA (ran %d) at an R11G11B10 scene colour, acc_dlaa_output_format=%d: output format %d (%s ACC's "
                        "R16G16B16A16 DLSS output twin)\n", ran ? 1 : 0, fix ? 1 : 0, static_cast<int>(od.Format),
                        family16 ? "copies into" : "REFUSED by");
            // (without the fix the output is R11G11B10 with an unordered-access view, which WARP doesn't make: the run
            // refuses there; on the NVIDIA card it was made and refused by the copy: the log line above)
            if (fix)
                check(ran && family16,
                      "acc_dlaa_output_format=1: our DLSS output made in ACC's output format (its twin's copy takes it)");
            acc::focus_dlaa_stop(device.Get());
        }
    }
    // ---- the parts without a device
    {
        unsigned pw = 0, ph = 0;
        st::picture_size(4172, 3351, pw, ph);
        check(pw == 640 && ph == 514, "a 4172x3351 eye's picture 640x514 (" + std::to_string(pw) + "x" + std::to_string(ph) + ")");
        check(st::picture_file(2, 1, false, "eyeR") == "launch2-step1-fixesOFF-eyeR.png", "the picture's file name");
        st::PictureBudget b;
        check(b.allow(50ull << 20) && !b.allow(20ull << 20) && b.allow(5ull << 20), "the pictures' 60 MB a launch");
        st::MirrorWindow mw;
        check(mw.lines() == std::vector<std::string>{"acc mirror: none drawn this window"}, "no mirror: its line");
        st::MirrorDraw md;
        md.viewW = 1024;
        md.viewH = 256;
        md.bufferW = 6336;
        md.bufferH = 2544;
        md.target = "6336x2544 R16G16B16A16_FLOAT";
        md.role = "base";
        md.viewTest = "two views and the gap fill the buffer (wider than 2048)";
        mw.add(md);
        md.role.clear();
        mw.add(md);
        mw.copied(1024, 256, "R16G16B16A16_FLOAT");
        const std::vector<std::string> ml = mw.lines();
        std::printf("     %s\n", ml.empty() ? "" : ml[0].c_str());
        check(ml.size() == 1 && ml[0].find("View 1024x256 at 0,0 in 6336x2544") != std::string::npos &&
                  ml[0].find("2 draws, claimed by a recogniser x1 (base x1)") != std::string::npos &&
                  ml[0].find("wider than 2048) x2") != std::string::npos && ml[0].find("copied to 1024x256") != std::string::npos,
              "the mirror's window line: its View, draws, claims, the eye View test, its copy");
        // the mirror flicker's frame patterns and the focus views by frames with and without the mirror View
        st::FramePatterns fp;
        fp.add("no mirror View", 360, 310, 80);
        check(fp.lines().empty(), "one frame pattern in a window: no line");
        for (int k = 0; k < 4; ++k) {
            fp.add("mirror View drawn", 420, 370, 80);
            fp.add("no mirror View", 360, 310, 80);
        }
        const std::vector<std::string> pl = fp.lines();
        std::printf("     %s\n", pl.empty() ? "" : pl[0].c_str());
        check(pl.size() == 1 && pl[0].find("frames differ: mirror View drawn x4 (prepass 420") != std::string::npos &&
                  pl[0].find("/ no mirror View x4 (prepass 360") != std::string::npos,
              "two frame patterns alternating: the frames differ line, each pattern's counts");
        st::PictureWindow pwin;
        for (int k = 0; k < 4; ++k) {
            st::PictureSample a;
            for (int v = 0; v < 4; ++v) {
                a.valid[v] = true;
                a.luma[v] = 0.45;
            }
            a.mirror = k % 2;
            if (a.mirror)
                a.luma[2] = a.luma[3] = 0.2;  // the focus views showing the dark sky on the mirror's frames
            pwin.add(a);
        }
        const std::vector<std::string> wl = pwin.tick();
        std::string wall;
        for (const std::string& l : wl) {
            wall += l + "\n";
            std::printf("     %s\n", l.c_str());
        }
        check(wall.find("with the mirror View 0.200/0.200 (2), without 0.450/0.450 (2)") != std::string::npos &&
                  wall.find("focus L 56% darker on frames with the mirror View") != std::string::npos,
              "the focus views darker on the mirror's frames: split in the picture line and named in a was, now line");
        // the finalisation: every settings resilience fix ON with its key absent (an ini with none of them), the trace and
        // the guided steps off
        {
            wchar_t tmp[MAX_PATH] = {};
            GetTempPathW(MAX_PATH, tmp);
            const std::wstring ini = std::wstring(tmp) + L"sqvfr-acc-defaults-" + std::to_wstring(GetCurrentProcessId()) + L".ini";
            if (FILE* f = nullptr; _wfopen_s(&f, ini.c_str(), L"wb") == 0 && f) {
                std::fputs("[experiment]\nmode=views4\n", f);
                std::fclose(f);
            }
            const acc::ApiFocusConfig c = acc::api_focus_config(ini.c_str());
            DeleteFileW(ini.c_str());
            check(c.sceneColourAnyFormat && c.toneAnyFinalFormat && c.toneNoGapTarget && c.toneSingleClaim && c.cutUvRewrite &&
                      c.mirrorStaleView && c.dlaaOutputFormat && c.settingsAbSeconds == 0,
                  "with no key every fix is ON and no A/B runs (acc_room_no_dlss: adapter.cpp, default 1)");
        }
        // F5: ACC's hang watch 60 s (its first OpenXR session lives about 30 s without a frame)
        check(simqvfr::games::adapter_for(&acc::kGame).hang_watch_s() == 60, "ACC's hang watch waits 60 s for a frame");
        const float f[3] = {0.5f, 0, 1.25f};
        check(st::cb_dump_line("ps", 0, 2048, f, 3) == "  cb ps0 2048 B: 0.5 0 1.25 (3 floats)", "the constant dump line");
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
