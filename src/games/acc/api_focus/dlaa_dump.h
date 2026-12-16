// ACC's API route: texture dumps for the DLAA dump (development builds only: Ctrl+Alt+D).
// What the rest of the route (src/games/acc/api_focus/) uses from dlaa_dump.cpp.
#pragma once

#include <windows.h>
#include <d3d11_4.h>

#include <string>
#include <vector>
#include <cstdint>

#include "log.h"
#include "probe/d3d11_capture.h"
#include "games/acc/api_focus/common.h"
#include "games/acc/api_focus/focus_box.h"
#include "games/acc/api_focus/focus_gates.h"  // captures_path (save_panels, a template: MSVC looks it up here)
#include "games/acc/api_focus/state.h"

namespace acc {

namespace api_focus_impl {

extern bool dumpArmed, dumpNow, dumpKeyDown;
extern bool traceNoTall;
extern unsigned traceSeenLogged;
extern unsigned dumpsTaken;
extern uint64_t dumpFrame;
UINT format_bytes(DXGI_FORMAT f);
void dump_texture(ID3D11Texture2D* tex, const std::string& name);

// Three panels: the focus view | the eye at the same points | where they disagree.
template <typename Pixel>
void save_panels(const std::wstring& name, const char* what, double agree, Pixel pixel, bool asked = false,
                 const char* legend = nullptr) {
    if (!config.gateImages && !asked)  // no image captures unless asked for (acc_api_gate_images, or the dump key)
        return;
    const int w = focusW, h = focusH;
    std::vector<uint8_t> img(static_cast<size_t>(3 * w) * h * 4, 255);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint8_t px[3][3];
            pixel(x, y, px);
            for (int p = 0; p < 3; ++p) {
                uint8_t* o = &img[(static_cast<size_t>(y) * 3 * w + static_cast<size_t>(p) * w + x) * 4];
                o[0] = px[p][2];
                o[1] = px[p][1];
                o[2] = px[p][0];
                o[3] = 255;
            }
        }
    const std::wstring path = captures_path(name);
    if (simqvfr::write_png_bgra(path, img, static_cast<unsigned>(3 * w), static_cast<unsigned>(h)))
        simqvfr::logf("acc api focus: %s (%.2f%%): images in %ls (%s)", what, agree * 100, path.c_str(),
                      legend ? legend
                             : "focus | the eye at the same points | red only in the focus, blue only in the eye, yellow apart");
}

}  // namespace api_focus_impl

}  // namespace acc
