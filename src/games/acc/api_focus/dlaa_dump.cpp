// ACC's API route: texture dumps for the DLAA dump (development builds only: Ctrl+Alt+D).

#include "games/acc/api_focus/dlaa_dump.h"

#include <windows.h>
#include <d3d11_4.h>

#include <cstdio>
#include <string>
#include <cstdint>

#include "games/acc/api_focus/focus_gates.h"

namespace acc {

namespace api_focus_impl {

// ---- The DLAA dump (development builds only: Ctrl+Alt+D) ------------------------------------------------------------
// RenderDoc can't replay NGX (2026-11-23: the focus DLAA output, and ACC's whole post chain, replay black), so a frame's
// DLAA inputs and output are saved from the live frame instead, when the user presses the key: the next frame's focus
// colour, depth, velocity and the vectors we made, each focus view's DLAA output, the eye's own DLSS output, both final
// images and the atlas, as DDS (logs\captures\acc-dump-<frame>-<name>.dds, rows packed: tools\dds_read.py), and each
// focus view's jitter and box in the log. Nothing is ever saved without the key.
bool dumpArmed = false, dumpNow = false, dumpKeyDown = false;

// Development A/B (Ctrl+Alt+R): the reflections' tracing pass recognised by the eye's HZB alone, without the taller
// previous-colour texture (2026-11-26 dumps 2586/2738: no resample in the frame, the focus views' reflections half the
// eye's and lost on the grandstand glass: was the pass not recognised?)
bool traceNoTall = true;  // (on since 2026-11-26: with ACC's DLSS off no taller texture is bound)

unsigned traceSeenLogged = 0;

unsigned dumpsTaken = 0;

uint64_t dumpFrame = 0;  // the frame being dumped

UINT format_bytes(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return 8;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return 4;
        case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: return 2;
        case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: return 1;
        default: return 0;
    }
}

// `tex` (all of it) to logs\captures\acc-dump-<frame>-<name>.dds, this frame being dumped.
void dump_texture(ID3D11Texture2D* tex, const std::string& name) {
    if (!dumpNow || !tex)
        return;
    Readback r;
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    const UINT bpp = format_bytes(d.Format);
    if (!bpp || d.SampleDesc.Count != 1 || !read_back(tex, nullptr, r)) {
        simqvfr::logf("acc api focus: dump: %s not saved (format %d, %u samples)", name.c_str(), static_cast<int>(d.Format),
                      d.SampleDesc.Count);
        return;
    }
    const std::wstring path = captures_path(L"acc-dump-" + std::to_wstring(dumpFrame) + L"-" +
                                            std::wstring(name.begin(), name.end()) + L".dds");
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") || !f)
        return;
    uint32_t h[32] = {};
    h[0] = 124;                       // dwSize
    h[1] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x8;  // caps, height, width, pixel format, pitch
    h[2] = r.height;
    h[3] = r.width;
    h[4] = r.width * bpp;             // the rows as written: packed
    h[18] = 32;                       // DDS_PIXELFORMAT size
    h[19] = 0x4;                      // its FourCC
    h[20] = 0x30315844;               // 'DX10'
    h[26] = 0x1000;                   // caps: a texture
    const uint32_t dx10[5] = {static_cast<uint32_t>(d.Format), 3, 0, 1, 0};  // format, 2D, -, array 1, -
    std::fwrite("DDS ", 1, 4, f);
    std::fwrite(h, 4, 31, f);
    std::fwrite(dx10, 4, 5, f);
    for (UINT y = 0; y < r.height; ++y)
        std::fwrite(r.bytes.data() + static_cast<size_t>(y) * r.rowPitch, 1, static_cast<size_t>(r.width) * bpp, f);
    std::fclose(f);
    simqvfr::logf("acc api focus: dump: %s %ux%u (format %d) in %ls", name.c_str(), r.width, r.height,
                  static_cast<int>(d.Format), path.c_str());
}

}  // namespace api_focus_impl

}  // namespace acc
