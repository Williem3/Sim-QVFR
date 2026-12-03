// ACC's focus views through DLAA (API-level QVFR, R1 step 5; docs/recon-acc.md, local): ACC upscales each eye with its
// own DLSS (3462x2781 to 5190x4168 in the 2026-11-15 runs); a focus view is drawn at the eye's output density already,
// so it is anti-aliased at its own size by a DLSS feature of ours (engine/ngx_dlss.h), with its own history. Every
// input is the focus view's own, from the twins api_focus.cpp draws:
//   - colour: the focus pair's lit scene colour (HDR), each view's rectangle of it;
//   - depth: the pair's depth (UE's reversed Z), each view's part copied out;
//   - motion vectors: UE's velocity target where something moving was drawn (4.26's encoding: v x 0.2495 + 32767 /
//     65535 of the clip-space motion), the depth through the focus View's ClipToPrevClip everywhere else (what UE's
//     own temporal passes do), as pixels to where the point was;
//   - jitter: the focus View's TemporalAAJitter (UE: sample x 2 / width, sample x -2 / height) back in pixels.
// Nothing of the game is called or changed: our own NGX start on the game's device, our own compute pass and textures.
#pragma once

#include <dxgiformat.h>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace acc {

struct FocusDlaaFrame {
    ID3D11Texture2D* colour = nullptr;    // the focus pair's scene colour
    ID3D11Texture2D* depth = nullptr;     // the pair's depth (R32G8X24 or R32, typeless)
    ID3D11Texture2D* velocity = nullptr;  // the pair's velocity (RGBA16 UNORM or RG16), or null: the camera's motion alone
    unsigned width = 0, height = 0;       // each focus view as drawn (its render size)
    unsigned outWidth = 0, outHeight = 0; // and as shown: DLAA when the same (0: the same), else super resolution
    int preset = 0;                       // NGX's render preset (0: its default for the mode)
    bool evaluate = true;                 // false: the inputs only (no NGX: checks on any GPU)
    bool reset = false;                   // no history this frame (the focus views back after frames without them)
    // The output's format (UNKNOWN: the colour's). Phase 8: the format of ACC's own DLSS output, whose twin the output is
    // copied into (2026-12-02 accset6: at Effects below Epic ACC's scene colour is R11G11B10 and its DLSS output
    // R16G16B16A16: the copy refused, the focus views black)
    DXGI_FORMAT outFormat = DXGI_FORMAT_UNKNOWN;
    struct View {
        bool valid = false;
        unsigned x = 0;                 // its left edge in the pair (top 0)
        float clipToPrevClip[16] = {};  // the focus View's, as stored (row vectors)
        float jitter[2] = {};           // the focus View's TemporalAAJitter.xy (clip units)
    } views[2];
};

// Each valid view's inputs made and its feature evaluated (NGX started and the features made on the first call), on the
// game's immediate context inside one of the caller's observers; the context's state is put back before it returns.
// False: no inputs made. Without NGX (not built in, refused: logged once) the inputs are still made.
bool focus_dlaa_run(ID3D11Device* device, ID3D11DeviceContext* context, const FocusDlaaFrame& frame);
// The output format a frame asks for, typed (UNKNOWN: the colour's typed format).
DXGI_FORMAT focus_dlaa_output_format(DXGI_FORMAT colour, DXGI_FORMAT asked);
// The output textures' format as made (UNKNOWN: none made): tests, where no NGX evaluates (focus_dlaa_output null).
DXGI_FORMAT focus_dlaa_made_output_format();
// View `eye`'s anti-aliased colour (the output format, outWidth x outHeight) and the vectors its last evaluation got
// (RG16F, pixels to where the point was; made with or without NGX); null before the first.
ID3D11Texture2D* focus_dlaa_output(int eye);
ID3D11Texture2D* focus_dlaa_vectors(int eye);
// The session's end: the features and textures released; NGX itself stays started (the game's own DLSS shares it).
void focus_dlaa_stop(ID3D11Device* device);

struct FocusDlaaTotals {
    unsigned long long evaluations = 0, failed = 0, featuresMade = 0, inputsMade = 0;
    bool started = false;
};
FocusDlaaTotals focus_dlaa_totals();

}  // namespace acc
